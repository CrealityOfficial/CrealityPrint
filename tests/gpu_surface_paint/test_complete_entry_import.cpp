#include "slic3r/GUI/GpuSurfacePaint/Integration/AuthorityRuntimeRestore.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/CanonicalStoreValue.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintTopology.hpp"
#include <iostream>
#include "test_cut_gpu_reentry.ipp"
#include <fstream>
#include <string>
#include <atomic>
#include <chrono>
#include <future>
#include <thread>
#include <stdexcept>
using namespace Slic3r;
using namespace Slic3r::GUI;

static void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
static void nibble(TriangleSelector::TriangleSplittingData& data, unsigned value) {
    for (unsigned bit = 0; bit < 4; ++bit) data.bitstream.push_back((value >> bit) & 1u);
}
static void leaf(TriangleSelector::TriangleSplittingData& data, unsigned state) {
    if (state < 3u) nibble(data, state << 2u);
    else {
        nibble(data, 12u); unsigned value = state - 3u;
        while (value >= 15u) { nibble(data, 15u); value -= 15u; }
        nibble(data, value);
    }
    if (data.used_states.size() <= state) data.used_states.resize(state + 1u);
    data.used_states[state] = true;
}
static auto fixture(unsigned high_state = 22u) {
    TriangleSelector::TriangleSplittingData data;
    data.used_states.resize(size_t(EnforcerBlockerType::ExtruderMax) + 1u, false);
    data.triangles_to_split.emplace_back(0, 0);
    nibble(data, 3u);
    // Wire children: center, corner2, corner1, corner0.
    leaf(data, 0u); leaf(data, high_state); leaf(data, 2u); leaf(data, 1u);
    data.triangles_to_split.emplace_back(2, int(data.bitstream.size()));
    // Deliberately nonminimal input: exact import folds these four children.
    // History must still recognize the ORIGINAL bytes after later undo/redo.
    nibble(data, 3u);
    for (unsigned c = 0; c < 4u; ++c) leaf(data, 2u);
    // Facet 1 stays implicitly unpainted.
    return data;
}
static auto request() {
    GpuPaintAuthorityReloadImportRequest value;
    value.volume_id = 19u; value.facet_count = 3u;
    value.new_epoch_revision = {7u, 8u, 0u, 0u};
    value.structural_node_budget = 1000u;
    return value;
}
static void heterogeneous_root_canonical_order()
{
    TriangleSelector::TriangleSplittingData wire;
    wire.triangles_to_split.emplace_back(0, 0);
    std::vector<SurfacePaintHierarchyNodeSnapshot> expected;
    const auto generate = [&](auto&& self, const SurfacePaintCellKey& key, uint32_t seed) -> void {
        if (key.level == 9) {
            const auto state = SurfacePaintState(1 + ((key.child_path >> 16) & 3));
            expected.push_back({key, SurfacePaintHierarchyNodeKind::Uniform, state});
            leaf(wire, unsigned(state));
            return;
        }
        // Each sibling sees a different template and orientation.
        const auto split = SurfacePaintSubdivision(seed % 7);
        const auto sides = surface_paint_subdivision_split_sides(split);
        expected.push_back({key, SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid, split});
        nibble(wire, (surface_paint_subdivision_special_side(split) << 2) | sides);
        for (int child = sides; child >= 0; --child) {
            SurfacePaintCellKey next;
            require(surface_paint_child_cell_key(key, SurfacePaintChild(child), next), "large native child");
            self(self, next, seed * 3 + child + 1);
        }
    };
    generate(generate, surface_paint_root_cell_key(0), 0);
    std::sort(expected.begin(), expected.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    require(expected.size() > 5000, "heterogeneous root must span multiple snapshot blocks");
    SurfacePaintHierarchySnapshot canonical;
    canonical.nodes.assign(expected.begin(), expected.end());
    require(surface_paint_hierarchy_snapshot_is_valid(canonical), "heterogeneous root oracle");
    SurfacePaintStore shadow;
    PaintDomainPreflightReport preflight;
    SurfacePaintLegacyVolumeInput input{19, 1, SurfacePaintState::Unpainted, &wire};
    require(surface_paint_preflight_legacy_volume({}, PaintDomainBudget::unlimited(), input, shadow, preflight) ==
        PaintDomainPreflightResult::ShadowStoreAccepted && shadow.snapshot().volumes.at(0).hierarchy == canonical &&
        preflight.source_node_count == expected.size(), "Store preflight changed heterogeneous root order");
    auto req = request();
    req.structural_node_budget = expected.size();
    GpuPaintSparseHierarchyStoreOwner owner;
    GpuPaintAuthorityReloadImportReport report;
    require(gpu_paint_import_authority_store_from_annotation(wire, req, owner, report) ==
        GpuPaintAuthorityReloadImportStatus::Imported && report.legacy_source_node_count == expected.size() &&
        owner.store.hierarchy().snapshot() == canonical, "authority reload changed heterogeneous root order");
}

static void exact_and_failure_atomic() {
    auto data = fixture(); auto req = request();
    GpuPaintSparseHierarchyStoreOwner owner;
    GpuPaintAuthorityReloadImportReport report;
    require(gpu_paint_import_authority_store_from_annotation(data, req, owner, report) ==
        GpuPaintAuthorityReloadImportStatus::Imported, "complete import");
    require(report.semantic_equivalence_verified && !report.exact_legacy_bootstrap &&
        owner.store.hierarchy().default_state() == SurfacePaintState::Unpainted &&
        owner.store.undo_depth() == 0u && owner.store.redo_depth() == 0u, "complete history-free B0");
    const auto original = owner.store.identity();
    SurfacePaintState state;
    require(owner.store.hierarchy().resolve_visible_state(surface_paint_root_cell_key(1u), state) &&
        state == SurfacePaintState::Unpainted, "implicit source root retained");
    for (uint8_t child = 0u; child < 4u; ++child) {
        SurfacePaintCellKey key;
        require(surface_paint_child_cell_key(surface_paint_root_cell_key(0u), SurfacePaintChild(child), key), "child key");
        const unsigned expected[] = {1u, 2u, 22u, 0u};
        require(owner.store.hierarchy().resolve_visible_state(key, state) && unsigned(state) == expected[child],
            "wire order/extended color permutation");
    }
    const auto reject = [&](const auto& invalid, auto limited, GpuPaintAuthorityReloadImportStatus expected) {
        require(gpu_paint_import_authority_store_from_annotation(invalid, limited, owner, report) == expected &&
            owner.store.identity() == original && owner.store.undo_depth() == 0u, "rejection changed original value");
    };
    auto corrupt = data; corrupt.bitstream.pop_back();
    reject(corrupt, req, GpuPaintAuthorityReloadImportStatus::PreflightRejected);
    corrupt = data; corrupt.triangles_to_split.back().triangle_idx = 0;
    reject(corrupt, req, GpuPaintAuthorityReloadImportStatus::PreflightRejected);
    corrupt = data; corrupt.bitstream[1] = false; // split 3 -> split 1
    reject(corrupt, req, GpuPaintAuthorityReloadImportStatus::PreflightRejected); // trailing inactive children
    auto limited = req; limited.max_root_nodes = 4u;
    reject(data, limited, GpuPaintAuthorityReloadImportStatus::BudgetExceeded);
    limited = req; limited.max_output_bytes = 1u;
    reject(data, limited, GpuPaintAuthorityReloadImportStatus::BudgetExceeded);
    limited = req; limited.max_state = 2u;
    reject(data, limited, GpuPaintAuthorityReloadImportStatus::PreflightRejected);
    std::atomic<bool> cancel{true}; limited = req; limited.cancel = &cancel;
    reject(data, limited, GpuPaintAuthorityReloadImportStatus::Cancelled);

    for (uint8_t sides : {1, 2}) for (uint8_t special : {0, 1, 2}) {
        TriangleSelector::TriangleSplittingData adaptive;
        adaptive.triangles_to_split.emplace_back(0, 0);
        nibble(adaptive, (special << 2) | sides);
        for (int child = sides; child >= 0; --child) leaf(adaptive, child + 1);
        require(gpu_paint_import_authority_store_from_annotation(adaptive, req, owner, report) ==
            GpuPaintAuthorityReloadImportStatus::Imported && report.legacy_source_node_count == sides + 2 &&
            report.explicit_node_count == sides + 2, "native authority import expanded the selector");
        SurfacePaintSubdivision split;
        require(surface_paint_subdivision_from_selector(sides, special, split) &&
            owner.store.hierarchy().snapshot().nodes[0].subdivision == split, "native authority import lost orientation");
        for (uint8_t child = 0; child <= sides; ++child) {
            SurfacePaintCellKey key;
            require(surface_paint_child_cell_key(surface_paint_root_cell_key(0), SurfacePaintChild(child), key) &&
                owner.store.hierarchy().resolve_visible_state(key, state) && unsigned(state) == child + 1,
                "adaptive authority import reversed active children");
        }
    }

    // Exact canonicalization folds redundant equal children, not colors.
    auto folded = data;
    folded.triangles_to_split.clear(); folded.bitstream.clear();
    folded.triangles_to_split.emplace_back(0, 0); nibble(folded, 3u);
    for (unsigned c = 0; c < 4u; ++c) leaf(folded, 22u);
    require(gpu_paint_import_authority_store_from_annotation(folded, req, owner, report) ==
        GpuPaintAuthorityReloadImportStatus::Imported && report.explicit_node_count == 1u,
        "exact equal-child folding");
}
// A fully refined depth-eight red root has 87,381 source nodes. Root
// traversal is input-bounded work, distinct from folded output and live bytes.
static auto deep_red_root(bool uniform)
{
    TriangleSelector::TriangleSplittingData data;
    data.triangles_to_split.emplace_back(0, 0);
    const auto encode = [&](auto&& self, unsigned remaining, unsigned state) -> void {
        if (!remaining) { leaf(data, state); return; }
        nibble(data, 3u);
        for (int child = 3; child >= 0; --child)
            self(self, remaining - 1u, uniform ? 1u : 1u + unsigned(child % 2));
    };
    encode(encode, 8u, 1u);
    return data;
}

static void large_root_import_and_close()
{
    constexpr size_t source_nodes = 87381u;
    const TriangleMesh mesh = make_cube(2., 2., 2.);
    auto data = deep_red_root(false);
    auto req = request(); req.facet_count = uint32_t(mesh.facets_count());
    req.structural_node_budget = source_nodes + 16u;
    req.max_output_bytes = 64u << 20u;
    require(req.max_root_nodes == 0u && data.bitstream.size() == source_nodes * 4u &&
        gpu_paint_entry_root_work_bound(0u, data.bitstream.size(), data.bitstream.size()) == source_nodes &&
        gpu_paint_entry_root_work_bound(0u, data.bitstream.size(), data.bitstream.size(), 65536u) == 65536u &&
        gpu_paint_entry_root_work_bound(1u, data.bitstream.size(), data.bitstream.size()) == 0u &&
        gpu_paint_entry_root_work_bound(0u, data.bitstream.size() + 4u, data.bitstream.size()) == 0u,
        "auto work bound must use the finite validated root span and preserve explicit caps");
    SurfacePaintHostMemoryTelemetry telemetry;
    telemetry.total_bytes = 8ull << 30u; telemetry.available_bytes = 6ull << 30u; telemetry.available_valid = true;
    SurfacePaintHostMemoryStats ledger; ledger.limit_bytes = 6ull << 30u;
    const auto automatic_plan = gpu_paint_plan_entry_preparation(telemetry, ledger,
        (data.bitstream.size() + 7u) / 8u, req.facet_count, 1u, source_nodes,
        sizeof(SurfacePaintHierarchyNodeSnapshot), source_nodes, kGpuPaintEntryTaskCap);
    const auto capped_plan = gpu_paint_plan_entry_preparation(telemetry, ledger,
        (data.bitstream.size() + 7u) / 8u, req.facet_count, 1u, source_nodes,
        sizeof(SurfacePaintHierarchyNodeSnapshot), 65536u, kGpuPaintEntryTaskCap);
    require(automatic_plan.admitted() && automatic_plan.private_limit > capped_plan.private_limit,
        "admission scratch estimate must include the actual largest root work bound");
    GpuPaintSparseHierarchyStoreOwner owner;
    GpuPaintAuthorityReloadImportReport report;
    require(gpu_paint_import_authority_store_from_annotation(data, req, owner, report) ==
        GpuPaintAuthorityReloadImportStatus::Imported && report.legacy_source_node_count == source_nodes &&
        report.explicit_node_count == source_nodes && report.peak_root_nodes == source_nodes &&
        report.root_work_limit == source_nodes && report.private_peak_bytes <= req.max_output_bytes,
        "a legal large multicolor root must import under finite actual allocation quota");
    const auto original = owner.store.identity();
    const auto rejects = [&](const auto& input, auto limited, GpuPaintAuthorityReloadImportStatus expected,
        GpuPaintEntryFailure failure) {
        return gpu_paint_import_authority_store_from_annotation(input, limited, owner, report) == expected &&
            report.failure == failure && owner.store.identity() == original;
    };
    auto limited = req; limited.max_root_nodes = 65536u;
    require(rejects(data, limited, GpuPaintAuthorityReloadImportStatus::BudgetExceeded, GpuPaintEntryFailure::RootLimit) &&
        report.peak_root_nodes == 65537u && report.rejected_allocation_bytes == 0u,
        "explicit source-work cap remains distinct from memory pressure and preserves the predecessor");
    limited = req; limited.max_output_bytes = 1u;
    require(rejects(data, limited, GpuPaintAuthorityReloadImportStatus::BudgetExceeded, GpuPaintEntryFailure::OutputQuota) &&
        report.rejected_allocation_bytes != 0u, "automatic root work must not bypass actual output quota");
    limited = req; limited.structural_node_budget = source_nodes - 1u;
    require(rejects(data, limited, GpuPaintAuthorityReloadImportStatus::BudgetExceeded, GpuPaintEntryFailure::NodeLimit),
        "canonical output node budget remains strict");
    auto corrupt = data; corrupt.bitstream.pop_back();
    require(rejects(corrupt, req, GpuPaintAuthorityReloadImportStatus::PreflightRejected, GpuPaintEntryFailure::InvalidInput),
        "unaligned corrupt input cannot acquire a larger automatic root grant");
    corrupt = data; corrupt.bitstream.resize(corrupt.bitstream.size() - 4u);
    require(rejects(corrupt, req, GpuPaintAuthorityReloadImportStatus::PreflightRejected, GpuPaintEntryFailure::InvalidInput) &&
        report.preflight_failure == PaintDomainPreflightFailure::CorruptLegacyBitstream,
        "an aligned truncated tree is corruption, not an automatic work-limit failure");
    std::atomic<bool> cancelled{true}; limited = req; limited.cancel = &cancelled;
    require(rejects(data, limited, GpuPaintAuthorityReloadImportStatus::Cancelled, GpuPaintEntryFailure::Cancelled),
        "large-root cancellation must retain the previous owner");
    TriangleSelector::TriangleSplittingData too_deep;
    too_deep.triangles_to_split.emplace_back(0, 0);
    const auto encode_chain = [&](auto&& self, unsigned remaining) -> void {
        if (!remaining) { leaf(too_deep, 1u); return; }
        nibble(too_deep, 3u);
        for (unsigned sibling = 0u; sibling < 3u; ++sibling) leaf(too_deep, 0u);
        self(self, remaining - 1u);
    };
    encode_chain(encode_chain, 17u);
    require(too_deep.bitstream.size() == 69u * 4u && req.max_root_nodes == 0u &&
        rejects(too_deep, req, GpuPaintAuthorityReloadImportStatus::BudgetExceeded, GpuPaintEntryFailure::DepthLimit) &&
        report.preflight_failure == PaintDomainPreflightFailure::MaxDepthExceeded &&
        report.root_work_limit == 69u && report.legacy_source_node_count < report.root_work_limit &&
        report.rejected_allocation_bytes == 0u,
        "automatic source-work bounds must preserve the depth limit and previous Store for a 17-level red chain");
    auto folded = deep_red_root(true); limited = req; limited.structural_node_budget = 1u;
    GpuPaintSparseHierarchyStoreOwner folded_owner;
    require(gpu_paint_import_authority_store_from_annotation(folded, limited, folded_owner, report) ==
        GpuPaintAuthorityReloadImportStatus::Imported && report.legacy_source_node_count == source_nodes &&
        report.explicit_node_count == 1u && report.private_peak_bytes < (1u << 20u),
        "large source traversal must not be confused with tiny folded scratch and output");

    // Continue through the real lazy Page source and native final encoder.
    // Painting an independent root keeps the imported large root intact.
    const auto store_receipt = owner.store.snapshot_receipt();
    const auto archive = CanonicalPageSource::create(store_receipt, req.facet_count);
    auto initial = std::make_shared<GpuPaintCanonicalPageReceipt>();
    require(archive && archive->canonical_source && archive->blocks.size() > 1u &&
        GpuPaintCanonicalPageReceipt::prepare_store_projection(archive, store_receipt, req.new_epoch_revision,
            original, req.facet_count, SurfacePaintState::Unpainted, *initial),
        "large imported root must span bounded lazy Page blocks");
    GpuPaintCanonicalStoreOwner page_owner;
    GpuPaintCanonicalStoreShadowReport shadow;
    require(page_owner.seed_store_projection(initial, req.new_epoch_revision, original,
        store_receipt.hierarchy_shared(), 8u, shadow) == GpuPaintCanonicalStoreShadowStatus::Seeded,
        "large imported value establishes exact StoreProjection B0");
    const auto before = page_owner.current_page_baseline();
    const auto edited = GpuPaintWorkingPageArchive::prepare(archive, req.facet_count,
        archive->source_page_capacity, {{archive->source_page_capacity + archive->page_capacity(),
            {1u}, {{3u, 1u, UINT32_MAX, 0u}}, {}}});
    auto terminal = std::make_shared<GpuPaintCanonicalPageReceipt>();
    auto revision = before.revision; ++revision.commit_revision; revision.stroke_id = 1u;
    require(edited && GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(edited, revision,
        req.facet_count, before.default_state, before.revision.commit_revision, revision.stroke_id,
        before.semantic_identity, GpuPaintCanonicalPageAuthorityOperation::Brush, *terminal) ==
            GpuPaintTerminalPageCandidateStatus::Prepared, "Page edit retains the large imported root");
    const auto retention = page_owner.preflight_page_publication(terminal, revision, terminal->page_semantic_identity());
    GpuPaintCanonicalStorePublicationToken transaction;
    require(page_owner.publish_terminal_page_transaction(terminal, revision, terminal->page_semantic_identity(),
        8u, retention, transaction, shadow) == GpuPaintCanonicalStoreShadowStatus::Published &&
        page_owner.commit_page_publication(transaction), "large-root Page terminal commit");
    Model model; auto* volume = model.add_object()->add_volume(mesh);
    volume->mmu_segmentation_facets.set_serialized(data);
    uint64_t mesh_hash = 0u;
    require(gpu_paint_hierarchy_compatibility_mesh_hash(mesh, mesh_hash), "large-root frozen mesh hash");
    SurfacePaintFacetTopology facet_topology; PaintTopologyBuildReport topology_report;
    require(surface_paint_build_facet_topology(mesh.its, facet_topology, topology_report) == PaintTopologyBuildResult::Success,
        "large-root frozen source topology");
    auto topology = std::make_shared<SurfacePaintCompatibilityTopology>();
    auto canonical = std::make_shared<SurfacePaintCanonicalCompatibilityTopology>();
    SurfacePaintCompatibilityBuildReport canonical_report;
    require(gpu_paint_build_hierarchy_compatibility_topology(mesh, facet_topology, *topology) == SurfacePaintCompatibilityResult::Success &&
        surface_paint_build_canonical_compatibility_topology(*topology, *canonical, canonical_report) == SurfacePaintCompatibilityResult::Success,
        "large-root verified compatibility topology");
    GpuPaintHierarchyCompatibilityOwner compatibility;
    GpuPaintHierarchyCompatibilityPrewarmSnapshot warm;
    warm.status = GpuPaintHierarchyCompatibilityPrewarmStatus::Ready; warm.result = SurfacePaintCompatibilityResult::Success;
    warm.volume_id = volume->id().id; warm.mesh_hash = mesh_hash; warm.mesh_revision = revision.mesh_revision;
    warm.facet_count = req.facet_count; warm.topology = topology; warm.canonical_topology = canonical;
    require(gpu_paint_install_hierarchy_compatibility_prewarm(compatibility, warm) == GpuPaintHierarchyCompatibilityStatus::Prepared,
        "large-root install prewarmed topology");
    GpuPaintHierarchyCompatibilityPrepareRequest close;
    close.rollout_stage = GpuPaintHierarchyRolloutStage::HierarchyAuthority; close.volume_id = volume->id().id;
    close.revision = revision; close.mesh_hash = mesh_hash;
    close.source_annotation_timestamp = volume->mmu_segmentation_facets.timestamp();
    close.structural_store_published = true; close.require_live_selector_repair = false;
    close.immutable_worker_inputs = true; cancelled.store(false); close.cancellation_requested = &cancelled;
    close.budget = SurfacePaintCompatibilityBudget::unlimited(); close.preparation_byte_limit = 24u << 20u;
    GpuPaintHierarchyCompatibilityCandidate candidate; GpuPaintHierarchyCompatibilityReport close_report;
    const auto page = page_owner.current_page_baseline();
    require(gpu_paint_prepare_page_final_compatibility(compatibility, page, mesh, close, candidate, close_report) ==
        GpuPaintHierarchyCompatibilityStatus::InvalidInput &&
        volume->mmu_segmentation_facets.get_data() == data,
        "pending large-root work must not publish an incomplete close");
    close.has_pending_work = false; // The terminal Page transaction above has completed.
    auto expected = data; expected.triangles_to_split.emplace_back(1, int(expected.bitstream.size())); leaf(expected, 3u);
    require(gpu_paint_prepare_page_final_compatibility(compatibility, page, mesh, close, candidate, close_report) ==
        GpuPaintHierarchyCompatibilityStatus::Prepared && candidate.selector_data() == expected &&
        gpu_paint_publish_page_final_compatibility(compatibility, candidate, page, mesh,
            volume->mmu_segmentation_facets, close_report) == GpuPaintHierarchyCompatibilityStatus::Published &&
        volume->mmu_segmentation_facets.get_data() == expected,
        "large exact red root must survive import, Page editing and native close without color or topology loss");
}

// User fixture: the persisted paint of facet193, excluding mesh/config data.
// Exercise the actual 3MF annotation loader before the bounded importer.
static void cone_persisted_large_root()
{
    std::ifstream input(std::string(GPU_PAINT_TEST_FIXTURE_DIR) + "/cone_multicolor_root_193.paint");
    std::string wire; std::getline(input, wire);
    if (!wire.empty() && wire.back() == '\r') wire.pop_back();
    require(wire.size() == 118437u, "real cone paint fixture must remain complete");
    Model model;
    auto* volume = model.add_object()->add_volume(make_cube(1., 1., 1.));
    auto& annotation = volume->mmu_segmentation_facets;
    annotation.set_triangle_from_string(193, wire);
    const auto timestamp = annotation.timestamp();
    const auto original_data = annotation.get_data();
    auto req = request(); req.facet_count = 722u;
    req.structural_node_budget = 100000u; req.max_output_bytes = 64u << 20u;
    GpuPaintSparseHierarchyStoreOwner owner;
    GpuPaintAuthorityReloadImportReport report;
    require(gpu_paint_import_authority_store_from_annotation(annotation.get_data(), req, owner, report) ==
        GpuPaintAuthorityReloadImportStatus::Imported && report.legacy_source_node_count == 85569u &&
        report.explicit_node_count == 85569u && report.peak_root_nodes == 85569u &&
        report.root_work_limit == wire.size() && report.rejected_allocation_bytes == 0u &&
        annotation.timestamp() == timestamp && annotation.get_data() == original_data,
        "actual cone facet193 must decode exactly without a fixed 65k source cap or annotation mutation");
    const auto identity = owner.store.identity();
    const auto receipt = owner.store.snapshot_receipt();
    const auto archive = CanonicalPageSource::create(receipt, req.facet_count);
    auto projection = std::make_shared<GpuPaintCanonicalPageReceipt>();
    require(archive && archive->canonical_source && archive->source_root_count == req.facet_count &&
        archive->root(193u) != nullptr && archive->blocks.size() > 1u &&
        GpuPaintCanonicalPageReceipt::prepare_store_projection(archive, receipt, req.new_epoch_revision,
            identity, req.facet_count, SurfacePaintState::Unpainted, *projection),
        "the real cone root must enter the lazy Page archive across bounded blocks");
    GpuPaintCanonicalStoreOwner page_owner; GpuPaintCanonicalStoreShadowReport shadow;
    require(page_owner.seed_store_projection(projection, req.new_epoch_revision, identity,
        receipt.hierarchy_shared(), 8u, shadow) == GpuPaintCanonicalStoreShadowStatus::Seeded &&
        page_owner.current_page_baseline().valid() && page_owner.current_page_baseline().root_count == 722u,
        "real persisted root establishes a valid exact Page display baseline");
    req.max_root_nodes = 65536u;
    require(gpu_paint_import_authority_store_from_annotation(annotation.get_data(), req, owner, report) ==
        GpuPaintAuthorityReloadImportStatus::BudgetExceeded && report.failure == GpuPaintEntryFailure::RootLimit &&
        report.peak_root_nodes == 65537u && report.root_work_limit == 65536u && owner.store.identity() == identity &&
        annotation.timestamp() == timestamp && annotation.get_data() == original_data,
        "an explicit 65k cap must still reject the real fixture atomically as a policy limit");
}

// No GPU/window or large model allocation is needed for admission boundaries.
static void entry_budget_and_actual_charges() {
    constexpr uint64_t gib = 1ull << 30u;
    SurfacePaintHostMemoryTelemetry memory;
    memory.total_bytes = 32u * gib; memory.available_bytes = 17u * gib;
    memory.available_valid = true;
    SurfacePaintHostMemoryStats ledger; ledger.limit_bytes = 12u * gib;
    const auto plan = [&](const auto& ram, uint64_t device = UINT64_MAX) {
        return gpu_paint_plan_entry_preparation(ram, ledger, 80600874u, 8461756u,
            2420040u, 122472852u, sizeof(SurfacePaintHierarchyNodeSnapshot),
            65536u, kGpuPaintEntryTaskCap, device);
    };
    const auto large = plan(memory, 3u * gib);
    require(large.admitted() && large.private_limit > gib && large.private_limit <= kGpuPaintEntryTaskCap &&
        large.private_limit + large.input_bytes + large.downstream_host_reserve <= large.host_headroom,
        "large import has a finite grant including downstream headroom");
    require(!plan(memory, 0u).admitted(), "known zero GPU headroom is pressure");
    const auto history_plan = gpu_paint_plan_entry_preparation(memory, ledger, 80600874u,
        8461756u, 2420040u, 122472852u, sizeof(SurfacePaintHierarchyNodeSnapshot),
        65536u, kGpuPaintEntryTaskCap, 0u, true);
    require(history_plan.admitted() && history_plan.downstream_host_reserve < large.downstream_host_reserve &&
        history_plan.downstream_gpu_reserve == 0u, "history proof charged a concurrent new Page projection");
    auto low = memory; low.available_bytes = gib;
    require(!plan(low).admitted(), "low host memory must reject before freezing input");
    require(!gpu_paint_plan_entry_preparation(memory, ledger, UINT64_MAX, UINT64_MAX,
        UINT64_MAX, UINT64_MAX, 24u, 65536u, kGpuPaintEntryTaskCap).admitted(), "overflow fails closed");
    require(!gpu_paint_plan_entry_fallback(memory, ledger, 8461756u, 4244886u, 122472852u, 8u * gib).admitted,
        "large failed import must not trigger a more expensive legacy expansion");
    require(gpu_paint_plan_entry_fallback(memory, ledger, 1440u, 722u, 10000u, gib).admitted,
        "small exact legacy fallback remains available");

    // Shared copies incur only their actual new metadata, never another node payload.
    const auto before = surface_paint_host_memory().stats().used_bytes;
    {
        SurfacePaintHostMemoryScope quota(1u << 20u);
        {
            SurfacePaintHierarchySnapshot snapshot;
            for (uint32_t i = 0u; i < 5000u; ++i)
                snapshot.nodes.push_back({surface_paint_root_cell_key(i),
                    SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState::Material1});
            const uint64_t owned = quota.used_bytes;
            auto alias = snapshot;
            require(quota.used_bytes == owned, "shared snapshot double-charged nodes");
            SurfacePaintSparseHierarchy hierarchy;
            require(surface_paint_hierarchy_from_canonical_snapshot(alias, hierarchy), "shared hierarchy build");
            require(quota.used_bytes - owned < 4096u, "Store handoff duplicated payload");
        }
        require(quota.valid && quota.used_bytes == 0u && quota.peak_bytes != 0u, "private charges did not retire");
    }
    require(surface_paint_host_memory().stats().used_bytes == before, "global ledger leak");

    auto req = request(); const auto data = fixture();
    GpuPaintSparseHierarchyStoreOwner owner; GpuPaintAuthorityReloadImportReport report;
    require(gpu_paint_import_authority_store_from_annotation(data, req, owner, report) ==
        GpuPaintAuthorityReloadImportStatus::Imported, "quota fixture");
    const auto identity = owner.store.identity();
    const auto peak = report.private_peak_bytes;
    require(peak > 1u && report.completed_root_count == data.triangles_to_split.size(), "actual peak/progress missing");
    req.max_output_bytes = peak;
    require(gpu_paint_import_authority_store_from_annotation(data, req, owner, report) ==
        GpuPaintAuthorityReloadImportStatus::Imported, "exact measured peak should fit");
    req.max_output_bytes = peak - 1u;
    require(gpu_paint_import_authority_store_from_annotation(data, req, owner, report) ==
        GpuPaintAuthorityReloadImportStatus::BudgetExceeded && report.failure == GpuPaintEntryFailure::OutputQuota &&
        report.rejected_allocation_bytes != 0u && owner.store.identity() == identity,
        "quota failure lost the previous value or diagnostic");
    req = request(); req.max_root_nodes = 4u;
    require(gpu_paint_import_authority_store_from_annotation(data, req, owner, report) ==
        GpuPaintAuthorityReloadImportStatus::BudgetExceeded && report.failure == GpuPaintEntryFailure::RootLimit,
        "root limit conflated with RAM pressure");
    req = request(); req.structural_node_budget = 1u;
    require(gpu_paint_import_authority_store_from_annotation(data, req, owner, report) ==
        GpuPaintAuthorityReloadImportStatus::BudgetExceeded && report.failure == GpuPaintEntryFailure::NodeLimit,
        "logical node cap conflated with allocation quota");
    const auto old_limit = surface_paint_host_memory().stats().limit_bytes;
    const auto used = surface_paint_host_memory().stats().used_bytes;
    surface_paint_host_memory().set_limit(used);
    req = request();
    const auto result = gpu_paint_import_authority_store_from_annotation(data, req, owner, report);
    surface_paint_host_memory().set_limit(old_limit);
    require(result == GpuPaintAuthorityReloadImportStatus::BudgetExceeded && report.failure == GpuPaintEntryFailure::HostLedger &&
        owner.store.identity() == identity, "global ledger rejection lost original owner");
}

static void initial_publication_all_targets() {
    const GpuPaintAnnotationTarget targets[] = {GpuPaintAnnotationTarget::MmuSegmentation,
        GpuPaintAnnotationTarget::FdmSupports, GpuPaintAnnotationTarget::Seam, GpuPaintAnnotationTarget::FuzzySkin};
    for (auto target : targets) {
        GpuPaintAuthorityProjectRegistry registry(target);
        GpuPaintAuthorityProjectReport registry_report;
        require(registry.reset_project(3u, registry_report) == GpuPaintAuthorityProjectStatus::Applied, "project");
        const auto data = fixture(target == GpuPaintAnnotationTarget::MmuSegmentation ? 22u : 1u);
        Model model;
        indexed_triangle_set its;
        its.vertices = {Vec3f(0, 0, 0), Vec3f(1, 0, 0), Vec3f(0, 1, 0)};
        its.indices = {Vec3i32(0, 1, 2), Vec3i32(0, 1, 2), Vec3i32(0, 1, 2)};
        const TriangleMesh mesh(its);
        auto* volume = model.add_object()->add_volume(mesh);
        auto& annotation = volume->surface_paint_annotation(target);
        annotation.set_serialized(data);
        const auto timestamp = annotation.timestamp();
        GpuPaintAuthorityRuntimeRestoreRequest req;
        req.rollout_stage = GpuPaintHierarchyRolloutStage::HierarchyAuthority;
        req.key.project_identity = 3u; req.key.object_id = 5u; req.key.volume_id = 19u;
        req.key.mesh_hash = 31u; req.key.annotation_target = target;
        req.facet_count = 3u; req.new_epoch_revision = request().new_epoch_revision;
        req.structural_node_budget = 1000u;
        req.import_max_state = target == GpuPaintAnnotationTarget::MmuSegmentation ? 22u : 2u;
        // New import does not inspect mesh topology or construct a reverse plan.
        TriangleMesh unused_mesh;
        GpuPaintAuthorityRuntimeRestoreCandidate candidate;
        GpuPaintAuthorityRuntimeRestoreReport report;
        require(gpu_paint_prepare_authority_runtime_restore(registry, unused_mesh, annotation, req, candidate, report) ==
            GpuPaintAuthorityRuntimeRestoreStatus::ReadyImported && candidate.ready && candidate.private_registry &&
            report.published_registry_proof && !candidate.compatibility.requires_compatibility_publication(),
            "exact initial publication creates no reverse-conversion obligation");
        require(annotation.timestamp() == timestamp && annotation.get_data() == data, "entry changed persisted paint");
        registry.swap(*candidate.private_registry);
        const auto original = candidate.store.store.identity();
        GpuPaintAuthorityRuntimeRestoreCandidate restored;
        require(gpu_paint_prepare_authority_runtime_restore(registry, unused_mesh, annotation, req, restored, report) ==
            GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable && report.published_registry_proof &&
            restored.store.store.identity() == original && !restored.imported_new_epoch, "same-session reentry reuse");
        GpuPaintAuthorityProjectObservation observation;
        require(registry.observe_volume(req.key, report.annotation_token, false, observation, registry_report) ==
            GpuPaintAuthorityProjectStatus::Ready, "initial annotation observation");
        SurfacePaintAuthorityAdmissionToken admission;
        require(registry.admit_volume(observation, admission, registry_report) == GpuPaintAuthorityProjectStatus::Ready,
            "unchanged original annotation admitted to strict consumer");
        auto wrong_target = req.key;
        wrong_target.annotation_target = target == GpuPaintAnnotationTarget::Seam ? GpuPaintAnnotationTarget::FuzzySkin : GpuPaintAnnotationTarget::Seam;
        require(registry.observe_volume(wrong_target, report.annotation_token, false, observation, registry_report) !=
            GpuPaintAuthorityProjectStatus::Ready, "target partition isolation");

        const auto store_receipt = restored.store.store.snapshot_receipt();
        const auto archive = CanonicalPageSource::create(store_receipt, 3u);
        auto page = std::make_shared<GpuPaintCanonicalPageReceipt>();
        require(GpuPaintCanonicalPageReceipt::prepare_store_projection(archive, store_receipt, req.new_epoch_revision,
            original, 3u, SurfacePaintState::Unpainted, *page), "complete initial Page receipt");
        GpuPaintCanonicalStoreOwner page_owner;
        GpuPaintCanonicalStoreShadowReport page_report;
        require(page_owner.seed_store_projection(page, req.new_epoch_revision, original,
            store_receipt.hierarchy_shared(), 8u, page_report) == GpuPaintCanonicalStoreShadowStatus::Seeded &&
            page_owner.current_page_baseline().valid() && page_owner.current_page_baseline().receipt == page &&
            page_owner.history_size() == 0u, "initial Page is B0, not S1");

        const auto initial_page = page_owner.current_page_baseline();
        const auto publish_clear = [&](uint64_t stroke_id) {
            auto revision = page_owner.current_page_baseline().revision;
            ++revision.commit_revision; revision.stroke_id = stroke_id;
            auto reset = std::make_shared<GpuPaintCanonicalPageReceipt>();
            require(GpuPaintCanonicalPageReceipt::prepare_clear_all(revision,
                page_owner.current_page_baseline().semantic_identity, *reset) == GpuPaintTerminalPageCandidateStatus::Prepared,
                "Page clear from imported origin");
            const auto preflight = page_owner.preflight_page_publication(reset, revision, reset->page_semantic_identity());
            const auto before_clear = page_owner.current();
            GpuPaintCanonicalStorePublicationToken transaction;
            require(page_owner.publish_terminal_page_transaction(reset, revision, reset->page_semantic_identity(),
                8u, preflight, transaction, page_report) == GpuPaintCanonicalStoreShadowStatus::Published,
                "publish Page clear");
            GpuPaintCanonicalPageHistorySnapshot history;
            GpuPaintCanonicalStoreOwner other;
            require(page_owner.publication_predecessor(transaction) == before_clear &&
                !other.publication_predecessor(transaction), "only the publishing owner can checkpoint the pre-clear value");
            require(page_owner.capture_page_history_snapshot(page_owner.current(), history) ==
                GpuPaintCanonicalStoreShadowStatus::Stale, "in-flight history must remain private");
            require(page_owner.commit_page_publication(transaction) &&
                !page_owner.publication_predecessor(transaction), "commit retires pre-clear access");
        };
        const auto navigate = [&](GpuPaintCanonicalStoreHistoryDirection direction) {
            GpuPaintCanonicalStoreHistoryPreflight preflight;
            GpuPaintCanonicalPageBaseline target_page;
            require(page_owner.prepare_page_history_transition(direction, preflight, target_page, page_report) ==
                GpuPaintCanonicalStoreShadowStatus::HistoryPrepared,
                "prepare Page history navigation");
            const auto prepared_accounting = page_report;
            GpuPaintCanonicalStoreHistoryPreflight repeat_preflight;
            GpuPaintCanonicalPageBaseline repeat_target;
            require(page_owner.prepare_page_history_transition(direction, repeat_preflight, repeat_target, page_report) ==
                GpuPaintCanonicalStoreShadowStatus::HistoryPrepared && page_report.retained_accounting_cache_hit &&
                repeat_target.archive == target_page.archive && repeat_target.revision == target_page.revision &&
                page_report.retained_page_estimate_bytes == prepared_accounting.retained_page_estimate_bytes &&
                page_report.retained_current_page_estimate_bytes == prepared_accounting.retained_current_page_estimate_bytes &&
                page_report.history_page_estimate_bytes == prepared_accounting.history_page_estimate_bytes &&
                page_report.predecessor_incremental_page_estimate_bytes == prepared_accounting.predecessor_incremental_page_estimate_bytes,
                "repeated private Page preparation must reuse exact scalar accounting without changing its target");
            require(page_owner.commit_history_transition(preflight, page_report) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched &&
                !page_report.retained_accounting_cache_hit,
                "Page history navigation");
            return target_page;
        };
        publish_clear(1u);
        const auto painted_value = page_owner.current();
        const auto painted_page = page_owner.current_page_baseline();
        {
            const uint64_t retained_budget = page_report.retained_budget_bytes;
            page_owner.set_retained_budget(retained_budget + 1u);
            GpuPaintCanonicalStoreHistoryPreflight budget_preflight;
            GpuPaintCanonicalPageBaseline budget_target;
            require(page_owner.prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Current,
                budget_preflight, budget_target, page_report) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
                !page_report.retained_accounting_cache_hit && page_report.retained_budget_bytes == retained_budget + 1u &&
                budget_target.archive == painted_page.archive && page_owner.history_size() == 1u &&
                page_owner.history_cursor() == 1u,
                "budget changes must invalidate diagnostic accounting without changing exact Page history");
            page_owner.set_retained_budget(retained_budget);
        }
        for (unsigned cycle = 0u; cycle < 3u; ++cycle) {
            const auto undo = navigate(GpuPaintCanonicalStoreHistoryDirection::Undo);
            require(undo.receipt == initial_page.receipt && undo.archive == initial_page.archive &&
                undo.canonical_source == initial_page.canonical_source && undo.revision == initial_page.revision &&
                undo.semantic_identity == initial_page.semantic_identity, "Page Undo lost imported B0");
            require(page_owner.current()->kind() == GpuPaintCanonicalStoreValueKind::StoreProjection &&
                !undo.page_authority && !page_owner.page_authority_active() && page_report.raw_exact &&
                page_report.history_page_owner_reused && page_owner.history_size() == 1u &&
                page_owner.history_cursor() == 0u, "Undo must retain B0 kind and Page redo branch");
            const auto redo = navigate(GpuPaintCanonicalStoreHistoryDirection::Redo);
            require(page_owner.current() == painted_value && redo.receipt == painted_page.receipt &&
                redo.archive == painted_page.archive && redo.revision == painted_page.revision &&
                redo.semantic_identity == painted_page.semantic_identity && page_owner.page_authority_active() &&
                page_report.history_page_owner_reused && page_owner.history_size() == 1u &&
                page_owner.history_cursor() == 1u, "Redo must restore the retained Page, not legacy B0");
        }
        (void)navigate(GpuPaintCanonicalStoreHistoryDirection::Undo);
        GpuPaintCanonicalStoreHistoryPreflight stale_redo;
        GpuPaintCanonicalPageBaseline stale_target;
        const auto origin_value = page_owner.current();
        require(page_owner.prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Redo,
            stale_redo, stale_target, page_report) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
            page_owner.current() == origin_value && page_owner.history_cursor() == 0u,
            "private history preparation changed the visible owner");
        publish_clear(2u);
        const auto branch_value = page_owner.current();
        require(page_owner.commit_history_transition(stale_redo, page_report) == GpuPaintCanonicalStoreShadowStatus::Stale &&
            page_owner.current() == branch_value && page_owner.history_size() == 1u && page_owner.history_cursor() == 1u,
            "a new edit must invalidate a prepared redo without losing its own history");
        GpuPaintCanonicalStoreHistoryPreflight no_redo;
        GpuPaintCanonicalPageBaseline no_target;
        require(page_owner.prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Redo,
            no_redo, no_target, page_report) == GpuPaintCanonicalStoreShadowStatus::MissingHistory,
            "new edit retained the discarded redo branch");

        // ClearAll is a transaction; its Undo must restore the entire imported
        // value. Redo and branching operate from that same immutable origin.
        SurfacePaintSparseStructuralStore store =
            static_cast<const SurfacePaintSparseStructuralStore&>(restored.store.store);
        const auto before = store.hierarchy().snapshot();
        SurfacePaintHierarchySnapshot cleared;
        SurfacePaintSparseStructuralTransaction transaction;
        const std::vector<SurfacePaintCellKey> roots{surface_paint_root_cell_key(0u), surface_paint_root_cell_key(2u)};
        auto next = store.revision(); ++next.commit_revision; ++next.stroke_id;
        require(surface_paint_build_sparse_structural_transaction(before, cleared, store.revision(), next, roots, transaction) ==
            SurfacePaintSparseStructuralStoreStatus::Applied, "clear transaction");
        auto empty = std::make_shared<SurfacePaintSparseHierarchy>();
        SurfacePaintSparseStructuralCandidate pending;
        require(store.prepare_verified_shared(transaction, cleared, empty, pending) == SurfacePaintSparseStructuralStoreStatus::Applied &&
            store.publish(pending) == SurfacePaintSparseStructuralStoreStatus::Applied, "publish clear");
        require(store.undo() == SurfacePaintSparseStructuralStoreStatus::Applied && store.identity() == original,
            "Undo first edit restores painted 3MF");
        require(store.redo() == SurfacePaintSparseStructuralStoreStatus::Applied && store.hierarchy().snapshot().nodes.empty(),
            "Redo clear");
        require(store.undo() == SurfacePaintSparseStructuralStoreStatus::Applied && store.identity() == original,
            "second Undo retains B0");

        // Publish this retained B0 + redo history, then simulate application
        // history loading the empty value and the original nonminimal wire.
        auto proof_request = request(); proof_request.new_epoch_revision = store.revision();
        GpuPaintSparseHierarchyStoreOwner proof_value;
        GpuPaintAuthorityReloadImportReport proof;
        require(gpu_paint_import_authority_store_from_annotation(data, proof_request, proof_value, proof) ==
            GpuPaintAuthorityReloadImportStatus::Imported && proof_value.store.identity() == store.identity(),
            "original bytes exact proof");
        GpuPaintAuthorityProjectClaim claim;
        claim.key = req.key; claim.authority.volume_id = req.key.volume_id;
        claim.authority.mesh_hash = req.key.mesh_hash;
        claim.authority.store_revision = store.revision(); claim.authority.store_identity = store.identity();
        restored.store.store = std::move(store);
        require(registry.claim_canonical_store(claim, restored.store, registry_report) ==
            GpuPaintAuthorityProjectStatus::Applied, "claim retained history");
        GpuPaintAuthorityProjectPublication publication;
        publication.key = req.key; publication.authority.claim = claim.authority;
        publication.authority.barrier = proof.exact_import_barrier;
        publication.authority.annotation_token = proof.annotation_token;
        require(registry.publish(publication, registry_report) == GpuPaintAuthorityProjectStatus::Applied,
            "publish retained history");
        TriangleSelector::TriangleSplittingData empty_data;
        annotation.set_serialized(empty_data);
        const auto empty_timestamp = annotation.timestamp();
        GpuPaintAuthorityRuntimeRestoreCandidate empty_history;
        const auto empty_status = gpu_paint_prepare_authority_runtime_restore(
            registry, unused_mesh, annotation, req, empty_history, report);
        if (empty_status != GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable ||
                !report.history_reconciled || !empty_history.private_registry ||
                empty_history.store.store.identity().explicit_node_count != 0u ||
                empty_history.store.store.undo_depth() != 1u || empty_history.store.store.redo_depth() != 0u) {
            std::cerr << "empty history target=" << unsigned(target)
                << " status=" << gpu_paint_authority_runtime_restore_status_name(empty_status)
                << " durable=" << unsigned(report.durable_status) << " core=" << unsigned(report.core_status)
                << " registry=" << unsigned(report.registry_status) << " reconciled=" << report.history_reconciled
                << " new_epoch=" << empty_history.imported_new_epoch << " private=" << bool(empty_history.private_registry)
                << " nodes=" << empty_history.store.store.identity().explicit_node_count
                << " undo=" << empty_history.store.store.undo_depth()
                << " redo=" << empty_history.store.store.redo_depth() << '\n';
        }
        require(empty_status == GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable && report.history_reconciled &&
            !empty_history.imported_new_epoch && empty_history.private_registry &&
            empty_history.store.store.identity().explicit_node_count == 0u &&
            empty_history.store.store.undo_depth() == 1u && empty_history.store.store.redo_depth() == 0u,
            "empty annotation selects retained clear, not a new epoch");
        require(annotation.timestamp() == empty_timestamp && annotation.get_data() == empty_data,
            "history import mutated empty annotation");
        registry.swap(*empty_history.private_registry);
        annotation.set_serialized(data);
        const auto original_timestamp = annotation.timestamp();
        GpuPaintAuthorityRuntimeRestoreCandidate original_history;
        require(gpu_paint_prepare_authority_runtime_restore(registry, unused_mesh, annotation, req, original_history, report) ==
            GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable && report.history_reconciled &&
            !original_history.imported_new_epoch && original_history.private_registry &&
            original_history.store.store.identity() == original &&
            original_history.store.store.undo_depth() == 0u && original_history.store.store.redo_depth() == 1u,
            "nonminimal original wire selects retained B0 and preserves redo");
        require(annotation.timestamp() == original_timestamp && annotation.get_data() == data,
            "history import normalized persisted annotation");
        registry.swap(*original_history.private_registry);
        require(registry.observe_volume(req.key, report.annotation_token, false, observation, registry_report) ==
            GpuPaintAuthorityProjectStatus::Ready &&
            registry.admit_volume(observation, admission, registry_report) == GpuPaintAuthorityProjectStatus::Ready,
            "rebased exact history proof admits strict consumer");
    }
}
static void cold_history_adoption_preserves_undo_and_redo()
{
    const auto ledger_before = surface_paint_host_memory().stats().used_bytes;
    {
        constexpr uint32_t roots = 3u;
        const SurfacePaintRevision origin_revision{1u, 1u, 1u, 0u};
        const auto origin = CanonicalPageSource::create_default(roots, SurfacePaintState::Unpainted);
        GpuPaintCanonicalStoreOwner owner;
        GpuPaintCanonicalStoreShadowReport shadow;
        require(origin && owner.seed_page_baseline(
            GpuPaintCanonicalPageBaseline::from_implicit_default(origin, origin_revision), 8u, shadow) ==
                GpuPaintCanonicalStoreShadowStatus::Seeded, "cold history default baseline");
        GpuPaintArchivePage payload{};
        for (uint32_t child = 0u; child < 4u; ++child) {
            payload[child * 4u] = child + 1u;
            payload[child * 4u + 1u] = 1u;
            payload[child * 4u + 2u] = UINT32_MAX;
        }
        payload[16u] = UINT32_MAX;
        payload[17u] = 1u;
        payload[18u] = 3u; // Full split metadata matching the branch root.
        const auto first_archive = GpuPaintWorkingPageArchive::prepare(origin, roots, 1u,
            {{1u, {0u}, {{255u, 3u, 1u, 1u}}, {payload}}});
        const auto publish = [&](const auto& archive, SurfacePaintRevision revision) {
            const auto predecessor = owner.current_page_baseline();
            auto receipt = std::make_shared<GpuPaintCanonicalPageReceipt>();
            require(bool(archive), "cold history archive fixture");
            require(GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
                archive, revision, roots, SurfacePaintState::Unpainted,
                predecessor.revision.commit_revision, revision.stroke_id, predecessor.semantic_identity,
                GpuPaintCanonicalPageAuthorityOperation::Brush, *receipt) ==
                    GpuPaintTerminalPageCandidateStatus::Prepared, "cold history terminal fixture");
            const auto retention = owner.preflight_page_publication(receipt, revision, receipt->page_semantic_identity());
            require(retention.retained_budget_bytes == 3ull * 1024ull * 1024ull * 1024ull,
                "production history retention must default to 3 GiB");
            if (revision.stroke_id == 2u) {
                // Test real Page publication at a scaled boundary, without
                // allocating several GiB solely to exercise retention policy.
                GpuPaintCanonicalStoreOwner limited;
                GpuPaintCanonicalStoreShadowReport limited_report;
                require(limited.seed_page_baseline(
                    GpuPaintCanonicalPageBaseline::from_implicit_default(origin, origin_revision), 8u, limited_report) ==
                    GpuPaintCanonicalStoreShadowStatus::Seeded, "budget boundary origin");
                const auto first_retention = limited.preflight_page_publication(
                    predecessor.receipt, predecessor.revision, predecessor.semantic_identity);
                GpuPaintCanonicalStorePublicationToken limited_token;
                require(limited.publish_terminal_page_transaction(predecessor.receipt, predecessor.revision,
                    predecessor.semantic_identity, 8u, first_retention, limited_token, limited_report) ==
                    GpuPaintCanonicalStoreShadowStatus::Published && limited.commit_page_publication(limited_token),
                    "budget boundary painted predecessor");
                const auto before = limited.current();
                const auto required = retention.predecessor_incremental_page_estimate_bytes;
                require(required > 1u, "budget fixture needs a distinct predecessor allocation");
                limited.set_retained_budget(required - 1u);
                const auto retained_history = limited.history_size();
                const auto denied = limited.preflight_page_publication(receipt, revision, receipt->page_semantic_identity());
                require(denied.valid && denied.predecessor_available && !denied.predecessor_fits_budget &&
                    limited.publish_terminal_page_transaction(receipt, revision, receipt->page_semantic_identity(),
                        8u, denied, limited_token, limited_report) == GpuPaintCanonicalStoreShadowStatus::Stale &&
                    !limited_token.armed() && limited.current() == before && limited.history_size() == retained_history,
                    "history over budget must reject publication without losing the previous painting");
                limited.set_retained_budget(required);
                const auto admitted = limited.preflight_page_publication(receipt, revision, receipt->page_semantic_identity());
                require(admitted.valid && admitted.predecessor_fits_budget &&
                    limited.publish_terminal_page_transaction(receipt, revision, receipt->page_semantic_identity(),
                        8u, admitted, limited_token, limited_report) == GpuPaintCanonicalStoreShadowStatus::Published &&
                    limited.commit_page_publication(limited_token),
                    "history exactly at the cap must publish");
                GpuPaintCanonicalStoreHistoryPreflight undo_preflight;
                GpuPaintCanonicalPageBaseline undo_target;
                require(limited.prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Undo,
                    undo_preflight, undo_target, limited_report) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
                    undo_target.semantic_identity == predecessor.semantic_identity &&
                    limited.commit_history_transition(undo_preflight, limited_report) ==
                        GpuPaintCanonicalStoreShadowStatus::HistorySwitched,
                    "history exactly at the cap must retain its painted Undo predecessor");
                limited.reset();
                limited.retained_report(limited_report);
                require(limited_report.retained_budget_bytes == 3ull * 1024ull * 1024ull * 1024ull &&
                    !limited.current() && limited.history_size() == 0u,
                    "reset must restore the 3 GiB default and release previous history");
            }
            GpuPaintCanonicalStorePublicationToken token;
            require(owner.publish_terminal_page_transaction(receipt, revision, receipt->page_semantic_identity(),
                8u, retention, token, shadow) == GpuPaintCanonicalStoreShadowStatus::Published &&
                owner.commit_page_publication(token), "cold history original publication");
        };
        publish(first_archive, {1u, 1u, 2u, 1u});
        const auto first_identity = owner.current_page_baseline().semantic_identity;
        const auto second_archive = GpuPaintWorkingPageArchive::prepare(first_archive, roots, 1u,
            {{1u + first_archive->page_capacity(), {1u}, {{5u, 1u, UINT32_MAX, 0u}}, {}}});
        publish(second_archive, {1u, 1u, 3u, 2u});
        const auto second_identity = owner.current_page_baseline().semantic_identity;
        const auto navigate = [&](GpuPaintCanonicalStoreHistoryDirection direction) {
            GpuPaintCanonicalStoreHistoryPreflight preflight;
            GpuPaintCanonicalPageBaseline target;
            require(owner.prepare_page_history_transition(direction, preflight, target, shadow) ==
                GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
                owner.commit_history_transition(preflight, shadow) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched,
                "cold history directed navigation");
            return target;
        };
        navigate(GpuPaintCanonicalStoreHistoryDirection::Undo);
        const auto original_value = owner.current();
        const auto original_page = owner.current_page_baseline();
        owner.retained_report(shadow);
        require(shadow.retained_unique_raw_page_block_estimate_bytes != 0u &&
            shadow.retained_cpu_projection_estimate_bytes == 0u && owner.history_cursor() == 1u &&
            owner.history_size() == 2u, "cold pressure must include shared current and redo payload");
        const auto prepare = [&](auto& notifications) {
            auto signal = std::make_shared<std::promise<void>>();
            auto done = signal->get_future();
            notifications = std::make_shared<std::atomic<unsigned>>(0u);
            GpuPaintCanonicalStoreColdHistoryReport report;
            std::shared_ptr<GpuPaintCanonicalStoreColdHistoryPreparation> handle;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            do {
                handle = owner.prepare_cold_history(report, [signal, count = notifications]() {
                    count->fetch_add(1u);
                    signal->set_value();
                });
                if (handle || !report.retryable) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            } while (std::chrono::steady_clock::now() < deadline);
            require(bool(handle), "cold history worker launch or retirement slot");
            require(done.wait_until(deadline) == std::future_status::ready &&
                owner.poll_cold_history(handle, report) == GpuPaintCanonicalStoreColdHistoryStatus::Ready &&
                notifications->load() == 1u, "cold history must send one completed notification");
            return handle;
        };
        std::shared_ptr<std::atomic<unsigned>> notifications;
        auto cold = prepare(notifications);
        require(owner.current() == original_value && owner.history_cursor() == 1u,
            "background preparation changed the live history");
        GpuPaintCanonicalStoreColdHistoryReport report;
        GpuPaintCanonicalStorePublicationToken token;
        {
            auto revision = original_page.revision;
            ++revision.commit_revision;
            revision.stroke_id = 3u;
            auto clear = std::make_shared<GpuPaintCanonicalPageReceipt>();
            require(GpuPaintCanonicalPageReceipt::prepare_clear_all(revision, original_page.semantic_identity, *clear) ==
                    GpuPaintTerminalPageCandidateStatus::Prepared, "prepare ClearAll on a redo branch");
            const auto retention = owner.preflight_page_publication(clear, revision, clear->page_semantic_identity(), cold);
            require(owner.publish_terminal_page_transaction(clear, revision, clear->page_semantic_identity(),
                8u, retention, token, shadow, cold) == GpuPaintCanonicalStoreShadowStatus::Published,
                "publish ClearAll with a cold predecessor");
            const auto retained = owner.publication_predecessor(token);
            require(retained && retained != original_value &&
                retained->page_baseline().archive->cold_origin.lock() == original_page.archive &&
                retained->page_baseline().semantic_identity == original_page.semantic_identity,
                "ClearAll must checkpoint the cold predecessor without pinning the raw graph");
            require(owner.abort_page_publication(token, shadow) && !owner.publication_predecessor(token) &&
                owner.current() == original_value && owner.history_cursor() == 1u && owner.history_size() == 2u,
                "aborted ClearAll must restore the original value and redo branch");
        }
        cold.reset();
        cold = prepare(notifications);
        require(owner.adopt_cold_history(cold, token, report) && token.armed() &&
            !owner.publication_predecessor(token) &&
            owner.current_page_baseline().archive != original_page.archive &&
            owner.current_page_baseline().semantic_identity == original_page.semantic_identity &&
            owner.current_page_baseline().revision == original_page.revision &&
            owner.history_cursor() == 1u && owner.history_size() == 2u,
            "physical adoption must preserve revisions and the full redo branch");
        require(owner.abort_page_publication(token, shadow) && owner.current() == original_value &&
            owner.current_page_baseline().archive == original_page.archive && owner.history_cursor() == 1u,
            "failed display rebind must restore exact raw owners");
        require(!owner.adopt_cold_history(cold, token, report) && !token.armed(),
            "abort epoch must invalidate the prepared cold graph");
        cold.reset();
        cold = prepare(notifications);
        require(owner.adopt_cold_history(cold, token, report) && owner.commit_page_publication(token),
            "commit physical-only migration");
        const auto migrated = owner.current_page_baseline();
        GpuPaintArchivePage readback{};
        require(migrated.archive->cold_origin.lock() == original_page.archive &&
            migrated.archive->read_page(migrated.archive->root(0u)->node[2u], readback) && readback == payload,
            "cold migration changed physical child data");
        owner.retained_report(shadow);
        require(shadow.retained_unique_raw_page_block_estimate_bytes == 0u &&
            shadow.retained_cpu_projection_estimate_bytes == 0u,
            "adoption must remove raw ownership from history without materializing a Store");
        cold.reset();
        require(navigate(GpuPaintCanonicalStoreHistoryDirection::Redo).semantic_identity == second_identity &&
            owner.current_page_baseline().archive->cold_origin.lock() == second_archive,
            "cold migration lost the redo value");
        require(navigate(GpuPaintCanonicalStoreHistoryDirection::Undo).semantic_identity == first_identity &&
            navigate(GpuPaintCanonicalStoreHistoryDirection::Undo).archive == origin &&
            navigate(GpuPaintCanonicalStoreHistoryDirection::Redo).semantic_identity == first_identity &&
            navigate(GpuPaintCanonicalStoreHistoryDirection::Redo).semantic_identity == second_identity,
            "cold history must navigate through the unchanged implicit origin");
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (surface_paint_host_memory().stats().used_bytes != ledger_before &&
           std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    require(surface_paint_host_memory().stats().used_bytes == ledger_before,
        "retired cold worker must release frozen and cold graph charges");
}

int main(int argc, char** argv) try {
    if (argc == 2 && std::string(argv[1]) == "--cut-gpu-reentry-only") {
        cut_gpu_reentry_regression::run();
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--cone-multicolor-root") {
        cone_persisted_large_root();
        std::cout << "cone multicolor persisted root entry checks passed\n";
        return 0;
    }
    require(argc == 1, "unknown entry-import test selection");
    heterogeneous_root_canonical_order(); exact_and_failure_atomic(); large_root_import_and_close(); cone_persisted_large_root();
    cut_gpu_reentry_regression::run();
    entry_budget_and_actual_charges(); initial_publication_all_targets();
    cold_history_adoption_preserves_undo_and_redo();
    std::cout << "complete entry import tests passed\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n'; return 1;
}
