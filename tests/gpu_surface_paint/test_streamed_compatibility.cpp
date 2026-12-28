#include "libslic3r/SurfacePaint/SurfacePaintCompatibilityMaterialization.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintSparseStructuralStore.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintBackgroundWork.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintDomainPreflight.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <tbb/task_arena.h>

using namespace Slic3r;
namespace {
using Result = SurfacePaintCompatibilityResult;
void check(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
void add_tree(std::vector<SurfacePaintHierarchyNodeSnapshot>& nodes, SurfacePaintCellKey key, unsigned depth, bool full = false)
{
    if (depth == 0u) {
        // Distinct states include the extended nibble grammar and erased NONE.
        const SurfacePaintState states[] {SurfacePaintState::Unpainted,
            SurfacePaintState::Material2, SurfacePaintState::Material3, static_cast<SurfacePaintState>(63u)};
        const auto last_child = (key.child_path >> (2u * (key.level - 1u))) & 3u;
        nodes.push_back({key, SurfacePaintHierarchyNodeKind::Uniform, states[last_child]});
        return;
    }
    nodes.push_back({key, SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid});
    for (uint8_t i = 0u; i < 4u; ++i) {
        SurfacePaintCellKey child;
        check(surface_paint_child_cell_key(key, static_cast<SurfacePaintChild>(i), child), "child key");
        add_tree(nodes, child, (full || i == 0u) ? depth - 1u : 0u, full);
    }
}
SurfacePaintCompatibilityTopology topology(uint32_t count, bool reverse)
{
    SurfacePaintCompatibilityTopology t;
    t.facet_count = count;
    for (uint32_t facet = 0; facet < count; ++facet)
        for (uint8_t edge = 0; edge < 3u; ++edge) {
            SurfacePaintCompatibilityFacetAdjacency e;
            e.facet_id = facet; e.source_edge = edge;
            t.facet_edges.push_back(e);
        }
    // A deep root at the first batch and a shallow one in the last batch.
    t.facet_edges[0].neighbor_facet_id = count - 2u;
    t.facet_edges[0].neighbor_source_edge = 1u;
    t.facet_edges[0].reverse_interval = reverse;
    auto& reciprocal = t.facet_edges[size_t(count - 2u) * 3u + 1u];
    reciprocal.neighbor_facet_id = 0u;
    reciprocal.neighbor_source_edge = 0u;
    reciprocal.reverse_interval = reverse;
    // A painted root next to an omitted uniform Unpainted root.
    t.facet_edges[1].neighbor_facet_id = count - 1u;
    t.facet_edges[1].neighbor_source_edge = 2u;
    t.facet_edges[1].reverse_interval = true;
    auto& omitted = t.facet_edges[size_t(count - 1u) * 3u + 2u];
    omitted.neighbor_facet_id = 0u; omitted.neighbor_source_edge = 1u; omitted.reverse_interval = true;
    return t;
}
void run(bool reverse)
{
    constexpr uint32_t facets = 30'001u;
    std::vector<SurfacePaintHierarchyNodeSnapshot> nodes;
    for (uint32_t facet = 0u; facet + 1u < facets; ++facet)
        add_tree(nodes, surface_paint_root_cell_key(facet), facet == 0u ? 4u : 1u);
    std::sort(nodes.begin(), nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    SurfacePaintHierarchySnapshot snapshot;
    snapshot.nodes.assign(nodes.begin(), nodes.end());
    check(surface_paint_hierarchy_snapshot_is_valid(snapshot), "canonical fixture");
    auto raw = topology(facets, reverse);
    SurfacePaintCanonicalCompatibilityTopology canonical;
    SurfacePaintCompatibilityBuildReport report;
    check(surface_paint_build_canonical_compatibility_topology(raw, canonical, report) == Result::Success, "canonical topology");
    const auto unlimited = SurfacePaintCompatibilityBudget::unlimited();
    SurfacePaintCompatibilityMaterializationPlan reference, streamed;
    check(surface_paint_build_compatibility_materialization(snapshot, canonical, unlimited, reference, report) == Result::Success,
        "reference plan");
    check(!reference.facet_seams.empty() && !reference.internal_stitches.empty(), "fixture must exercise seams and internal T junctions");
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, unlimited, streamed, report) == Result::Success,
        "streamed plan");
    check(report.streamed_batches >= 3u && report.peak_batch_bytes <= (256ull << 20) &&
        streamed.memory_usage.total_accounted_bytes < reference.memory_usage.total_accounted_bytes,
        "expanded workspace must scale by batch, not whole model");
    check(report.streamed_snapshot_validation_reused_batches == report.streamed_batches &&
        report.streamed_linear_link_batches == report.streamed_batches,
        "complete facet ranges must reuse canonical structure and resolve exact links linearly");
    check(report.streamed_parallel_width >= 1u && report.streamed_parallel_width <= 4u &&
        report.peak_concurrent_workspace_budget_bytes <= (256ull << 20),
        "parallel proof workspace must be bounded in aggregate");
    if (tbb::this_task_arena::max_concurrency() > 1)
        check(report.streamed_parallel_width > 1u && report.streamed_parallel_batches >= 2u,
            "large fixture did not exercise parallel batches");
    SurfacePaintCompatibilityMaterializationPlan serial;
    check(surface_paint_build_streamed_compatibility_materialization(
        snapshot, canonical, unlimited, serial, report, nullptr, 1u) == Result::Success && serial == streamed &&
        report.streamed_parallel_width == 1u && report.streamed_parallel_batches == 0u,
        "serial and parallel execution changed the plan, hash or accounting");
    check(streamed.nodes.empty() && streamed.leaf_edges.empty() && streamed.leaf_node_indices.empty() &&
        streamed.facet_seams.empty() && streamed.internal_stitches.empty(), "expanded proof arrays retained");
    check(streamed.selector_nibbles == reference.selector_nibbles && streamed.used_state_mask == reference.used_state_mask &&
        streamed.source_hierarchy_hash == reference.source_hierarchy_hash && streamed.source_topology_hash == reference.source_topology_hash,
        "streaming changed exact colors, grammar, hierarchy or topology");
    TriangleSelector::TriangleSplittingData a, b;
    check(surface_paint_materialize_triangle_splitting_data_verified(reference, a, report) == Result::Success &&
        surface_paint_materialize_triangle_splitting_data(snapshot, raw, streamed, b, report) == Result::Success && a == b,
        "full validation/packed payload differs from reference");
    SurfacePaintCompatibilityBarrierRequest request;
    request.volume_id = 7u; request.mesh_revision = request.domain_revision = request.commit_revision = 1u;
    request.store_logical_hash = request.expected_hierarchy_hash = streamed.source_hierarchy_hash;
    request.committed_snapshot_published = true; request.has_pending_work = false;
    SurfacePaintCompatibilityBarrierToken token, rebound;
    check(surface_paint_make_compatibility_barrier_token(request, streamed, token) == Result::Success,
        "streamed barrier");
    request.volume_id = 8u; request.commit_revision = 2u;
    check(surface_paint_rebase_compatibility_barrier_token(request, token, facets, rebound) == Result::Success &&
        rebound.materialization_plan_hash == token.materialization_plan_hash && rebound.selector_bit_count == a.bitstream.size(),
        "saved/history proof must rebind without retaining expanded plan");

    SurfacePaintSparseStructuralSnapshotReceipt receipt;
    auto receipt_input = snapshot;
    check(SurfacePaintSparseStructuralSnapshotReceipt::validate(receipt_input, receipt), "snapshot receipt");
    receipt_input.nodes.clear(); // The producer's later mutation cannot change the receipt.
    SurfacePaintCompatibilityMaterializationPlan receipted;
    check(surface_paint_build_streamed_compatibility_materialization(
        receipt, canonical, unlimited, receipted, report) == Result::Success && receipted == streamed &&
        report.streamed_snapshot_receipt_reused &&
        report.streamed_snapshot_validation_reused_batches == report.streamed_batches &&
        report.streamed_linear_link_batches == report.streamed_batches,
        "receipt changed exact proof, output or accounting");
    // A broken child in a later facet must fail whole-snapshot validation before
    // any complete-facet range can reuse its structural proof.
    auto broken_nodes = nodes;
    const auto late_child = std::find_if(broken_nodes.begin(), broken_nodes.end(), [facets](const auto& node) {
        return node.key.facet_id == facets - 2u && node.key.level == 1u;
    });
    check(late_child != broken_nodes.end(), "late-facet child fixture");
    broken_nodes.erase(late_child);
    SurfacePaintHierarchySnapshot broken;
    broken.nodes.assign(broken_nodes.begin(), broken_nodes.end());
    check(surface_paint_build_streamed_compatibility_materialization(
        broken, canonical, unlimited, receipted, report) == Result::InvalidSnapshot && receipted == streamed &&
        report.streamed_snapshot_validation_reused_batches == 0u,
        "broken later facet bypassed validation or replaced exact output");
    SurfacePaintSparseStructuralSnapshotReceipt invalid_receipt;
    check(surface_paint_build_streamed_compatibility_materialization(
        invalid_receipt, canonical, unlimited, receipted, report) == Result::InvalidSnapshot && receipted == streamed,
        "empty receipt bypassed validation or replaced the published plan");
    const auto saved_hash = streamed.plan_hash;
    auto budget = unlimited;
    budget.max_accounted_bytes = streamed.memory_usage.total_accounted_bytes;
    SurfacePaintCompatibilityMaterializationPlan exact;
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, budget, exact, report) == Result::Success &&
        exact == streamed && report.streamed_parallel_width == 1u &&
        report.peak_concurrent_workspace_budget_bytes == 0u,
        "minimum serial budget must succeed without concurrent proof allocations");
    --budget.max_accounted_bytes;
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, budget, streamed, report) == Result::BudgetExceeded &&
        streamed.plan_hash == saved_hash, "byte rejection must preserve existing output");
    budget = unlimited; budget.max_nodes = snapshot.nodes.size() - 1u;
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, budget, streamed, report) == Result::BudgetExceeded &&
        streamed.plan_hash == saved_hash, "streaming cannot bypass logical node limits");
    budget = unlimited; budget.max_materialized_facets = streamed.facets.size() - 1u;
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, budget, streamed, report) == Result::BudgetExceeded &&
        streamed == serial && report.streamed_batches == 0u &&
        report.required.materialized_facets == streamed.facets.size() &&
        report.required.total_accounted_bytes < budget.max_accounted_bytes,
        "explicit facet count rejection must remain separate from byte admission and preserve output");
    std::atomic<bool> cancelled{true};
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, unlimited, streamed, report, &cancelled) == Result::PendingWork &&
        streamed.plan_hash == saved_hash, "cancelled output mutated");
    auto corrupted = streamed;
    corrupted.streamed_proof_hash ^= 1u;
    corrupted.plan_hash = surface_paint_compatibility_plan_hash(corrupted);
    check(surface_paint_validate_compatibility_materialization(snapshot, canonical, corrupted, report) == Result::PlanMismatch,
        "rehashed false proof accepted");
    canonical.canonical[0].reverse_interval = !canonical.canonical[0].reverse_interval;
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, unlimited, streamed, report) == Result::InvalidTopology &&
        streamed.plan_hash == saved_hash, "nonreciprocal cross-batch edge accepted");
}

