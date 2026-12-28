#include "slic3r/GUI/GpuSurfacePaint/Authority/PersistentHierarchyJournal.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Working/PersistentHierarchyWorkingRuntime.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintCompatibilityMaterialization.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintDomainPreflight.hpp"
#include <algorithm>
#include <iostream>
#include <limits>
#include <stdexcept>

using namespace Slic3r;
using namespace Slic3r::GUI;
static void require(bool ok, const char* message)
{
    if (!ok) throw std::runtime_error(message);
}
static SurfacePaintState color(unsigned value) { return static_cast<SurfacePaintState>(value); }
static SurfacePaintRevision revision()
{
    SurfacePaintRevision value;
    value.mesh_revision = 1; value.domain_revision = 2;
    value.commit_revision = 3; value.stroke_id = 4;
    return value;
}
static void check_parallel_key_chains()
{
    const auto rev = revision();
    GpuPaintPersistentHierarchyWorkingJournalReadback raw;
    raw.mesh_revision = rev.mesh_revision; raw.domain_revision = rev.domain_revision;
    raw.base_commit_revision = rev.commit_revision; raw.stroke_id = rev.stroke_id;
    raw.update_serial = 5;
    constexpr uint32_t facets = 8193;
    // Interleaved keys, chained repaint/erase, and net-no-change groups. The
    // last key group crosses the naive quarter cuts of the sorted record list.
    for (uint32_t pass = 0; pass < 3; ++pass) {
        for (uint32_t facet = 0; facet < facets; ++facet) {
            GpuPaintPersistentHierarchyJournalGpuRecord record;
            record.facet_id = facet;
            record.before_kind = record.after_kind = uint32_t(SurfacePaintHierarchyNodeKind::Uniform);
            const uint32_t chain[] = {0u, 6u, 32u, 64u};
            record.before_state = chain[pass];
            record.after_state = pass == 2 ? (facet % 2 ? 64u : 0u) : chain[pass + 1u];
            record.physical_node_kind = uint32_t(GpuPaintSparseParentKind::Root);
            record.physical_node_index = facet;
            record.append_ordinal = uint32_t(raw.records.size());
            raw.records.push_back(record);
        }
    }
    SurfacePaintHierarchyJournalV2 parallel, generic;
    GpuPaintPersistentHierarchyJournalReport report;
    require(gpu_paint_canonicalize_persistent_hierarchy_journal_readback(raw, rev, 5, facets,
        raw.records.size(), parallel, report) == GpuPaintPersistentHierarchyJournalStatus::Applied,
        "parallel key canonicalization");
    require(report.parallel_key_ranges == 4 && parallel.deltas.size() == facets / 2,
        "parallel key groups and no-op compaction");
    // Sparse sequence numbers deliberately select the independent generic
    // Mutation canonicalizer; the logical journal and wire bytes must agree.
    for (auto& record : raw.records) record.append_ordinal = record.append_ordinal * 2u + 1u;
    require(gpu_paint_canonicalize_persistent_hierarchy_journal_readback(raw, rev, 5, facets,
        raw.records.size(), generic, report) == GpuPaintPersistentHierarchyJournalStatus::Applied,
        "generic key canonicalization");
    require(!report.dense_gpu_fast_path && generic == parallel, "generic/parallel exact journal");
    std::vector<uint8_t> first, second;
    const auto unlimited = std::numeric_limits<uint64_t>::max();
    require(surface_paint_encode_hierarchy_journal_v2(parallel, unlimited, first) ==
        SurfacePaintHierarchyJournalV2Result::Applied, "parallel journal wire");
    require(surface_paint_encode_hierarchy_journal_v2(generic, unlimited, second) ==
        SurfacePaintHierarchyJournalV2Result::Applied && first == second, "identical journal wire bytes");
    for (size_t i = 0; i < raw.records.size(); ++i) raw.records[i].append_ordinal = uint32_t(i);
    raw.records[facets + 100].before_state = 4; // break one chain inside a worker range
    const auto preserved = parallel;
    require(gpu_paint_canonicalize_persistent_hierarchy_journal_readback(raw, rev, 5, facets,
        raw.records.size(), parallel, report) == GpuPaintPersistentHierarchyJournalStatus::CanonicalizationRejected &&
        report.canonicalization_result == SurfacePaintHierarchyJournalV2Result::BrokenChain && parallel == preserved,
        "broken key chain rejects atomically");
    raw.records[facets + 100].before_state = 6;
    raw.records[0].level = 1;
    raw.records[0].physical_node_kind = uint32_t(GpuPaintSparseParentKind::ChildNode);
    raw.records[0].physical_expected_generation = 1;
    raw.records[0].physical_observed_generation = 2;
    require(gpu_paint_canonicalize_persistent_hierarchy_journal_readback(raw, rev, 5, facets,
        raw.records.size(), parallel, report) == GpuPaintPersistentHierarchyJournalStatus::CanonicalizationRejected &&
        report.canonicalization_result == SurfacePaintHierarchyJournalV2Result::StalePhysicalGeneration &&
        parallel == preserved, "parallel path still rejects stale GPU allocation proof");
}
static void check_parallel_snapshot()
{
    SurfacePaintHierarchySnapshot baseline, expected;
    SurfacePaintHierarchyJournalV2 journal;
    journal.revision = revision(); journal.facet_count = 4099u * 2u;
    std::vector<SurfacePaintHierarchyNodeSnapshot> expected_nodes;
    for (uint32_t facet = 0; facet < journal.facet_count; ++facet) {
        const auto root = surface_paint_root_cell_key(facet);
        if (facet % 2) {
            // Unchanged roots straddle worker and compact-block boundaries.
            baseline.nodes.push_back({root, SurfacePaintHierarchyNodeKind::Uniform, color(2)});
            expected_nodes.push_back({root, SurfacePaintHierarchyNodeKind::Uniform, color(2)});
            continue;
        }
        SurfacePaintHierarchyJournalV2Delta parent;
        parent.key = root;
        parent.after.kind = SurfacePaintHierarchyNodeKind::Mixed;
        parent.after.state = SurfacePaintState::Invalid; parent.after.child_count = 4;
        expected_nodes.push_back({root, SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid});
        for (uint8_t c = 0; c < 4; ++c) {
            require(surface_paint_child_cell_key(root, static_cast<SurfacePaintChild>(c), parent.after.children[c]),
                "child key");
            SurfacePaintHierarchyJournalV2Delta child;
            child.key = parent.after.children[c]; child.after.state = color(c + 1u);
            journal.deltas.push_back(child);
            expected_nodes.push_back({child.key, SurfacePaintHierarchyNodeKind::Uniform, child.after.state});
        }
        journal.deltas.push_back(parent);
    }
    std::sort(journal.deltas.begin(), journal.deltas.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    std::sort(expected_nodes.begin(), expected_nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    expected.nodes.assign(expected_nodes.begin(), expected_nodes.end());
    SurfacePaintHierarchySnapshot parallel, serial;
    GpuPaintPersistentHierarchyJournalReport parallel_report, serial_report;
    require(gpu_paint_apply_persistent_hierarchy_journal_snapshot(baseline, journal, journal.revision,
        1000000u, parallel, parallel_report) == GpuPaintPersistentHierarchyJournalStatus::Applied,
        "parallel snapshot apply");
    require(parallel_report.parallel_snapshot_ranges == 4 && parallel == expected,
        "parallel snapshot matches independently constructed quadtree");
    require(gpu_paint_apply_persistent_hierarchy_journal_snapshot(baseline, journal, journal.revision,
        expected.nodes.size(), serial, serial_report) == GpuPaintPersistentHierarchyJournalStatus::Applied,
        "tight node budget keeps serial path");
    require(serial_report.parallel_snapshot_ranges == 0 && serial == expected &&
        serial_report.touched_roots == parallel_report.touched_roots &&
        serial_report.actual_identity == parallel_report.actual_identity, "serial/parallel full identity");
    const size_t broken = journal.deltas.size() * 3u / 4u;
    journal.deltas[broken].before.state = color(5);
    require(gpu_paint_apply_persistent_hierarchy_journal_snapshot(baseline, journal, journal.revision,
        1000000u, parallel, parallel_report) == GpuPaintPersistentHierarchyJournalStatus::BeforeMismatch &&
        parallel_report.before_mismatch_delta_index == broken && parallel == expected,
        "parallel mismatch keeps global index and private output");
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
        report.leaf_edge_payload_bytes == plan.leaf_edges.size() * 20u, "compact real payload accounting");
    bool saw_max_level = false;
    for (const auto& edge : plan.leaf_edges) {
        const auto& leaf = plan.nodes[edge.leaf_node_index];
        SurfacePaintDyadicTriangle triangle;
        require(surface_paint_cell_dyadic_triangle(leaf.key, triangle), "exact dyadic geometry");
        const auto& a = triangle.vertices[edge.local_edge].numerator;
        const auto& b = triangle.vertices[(edge.local_edge + 1u) % 3u].numerator;
        const auto axis = (edge.line_axis + 2u) % 3u;
        require(uint64_t(edge.line_index) == a[edge.line_axis] &&
            uint64_t(edge.interval_index) == std::min(a[axis], b[axis]), "lossless edge coordinates");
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
    static_assert(kSurfacePaintMaterialCount == 64u, "Update matching GLSL palette/range when the application limit changes");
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
    for (uint64_t state : {65ull, 254ull, 255ull, 256ull, 0x100000000ull})
        require(!surface_paint_state_code_is_valid(state), "raw invalid state cannot alias an allowed byte");
    require(surface_paint_hierarchy_state_is_valid(SurfacePaintState::Inherited) &&
        !surface_paint_state_is_valid(SurfacePaintState::Inherited), "Inherited remains structural only");
}
int main()
{
    try {
        check_all_materials_legacy_roundtrip();
        check_parallel_key_chains();
        check_parallel_snapshot();
        check_compatibility_peak_and_coordinates();
        std::cout << "CPU data-chain regression passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