void oversized_batch_fallback()
{
    // One complete root fits the original 256 MiB workspace but cannot fit
    // half of it. Parallel speculation must release its peers and retry with
    // the serial allowance; it must neither reject nor change the v5 proof.
    std::vector<SurfacePaintHierarchyNodeSnapshot> nodes;
    add_tree(nodes, surface_paint_root_cell_key(0u), 9u, true);
    nodes.push_back({surface_paint_root_cell_key(1u), SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState::Material2});
    std::sort(nodes.begin(), nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    SurfacePaintHierarchySnapshot snapshot;
    snapshot.nodes.assign(nodes.begin(), nodes.end());
    SurfacePaintCanonicalCompatibilityTopology canonical;
    SurfacePaintCompatibilityBuildReport report;
    check(surface_paint_build_canonical_compatibility_topology(topology(3u, true), canonical, report) == Result::Success,
        "oversized-root topology");
    auto budget = SurfacePaintCompatibilityBudget::unlimited();
    SurfacePaintCompatibilityMaterializationPlan serial, parallel;
    check(surface_paint_build_streamed_compatibility_materialization(
        snapshot, canonical, budget, serial, report, nullptr, 1u) == Result::Success &&
        report.peak_batch_bytes > (128ull << 20) && report.peak_batch_bytes < (256ull << 20),
        "oversized fixture must fit serial but exceed a concurrent slot");
    check(surface_paint_build_streamed_compatibility_materialization(
        snapshot, canonical, budget, parallel, report) == Result::Success && parallel == serial,
        "oversized parallel batch did not fall back to the identical serial proof");
    if (tbb::this_task_arena::max_concurrency() > 1)
        check(report.streamed_serial_retry_batches == 2u && report.streamed_parallel_batches == 2u,
            "oversized root did not exercise joined serial retry");
    check(report.peak_concurrent_workspace_budget_bytes <= (256ull << 20),
        "retry exceeded the aggregate workspace reservation");
    // A non-null zero-retention cache selects v7 with no hot roots. Its
    // directory must be charged per actual root, not per input node.
    SurfacePaintCompatibilityFragmentCache zero_cache(0u);
    SurfacePaintCompatibilityMaterializationPlan hybrid_serial, hybrid_parallel;
    check(surface_paint_build_streamed_compatibility_materialization(
        snapshot, canonical, budget, hybrid_serial, report, nullptr, 1u, &zero_cache) == Result::Success &&
        hybrid_serial.plan_version == kSurfacePaintCompatibilityHybridPlanVersion &&
        hybrid_serial.selector_nibbles == serial.selector_nibbles &&
        report.peak_batch_bytes > (128ull << 20) && report.peak_batch_bytes < (256ull << 20),
        "cold hybrid oversized single-root workspace regressed from v5");
    check(surface_paint_build_streamed_compatibility_materialization(
        snapshot, canonical, budget, hybrid_parallel, report, nullptr, 4u, &zero_cache) == Result::Success &&
        hybrid_parallel == hybrid_serial,
        "cold hybrid oversized parallel fallback changed the serial proof");
    if (tbb::this_task_arena::max_concurrency() > 1)
        check(report.streamed_serial_retry_batches == 2u && report.streamed_parallel_batches == 2u,
            "cold hybrid oversized fixture did not exercise joined serial retry");
    check(report.peak_concurrent_workspace_budget_bytes <= (256ull << 20) &&
        surface_paint_validate_compatibility_materialization(snapshot, canonical, hybrid_serial, report) == Result::Success,
        "cold hybrid oversized workspace or independent proof validation");
    budget.max_accounted_bytes = serial.memory_usage.total_accounted_bytes - 1u;
    check(surface_paint_build_streamed_compatibility_materialization(
        snapshot, canonical, budget, parallel, report) == Result::BudgetExceeded && parallel == serial,
        "failed retry overwrote the published output or bypassed its original budget");
}

void small_cases()
{
    SurfacePaintCompatibilityTopology raw;
    raw.facet_count = 3u;
    for (uint32_t facet = 0u; facet < raw.facet_count; ++facet)
        for (uint8_t edge = 0u; edge < 3u; ++edge) {
            SurfacePaintCompatibilityFacetAdjacency adjacency;
            adjacency.facet_id = facet; adjacency.source_edge = edge;
            raw.facet_edges.push_back(adjacency);
        }
    SurfacePaintCanonicalCompatibilityTopology canonical;
    SurfacePaintCompatibilityBuildReport report;
    check(surface_paint_build_canonical_compatibility_topology(raw, canonical, report) == Result::Success,
        "small topology");
    SurfacePaintHierarchySnapshot snapshot;
    SurfacePaintCompatibilityMaterializationPlan compact, full;
    const auto unlimited = SurfacePaintCompatibilityBudget::unlimited();
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, unlimited, compact, report) == Result::Success &&
        report.streamed_batches == 0u && compact.selector_nibbles.empty(), "empty unpainted snapshot");

    std::vector<SurfacePaintHierarchyNodeSnapshot> nodes;
    add_tree(nodes, surface_paint_root_cell_key(0u), kSurfacePaintMaxLevel);
    nodes.push_back({surface_paint_root_cell_key(2u), SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState::Material2});
    std::sort(nodes.begin(), nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    snapshot.nodes.assign(nodes.begin(), nodes.end());
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, unlimited, compact, report) == Result::Success &&
        surface_paint_build_compatibility_materialization(snapshot, canonical, unlimited, full, report) == Result::Success &&
        compact.selector_nibbles == full.selector_nibbles, "maximum depth, implicit and uniform roots");

    SurfacePaintHierarchySnapshot fragmented;
    for (const auto& node : nodes) {
        SurfacePaintHierarchyNodes one;
        one.push_back(node);
        fragmented.nodes.insert(fragmented.nodes.end(), one.begin(), one.end());
    }
    SurfacePaintCompatibilityMaterializationPlan alternate;
    check(surface_paint_build_streamed_compatibility_materialization(fragmented, canonical, unlimited, alternate, report) == Result::Success &&
        alternate == compact, "physical block fragmentation changed logical proof/accounting");
    const auto hash = compact.plan_hash;
    snapshot.default_state = SurfacePaintState::Material2;
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, unlimited, compact, report) == Result::InvalidInput &&
        compact.plan_hash == hash, "non-default background must use the existing producer");
    snapshot.default_state = SurfacePaintState::Unpainted;
    nodes.erase(nodes.begin() + 1); // Keep canonical ordering but remove a required child.
    snapshot.nodes.assign(nodes.begin(), nodes.end());
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, unlimited, compact, report) == Result::InvalidSnapshot &&
        compact.plan_hash == hash, "incomplete tree published");
}
void folded_root_gpu_admission()
{
    TriangleSelector::TriangleSplittingData wire;
    wire.triangles_to_split.emplace_back(0, 0);
    for (uint8_t nibble : {3, 4, 4, 4, 4})
        for (uint8_t bit = 0; bit < 4; ++bit) wire.bitstream.push_back((nibble >> bit) & 1);
    SurfacePaintStore store;
    PaintDomainPreflightReport report;
    SurfacePaintLegacyVolumeInput input{1, 1, SurfacePaintState::Unpainted, &wire};
    PaintDomainBudget budget;
    budget.max_gpu_bytes = 48;
    check(surface_paint_preflight_legacy_volume({}, budget, input, store, report) ==
        PaintDomainPreflightResult::ShadowStoreAccepted && report.gpu_bytes == 48 &&
        report.source_node_count == 5 && report.normalized_node_count == 1,
        "48-byte GPU quota rejected a single folded material root");
    const auto previous = store.snapshot();
    check(previous.volumes.size() == 1 && previous.volumes[0].hierarchy.nodes.size() == 1 &&
        previous.volumes[0].hierarchy.nodes.front().state == SurfacePaintState::Material1,
        "redundant wire tree did not fold to Material1");
    budget.max_gpu_bytes = 47;
    check(surface_paint_preflight_legacy_volume({}, budget, input, store, report) ==
        PaintDomainPreflightResult::LegacyWholeVolume && report.failure == PaintDomainPreflightFailure::GpuBudgetExceeded &&
        store.snapshot() == previous, "47-byte GPU quota replaced the folded material root");
}

void adaptive_annotation_roundtrip()
{
    TriangleSelector::TriangleSplittingData wire;
    wire.triangles_to_split.emplace_back(0, 0);
    // Rotated bisection with a rotated trisection in selector child 1.
    for (uint8_t nibble : {5, 10, 0, 4, 8, 4})
        for (uint8_t bit = 0; bit < 4; ++bit)
            wire.bitstream.push_back((nibble >> bit) & 1);
    SurfacePaintStore store;
    PaintDomainPreflightReport report;
    SurfacePaintLegacyVolumeInput input{1, 1, SurfacePaintState::Unpainted, &wire};
    PaintDomainBudget budget;
    budget.max_nodes = 6;
    budget.max_normalization_expansion = 0;
    check(surface_paint_preflight_legacy_volume({}, budget, input, store, report) ==
        PaintDomainPreflightResult::ShadowStoreAccepted, "native preflight rejected oblique selector subdivision");
    const auto snapshot = store.snapshot();
    const auto& nodes = snapshot.volumes.at(0).hierarchy.nodes;
    check(nodes.size() == 6 && nodes[0].subdivision == SurfacePaintSubdivision::Bisect1 &&
        nodes[2].subdivision == SurfacePaintSubdivision::Trisect2 && report.normalization_expansion_nodes == 0,
        "native preflight expanded or rotated nested selector subdivision");
    const auto& tree = snapshot.volumes.front().hierarchy;
    const auto unlimited = SurfacePaintCompatibilityBudget::unlimited();
    SurfacePaintCompatibilityBuildReport build;
    SurfacePaintCanonicalCompatibilityTopology mesh;
    check(surface_paint_build_canonical_compatibility_topology(topology(3, true), mesh, build) == Result::Success,
        "adaptive seam mesh");
    SurfacePaintCompatibilityMaterializationPlan strict, streamed;
    check(surface_paint_build_compatibility_materialization(tree, mesh, unlimited, strict, build) == Result::Success &&
        surface_paint_build_streamed_compatibility_materialization(tree, mesh, unlimited, streamed, build) == Result::Success,
        "adaptive materialization rejected exact edges");
    const std::vector<uint8_t> expected{5, 10, 0, 4, 8, 4};
    check(strict.selector_nibbles == expected && streamed.selector_nibbles == expected, "adaptive wire order changed");
    bool oblique = false, inherited = false;
    for (const auto& edge : strict.leaf_edges) {
        const auto dx = int(edge.second[0]) - int(edge.first[0]);
        const auto dy = int(edge.second[1]) - int(edge.first[1]);
        oblique |= dx && dy && dx + dy;
        inherited |= edge.source_edge != kSurfacePaintCompatibilityInvalidEdge &&
            std::max(std::abs(dx), std::abs(dy)) > 1;
    }
    check(oblique && inherited && strict.internal_stitches.size() >= 2 && !strict.facet_seams.empty(), "adaptive proof lost the oblique line or inherited interval");
    std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot> encoded;
    SurfacePaintHierarchySnapshot decoded;
    check(surface_paint_encode_compatibility_root(tree, 1, 0, unlimited, encoded, build) == Result::Success &&
        surface_paint_decode_compatibility_encoded_root(*encoded, decoded, build) == Result::Success &&
        decoded == tree, "adaptive encoded roundtrip changed the tree");
    SurfacePaintSparseStructuralIdentityBuilder builder;
    SurfacePaintSparseStructuralIdentity actual, reference;
    check(surface_paint_sparse_structural_identity(tree, reference) && builder.begin(tree.default_state, tree.nodes.size()) &&
        surface_paint_append_compatibility_encoded_root_identity(*encoded, builder, build) == Result::Success &&
        builder.finish(actual) && actual == reference, "adaptive fragment identity differs from canonical tree");
    wire.bitstream.pop_back();
    check(surface_paint_preflight_legacy_volume({}, budget, input, store, report) ==
        PaintDomainPreflightResult::LegacyWholeVolume && store.snapshot() == snapshot, "malformed import replaced prior store");
}
#include "test_incremental_root_fragments.ipp"
}
int main() try
{
    folded_root_gpu_admission();
    adaptive_annotation_roundtrip();
    small_cases();
    incremental_root_fragments();
    incremental_root_fragment_selection();
    incremental_root_fragment_process_budget();
    sparse_hybrid_root_fragments();
    value_ranked_root_fragments();
    audited_root_fragments();
    audited_fragment_leases();
    audited_shape_admission();
    oversized_batch_fallback();
    run(false); run(true);
    std::cout << "PASS streamed compatibility: exact payload, cross-batch topology, bounded memory, cancellation and receipts\n";
} catch (const std::exception& error) {
    std::cerr << "FAIL: " << error.what() << '\n'; return 1;
}
