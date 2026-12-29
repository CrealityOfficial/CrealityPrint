#include "libslic3r/SurfacePaint/SurfacePaintCompatibilityMaterialization.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintBackgroundWork.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintSparseStructuralStore.hpp"
#include <algorithm>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <type_traits>

using namespace Slic3r;
namespace {
using Result = SurfacePaintCompatibilityResult;
void check(bool condition, const char* message) { if (!condition) throw std::runtime_error(message); }
// Independent little-endian oracle for the public legacy token grammar and
// the existing v8 output domain. Keep this separate from the producer helper.
uint64_t reference_data_hash(const TriangleSelector::TriangleSplittingData& data, uint32_t domain)
{
    uint64_t hash = 14695981039346656037ULL;
    const auto put = [&](auto input) {
        using Unsigned = typename std::make_unsigned<decltype(input)>::type;
        Unsigned value = static_cast<Unsigned>(input);
        for (size_t byte = 0u; byte < sizeof(value); ++byte) {
            hash = (hash ^ uint8_t(value & 255u)) * 1099511628211ULL;
            value >>= 8u;
        }
    };
    put(domain); put(uint64_t(data.triangles_to_split.size()));
    for (const auto& entry : data.triangles_to_split) {
        put(uint32_t(entry.triangle_idx)); put(uint32_t(entry.bitstream_start_idx));
    }
    put(uint64_t(data.bitstream.size()));
    for (const bool bit : data.bitstream) put(uint8_t(bit));
    put(uint64_t(data.used_states.size()));
    for (const bool bit : data.used_states) put(uint8_t(bit));
    return hash;
}
void check_output_tokens(const SurfacePaintCompatibilityEncodedReceipt& receipt)
{
    static_assert(kSurfacePaintCompatibilityAnnotationTokenVersion == 1u, "legacy annotation token domain changed");
    check(receipt.valid() && receipt.annotation_token() != 0u &&
        receipt.annotation_token() == reference_data_hash(receipt.data(), 1u), "sealed legacy annotation token differs");
    check(receipt.output_hash() == reference_data_hash(receipt.data(), 8u), "existing output hash domain changed");
}
void tree(std::vector<SurfacePaintHierarchyNodeSnapshot>& nodes, SurfacePaintCellKey key, unsigned depth, unsigned& extra)
{
    if (!depth && !extra) {
        const unsigned child = unsigned((key.child_path >> (2u * (key.level - 1u))) & 3u);
        const SurfacePaintState states[]{SurfacePaintState::Unpainted, SurfacePaintState::Material2,
            SurfacePaintState::Material3, static_cast<SurfacePaintState>(64u)};
        nodes.push_back({key, SurfacePaintHierarchyNodeKind::Uniform, states[child]}); return;
    }
    const bool extend = depth == 0u;
    if (extend) --extra;
    nodes.push_back({key, SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid});
    for (unsigned child = 0u; child < 4u; ++child) {
        SurfacePaintCellKey next;
        check(surface_paint_child_cell_key(key, static_cast<SurfacePaintChild>(child), next), "child key");
        if (extend) {
            unsigned none = 0u; tree(nodes, next, 0u, none);
        } else tree(nodes, next, depth - 1u, extra);
    }
}
SurfacePaintHierarchySnapshot fixture(uint32_t facet, unsigned depth, unsigned extra = 0u)
{
    std::vector<SurfacePaintHierarchyNodeSnapshot> nodes;
    tree(nodes, surface_paint_root_cell_key(facet), depth, extra);
    std::sort(nodes.begin(), nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    SurfacePaintHierarchySnapshot snapshot; snapshot.nodes.assign(nodes.begin(), nodes.end());
    check(surface_paint_hierarchy_snapshot_is_valid(snapshot), "fixture canonical"); return snapshot;
}
void equivalent(unsigned depth, unsigned extra)
{
    constexpr uint32_t facets = 4u, hot = 2u;
    const auto budget = SurfacePaintCompatibilityBudget::unlimited();
    auto root = fixture(hot, depth, extra);
    SurfacePaintCompatibilityBuildReport report;
    std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot> encoded;
    {
        SurfacePaintHostMemoryScope scope(24ull << 20);
        check(surface_paint_encode_compatibility_root(root, facets, hot, budget, encoded, report) == Result::Success, "encode root");
        check(scope.valid && scope.used_bytes == 0u && scope.peak_bytes <= 24ull << 20, "persistent charge polluted root scratch scope");
    }
    check(encoded->source_node_count() == root.nodes.size() && encoded->packed_bytes().size() == (encoded->selector_nibble_count() + 1u) / 2u,
        "packed capacity or input count");
    SurfacePaintHierarchySnapshot decoded;
    check(surface_paint_decode_compatibility_encoded_root(*encoded, decoded, report) == Result::Success && decoded == root, "decode exact canonical input");
    std::unique_ptr<SurfacePaintCompatibilityEncodedAssembler> assembler;
    check(SurfacePaintCompatibilityEncodedAssembler::begin(facets, root.default_state, budget, 128ull << 20, assembler, report) == Result::Success, "begin");
    check(assembler->append_uniform(0u, SurfacePaintState::Material2, report) == Result::Success &&
        assembler->append_uniform(1u, SurfacePaintState::Unpainted, report) == Result::Success &&
        assembler->append_encoded(*encoded, report) == Result::Success &&
        assembler->append_uniform(3u, static_cast<SurfacePaintState>(63u), report) == Result::Success, "append ordered roots");
    std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> receipt;
    check(assembler->finish(receipt, report) == Result::Success && receipt->valid(), "finish receipt");
    check_output_tokens(*receipt);
    std::vector<SurfacePaintHierarchyNodeSnapshot> nodes(root.nodes.begin(), root.nodes.end());
    nodes.push_back({surface_paint_root_cell_key(0u), SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState::Material2});
    nodes.push_back({surface_paint_root_cell_key(3u), SurfacePaintHierarchyNodeKind::Uniform, static_cast<SurfacePaintState>(63u)});
    std::sort(nodes.begin(), nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    SurfacePaintHierarchySnapshot full; full.nodes.assign(nodes.begin(), nodes.end());
    check(surface_paint_validate_compatibility_encoded_receipt(full, *receipt, report) == Result::Success, "independent reference differs");
    SurfacePaintCompatibilityTopology topology; topology.facet_count = facets;
    for (uint32_t facet = 0u; facet < facets; ++facet) for (uint8_t edge = 0u; edge < 3u; ++edge) {
        SurfacePaintCompatibilityFacetAdjacency entry; entry.facet_id = facet; entry.source_edge = edge; topology.facet_edges.push_back(entry);
    }
    auto& first = topology.facet_edges[0u]; auto& last = topology.facet_edges[hot * 3u + 1u];
    first.neighbor_facet_id = hot; first.neighbor_source_edge = 1u; first.reverse_interval = true;
    last.neighbor_facet_id = 0u; last.neighbor_source_edge = 0u; last.reverse_interval = true;
    SurfacePaintCanonicalCompatibilityTopology canonical;
    check(surface_paint_build_canonical_compatibility_topology(topology, canonical, report) == Result::Success, "topology proof");
    SurfacePaintCompatibilityMaterializationPlan plan;
    check(surface_paint_build_streamed_compatibility_materialization(full, canonical, budget, plan, report) == Result::Success, "v5 oracle");
    TriangleSelector::TriangleSplittingData old;
    check(surface_paint_materialize_triangle_splitting_data_verified(plan, old, report) == Result::Success && old == receipt->data(), "legacy bitstream/seam oracle differs");
    SurfacePaintCompatibilityBarrierRequest request;
    request.volume_id = 1u; request.mesh_revision = request.domain_revision = request.commit_revision = 1u;
    request.store_logical_hash = request.expected_hierarchy_hash = surface_paint_hierarchy_snapshot_logical_hash(full);
    request.has_pending_work = false; request.committed_snapshot_published = true;
    SurfacePaintCompatibilityBarrierToken token;
    check(surface_paint_make_encoded_compatibility_barrier_token(request, *receipt, canonical.hash, token) == Result::Success &&
        token.selector_bit_count == old.bitstream.size(), "typed barrier");
    const auto first_token = token;
    check(surface_paint_make_encoded_compatibility_barrier_token(request, *receipt, canonical.hash ^ 1u, token) == Result::Success &&
        token.materialization_plan_hash != first_token.materialization_plan_hash && token.input_hash != first_token.input_hash,
        "topology not bound in output proof");
    check(surface_paint_make_encoded_compatibility_barrier_token(request, *receipt, 0u, token) == Result::InvalidInput, "zero topology accepted");
    auto lease = receipt->allocation_lease(); const uint64_t bytes = lease->bytes();
    TriangleSelector::TriangleSplittingData moved;
    receipt->take_data(moved);
    check(!receipt->valid() && moved == old && lease->bytes() == bytes &&
        surface_paint_make_encoded_compatibility_barrier_token(request, *receipt, canonical.hash, token) == Result::InvalidInput, "move-out proof invalidation/charge");
    receipt.reset(); check(lease->bytes() == bytes, "last-owner output lease released early");
    std::cout << "equivalence nodes=" << root.nodes.size() << " packed=" << encoded->packed_bytes().size()
        << " source=" << root.nodes.size() * sizeof(SurfacePaintHierarchyNodeSnapshot) << " final_capacity=" << bytes << '\n';
}
SurfacePaintHierarchySnapshot asymmetric_identity_fixture(uint32_t facet)
{
    std::vector<SurfacePaintHierarchyNodeSnapshot> nodes;
    const unsigned states[]{3u, 4u, 17u, 18u, 63u, 64u};
    const auto chain = [&](const auto& self, SurfacePaintCellKey key) -> void {
        nodes.push_back({key, SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid});
        for (unsigned child = 0u; child < 4u; ++child) {
            SurfacePaintCellKey next;
            check(surface_paint_child_cell_key(key, static_cast<SurfacePaintChild>(child), next), "identity deep child");
            if (key.level + 1u < kSurfacePaintMaxLevel && child == unsigned(key.level % 4u)) self(self, next);
            else nodes.push_back({next, SurfacePaintHierarchyNodeKind::Uniform,
                static_cast<SurfacePaintState>(states[(child + key.level) % 6u])});
        }
    };
    chain(chain, surface_paint_root_cell_key(facet));
    std::sort(nodes.begin(), nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    SurfacePaintHierarchySnapshot root; root.nodes.assign(nodes.begin(), nodes.end());
    check(surface_paint_hierarchy_snapshot_is_valid(root), "asymmetric level16 canonical"); return root;
}
void append_old_identity(const SurfacePaintHierarchySnapshot& snapshot, SurfacePaintSparseStructuralIdentityBuilder& builder)
{ for (const auto& node : snapshot.nodes) check(builder.append(node), "old canonical identity append"); }
void identity_paths_and_failures()
{
    const auto budget = SurfacePaintCompatibilityBudget::unlimited();
    SurfacePaintCompatibilityBuildReport report;
    const auto deep = asymmetric_identity_fixture(4u);
    auto broad = fixture(2u, 3u, 7u);
    std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot> a, b;
    check(surface_paint_encode_compatibility_root(broad, 6u, 2u, budget, a, report) == Result::Success &&
        surface_paint_encode_compatibility_root(deep, 6u, 4u, budget, b, report) == Result::Success, "identity roots encode");
    SurfacePaintHierarchySnapshot full;
    full.nodes.push_back({surface_paint_root_cell_key(0u), SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState::Material2});
    full.nodes.insert(full.nodes.end(), broad.nodes.begin(), broad.nodes.end());
    full.nodes.insert(full.nodes.end(), deep.nodes.begin(), deep.nodes.end());
    full.nodes.push_back({surface_paint_root_cell_key(5u), SurfacePaintHierarchyNodeKind::Uniform, static_cast<SurfacePaintState>(64u)});
    SurfacePaintSparseStructuralIdentity expected, actual;
    check(surface_paint_sparse_structural_identity(full, expected), "identity independent full snapshot");
    SurfacePaintSparseStructuralIdentityBuilder builder;
    check(builder.begin(full.default_state, full.nodes.size()) && builder.append(full.nodes.front()), "identity begin with preceding facet");
    uint64_t peak = 0u;
    {
        SurfacePaintHostMemoryScope scope(24ull << 20u);
        check(surface_paint_append_compatibility_encoded_root_identity(*a, builder, report) == Result::Success &&
            report.source_node_count == broad.nodes.size(), "identity broad sparse canonical order");
        check(scope.used_bytes == 0u && scope.valid, "identity compact scratch lifetime");
        check(surface_paint_append_compatibility_encoded_root_identity(*b, builder, report) == Result::Success &&
            report.source_node_count == deep.nodes.size(), "identity level16 path/state mapping");
        check(scope.used_bytes == 0u && scope.valid && scope.peak_bytes <= 12u * broad.nodes.size() + 96u,
            "identity compact scratch bound");
        peak = scope.peak_bytes;
    }
    check(builder.append(full.nodes.back()) && builder.finish(actual) && actual == expected, "identity exact legacy visible/structure mismatch");
    // A cancelled/corrupted root must not poison the caller's already-hashed prefix.
    SurfacePaintSparseStructuralIdentityBuilder prefix;
    check(prefix.begin(full.default_state, broad.nodes.size() + 1u) && prefix.append(full.nodes.front()), "identity prefix begin");
    auto& bytes = const_cast<std::vector<uint8_t>&>(a->packed_bytes());
    bytes[0] ^= 1u;
    check(surface_paint_append_compatibility_encoded_root_identity(*a, prefix, report) == Result::PlanMismatch,
        "identity corrupt seal accepted"); bytes[0] ^= 1u;
    std::atomic<bool> cancel{false}; SurfacePaintBackgroundWorkControl work; work.pause_for_ms(30000u);
    Result result = Result::Success;
    std::thread worker([&] { SurfacePaintCompatibilityBuildReport local;
        result = surface_paint_append_compatibility_encoded_root_identity(*a, prefix, local, &cancel, &work); });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const auto cancelled_at = std::chrono::steady_clock::now(); cancel.store(true); worker.join();
    check(result == Result::PendingWork && std::chrono::steady_clock::now() - cancelled_at < std::chrono::seconds(2),
        "identity paused cancellation not bounded");
    {
        SurfacePaintHostMemoryScope tight(1u);
        check(surface_paint_append_compatibility_encoded_root_identity(*a, prefix, report) == Result::BudgetExceeded &&
            tight.valid && tight.rejected_bytes > 0u && tight.used_bytes == 0u, "identity tight scratch admission");
    }
    check(surface_paint_append_compatibility_encoded_root_identity(*a, prefix, report) == Result::Success && prefix.finish(actual),
        "identity failure mutated prefix builder");
    SurfacePaintHierarchySnapshot expected_prefix; expected_prefix.nodes.push_back(full.nodes.front());
    expected_prefix.nodes.insert(expected_prefix.nodes.end(), broad.nodes.begin(), broad.nodes.end());
    check(surface_paint_sparse_structural_identity(expected_prefix, expected) && expected == actual, "identity failure atomic prefix differs");
    // The caller may not append an earlier facet. Its builder still accepts a
    // later valid root after that failure, with no hidden partial append.
    SurfacePaintHierarchyNodeSnapshot preceding{surface_paint_root_cell_key(3u), SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState::Material2};
    check(builder.begin(full.default_state, deep.nodes.size() + 1u) && builder.append(preceding), "identity ordered mismatch begin");
    check(surface_paint_append_compatibility_encoded_root_identity(*a, builder, report) == Result::InvalidSnapshot,
        "identity unordered facet accepted");
    check(surface_paint_append_compatibility_encoded_root_identity(*b, builder, report) == Result::Success && builder.finish(actual),
        "identity unordered failure poisoned builder");
    SurfacePaintHierarchySnapshot ordered; ordered.nodes.push_back(preceding); ordered.nodes.insert(ordered.nodes.end(), deep.nodes.begin(), deep.nodes.end());
    check(surface_paint_sparse_structural_identity(ordered, expected) && expected == actual, "identity ordered recovery differs");
    for (const auto state : {SurfacePaintState::Unpainted, SurfacePaintState::Material2, static_cast<SurfacePaintState>(64u)}) {
        SurfacePaintHierarchySnapshot empty; empty.default_state = state;
        check(surface_paint_encode_compatibility_root(empty, 1u, 0u, budget, a, report) == Result::Success &&
            builder.begin(state, 0u) && surface_paint_append_compatibility_encoded_root_identity(*a, builder, report) == Result::Success &&
            report.source_node_count == 0u && builder.finish(actual) &&
            surface_paint_sparse_structural_identity(empty, expected) && actual == expected, "identity implicit painted default not omitted");
        if (state != SurfacePaintState::Unpainted) {
            SurfacePaintHierarchySnapshot uniform; uniform.nodes.push_back({surface_paint_root_cell_key(0u), SurfacePaintHierarchyNodeKind::Uniform, state});
            check(surface_paint_encode_compatibility_root(uniform, 1u, 0u, budget, a, report) == Result::Success &&
                builder.begin(uniform.default_state, 1u) && surface_paint_append_compatibility_encoded_root_identity(*a, builder, report) == Result::Success &&
                builder.finish(actual) && surface_paint_sparse_structural_identity(uniform, expected) && actual == expected,
                "identity explicit uniform state extension");
        }
    }
    std::cout << "PASS packed identity canonical/failureatomic/default level16=1 scratch_peak=" << peak << '\n';
}

std::vector<SurfacePaintCompatibilityRootNode> projected_nodes(const SurfacePaintHierarchySnapshot& snapshot)
{
    std::vector<SurfacePaintCompatibilityRootNode> result;
    for (const auto& node : snapshot.nodes) result.push_back({node.key.level, node.key.child_path,
        node.kind == SurfacePaintHierarchyNodeKind::Mixed ? 3u : 1u, uint32_t(node.state)});
    return result;
}
void projected_root_view_regression()
{
    static_assert(std::is_same<decltype(SurfacePaintCompatibilityRootNode::level), uint16_t>::value &&
        std::is_same<decltype(SurfacePaintCompatibilityRootNode::level), decltype(SurfacePaintCellKey::level)>::value &&
        std::is_same<decltype(SurfacePaintCompatibilityRootNode::state), uint32_t>::value,
        "root view must retain the original projection lanes without implicit level narrowing");
    const auto budget = SurfacePaintCompatibilityBudget::unlimited();
    SurfacePaintCompatibilityBuildReport report;
    auto shallow = fixture(1u, 1u);
    auto broad = fixture(1u, 5u, 17u);
    auto deep = asymmetric_identity_fixture(1u);
    for (const auto* snapshot : {&shallow, &broad, &deep}) {
        auto nodes = projected_nodes(*snapshot);
        const SurfacePaintCompatibilityRootNodeView view{nodes.data(), nodes.size(), snapshot->default_state};
        std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot> encoded, old;
        SurfacePaintSparseStructuralIdentityBuilder builder;
        check(builder.begin(snapshot->default_state, snapshot->nodes.size()), "view identity begin");
        {
            SurfacePaintHostMemoryScope scratch(4u * nodes.size() + 32u);
            check(surface_paint_encode_compatibility_root(view, 3u, 1u, budget, encoded, report, &builder) == Result::Success &&
                scratch.valid && scratch.used_bytes == 0u && scratch.peak_bytes <= 4u * nodes.size() + 32u,
                "view must not allocate a converted Snapshot");
        }
        SurfacePaintSparseStructuralIdentity actual, expected;
        check(builder.finish(actual) && surface_paint_sparse_structural_identity(*snapshot, expected) && actual == expected,
            "fused view identity changed legacy canonical order");
        check(surface_paint_encode_compatibility_root(*snapshot, 3u, 1u, budget, old, report) == Result::Success &&
            old->packed_bytes() == encoded->packed_bytes() && old->proof_hash() == encoded->proof_hash() &&
            encoded->source_hierarchy_hash() == surface_paint_hierarchy_snapshot_logical_hash(*snapshot),
            "view changed legacy packed bits/source hash/seal");
        if (snapshot == &shallow) {
            // Independent v1 selector grammar: Mixed, then source children
            // 3,2,1,0. Color64 emits C,F,F,F,F,1; Color3 emits C,0.
            const std::vector<uint8_t> golden{0xc3u, 0xffu, 0xffu, 0xc1u, 0x80u, 0x00u};
            check(encoded->selector_nibble_count() == 11u && encoded->packed_bytes() == golden,
                "view selector golden bytes changed");
        }
        std::unique_ptr<SurfacePaintCompatibilityEncodedAssembler> assembler;
        check(SurfacePaintCompatibilityEncodedAssembler::begin(3u, snapshot->default_state, budget,
            8ull << 20u, assembler, report) == Result::Success &&
            assembler->append_uniform(0u, SurfacePaintState::Material2, report) == Result::Success &&
            assembler->append_encoded(*encoded, report) == Result::Success &&
            assembler->append_uniform(2u, static_cast<SurfacePaintState>(64u), report) == Result::Success,
            "view output unaligned packed append");
        std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> receipt;
        check(assembler->finish(receipt, report) == Result::Success, "view final output seal");
        SurfacePaintHierarchySnapshot full; full.default_state = snapshot->default_state;
        full.nodes.push_back({surface_paint_root_cell_key(0u), SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState::Material2});
        full.nodes.insert(full.nodes.end(), snapshot->nodes.begin(), snapshot->nodes.end());
        full.nodes.push_back({surface_paint_root_cell_key(2u), SurfacePaintHierarchyNodeKind::Uniform, static_cast<SurfacePaintState>(64u)});
        check(surface_paint_validate_compatibility_encoded_receipt(full, *receipt, report) == Result::Success,
            "view/batched assembler differs from independent reference grammar");
        check_output_tokens(*receipt);
    }
    // A begun predecessor prefix survives every late grammar, budget and
    // cancellation failure. The public output retains its previous owner.
    const auto nodes = projected_nodes(broad);
    const SurfacePaintCompatibilityRootNodeView valid{nodes.data(), nodes.size(), broad.default_state};
    const SurfacePaintHierarchyNodeSnapshot first{surface_paint_root_cell_key(0u), SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState::Material2};
    SurfacePaintHierarchySnapshot expected_full; expected_full.default_state = broad.default_state;
    expected_full.nodes.push_back(first);
    expected_full.nodes.insert(expected_full.nodes.end(), broad.nodes.begin(), broad.nodes.end());
    SurfacePaintSparseStructuralIdentity expected;
    check(surface_paint_sparse_structural_identity(expected_full, expected), "view prefix oracle");
    SurfacePaintSparseStructuralIdentityBuilder prefix;
    check(prefix.begin(broad.default_state, broad.nodes.size() + 1u) && prefix.append(first), "view failure prefix begin");
    std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot> encoded;
    check(surface_paint_encode_compatibility_root(broad, 3u, 1u, budget, encoded, report) == Result::Success, "view failure prior output");
    const auto previous = encoded;
    const auto prefix_intact = [&] {
        auto recovered = prefix;
        auto output = previous;
        SurfacePaintSparseStructuralIdentity identity;
        check(surface_paint_encode_compatibility_root(valid, 3u, 1u, budget, output, report, &recovered) == Result::Success &&
            recovered.finish(identity) && identity == expected, "view failure poisoned canonical prefix");
    };
    const auto reject = [&](SurfacePaintCompatibilityRootNodeView broken, Result result) {
        check(surface_paint_encode_compatibility_root(broken, 3u, 1u, budget, encoded, report, &prefix) == result &&
            encoded == previous, "view invalid input replaced output");
        prefix_intact();
    };
    for (unsigned fault = 0u; fault < 10u; ++fault) {
        auto broken = nodes;
        if (fault == 0u) broken.back().kind = 5u;
        if (fault == 1u) broken.back().state = 0x100u;
        if (fault == 2u) broken.back().state = 0x1ffu;
        if (fault == 3u) broken.pop_back();
        if (fault == 4u) std::swap(broken[1u], broken[2u]);
        if (fault == 5u) broken.back().level = uint16_t(kSurfacePaintMaxLevel + 1u);
        if (fault == 6u) broken.back().child_path |= uint64_t(1u) << 63u;
        if (fault == 7u) broken.back().level = UINT16_MAX;
        if (fault == 8u) broken.back().state = uint32_t(SurfacePaintState::Invalid);
        if (fault == 9u) broken.front().state = 0u;
        reject({broken.data(), broken.size(), broad.default_state}, Result::InvalidSnapshot);
    }
    auto collapsed = projected_nodes(shallow);
    for (size_t i = 1u; i < collapsed.size(); ++i) collapsed[i].state = 2u;
    reject({collapsed.data(), collapsed.size(), broad.default_state}, Result::InvalidSnapshot);
    reject({nullptr, nodes.size(), broad.default_state}, Result::InvalidInput);
    auto wrong_version = valid; ++wrong_version.snapshot_version;
    reject(wrong_version, Result::InvalidInput);
    for (const auto state : {SurfacePaintState::Invalid, SurfacePaintState::Inherited}) {
        auto wrong_default = valid; wrong_default.default_state = state;
        reject(wrong_default, Result::InvalidInput);
    }
    if (sizeof(size_t) > 4u) {
        auto too_many = valid; too_many.count = static_cast<size_t>(uint64_t(UINT32_MAX) + 1u);
        reject(too_many, Result::LegacyIndexOverflow);
    }
    auto tight = budget; tight.max_nodes = nodes.size() - 1u;
    check(surface_paint_encode_compatibility_root(valid, 3u, 1u, tight, encoded, report, &prefix) == Result::BudgetExceeded &&
        encoded == previous, "view node budget bypassed"); prefix_intact();
    tight = budget; tight.max_accounted_bytes = 1u;
    check(surface_paint_encode_compatibility_root(valid, 3u, 1u, tight, encoded, report, &prefix) == Result::BudgetExceeded &&
        encoded == previous, "view private byte budget bypassed"); prefix_intact();
    {
        SurfacePaintHostMemoryScope tight_scratch(1u);
        check(surface_paint_encode_compatibility_root(valid, 3u, 1u, budget, encoded, report, &prefix) == Result::BudgetExceeded &&
            encoded == previous && tight_scratch.rejected_bytes > 0u && tight_scratch.used_bytes == 0u,
            "view scratch quota bypassed");
    }
    prefix_intact();
    {
        const auto charged = SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes();
        auto hold = SurfacePaintCompatibilityEncodedMemoryLease::try_acquire(
            SurfacePaintCompatibilityEncodedMemoryLease::process_limit_bytes() - charged);
        check(bool(hold) && surface_paint_encode_compatibility_root(valid, 3u, 1u, budget, encoded, report, &prefix) == Result::BudgetExceeded &&
            encoded == previous, "view global encoded ceiling bypassed");
    }
    prefix_intact();
    std::atomic<bool> cancel{false}; SurfacePaintBackgroundWorkControl work; work.pause_for_ms(30000u);
    Result stopped = Result::Success;
    std::thread worker([&] { SurfacePaintCompatibilityBuildReport local;
        stopped = surface_paint_encode_compatibility_root(valid, 3u, 1u, budget, encoded, local, &prefix, &cancel, &work); });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const auto start = std::chrono::steady_clock::now(); cancel.store(true); worker.join();
    check(stopped == Result::PendingWork && encoded == previous &&
        std::chrono::steady_clock::now() - start < std::chrono::seconds(2), "view paused cancellation not bounded");
    prefix_intact();
    for (const auto state : {SurfacePaintState::Unpainted, SurfacePaintState::Material2, static_cast<SurfacePaintState>(64u)}) {
        SurfacePaintCompatibilityRootNodeView empty{nullptr, 0u, state};
        SurfacePaintSparseStructuralIdentityBuilder builder;
        SurfacePaintSparseStructuralIdentity actual, default_expected;
        SurfacePaintHierarchySnapshot omitted; omitted.default_state = state;
        check(builder.begin(state, 0u) && surface_paint_encode_compatibility_root(empty, 3u, 1u,
            budget, encoded, report, &builder) == Result::Success && encoded->implicit_default() &&
            builder.finish(actual) && surface_paint_sparse_structural_identity(omitted, default_expected) && actual == default_expected,
            "view implicit colored default changed identity");
    }
    std::cout << "PASS projected_root_view_legacy_bits_hash_identity_failureatomic bounded_snapshot_free=1\n";
}


// Independent serialization oracle: every path always consumes all eight
// bytes, including high zero bytes. Do not reuse any producer hash shortcut.
uint64_t reference_snapshot_lane(const SurfacePaintHierarchySnapshot& snapshot, bool structure)
{
    uint64_t hash = 14695981039346656037ULL;
    const auto put = [&](auto input) {
        using Unsigned = typename std::make_unsigned<decltype(input)>::type;
        Unsigned value = static_cast<Unsigned>(input);
        for (size_t byte = 0u; byte < sizeof(value); ++byte) {
            hash = (hash ^ uint8_t(value & Unsigned(255u))) * 1099511628211ULL;
            value >>= 8u;
        }
    };
    if (structure) put(kSurfacePaintSparseStructuralHashVersion);
    else put(kSurfacePaintHierarchyHashVersion);
    put(snapshot.snapshot_version);
    if (!structure) put(uint8_t(snapshot.default_state));
    put(uint64_t(snapshot.nodes.size()));
    for (const auto& node : snapshot.nodes) {
        put(uint32_t(node.key.facet_id));
        put(uint16_t(node.key.level));
        put(uint64_t(node.key.child_path)); // Fixed full-width byte oracle.
        put(uint8_t(node.kind));
        if (!structure) put(uint8_t(node.state));
        put(uint8_t(node.subdivision));
    }
    return hash;
}
SurfacePaintSparseStructuralIdentity reference_snapshot_identity(const SurfacePaintHierarchySnapshot& snapshot)
{
    SurfacePaintSparseStructuralIdentity result;
    result.visible_hash = reference_snapshot_lane(snapshot, false);
    result.structure_hash = reference_snapshot_lane(snapshot, true);
    result.explicit_node_count = snapshot.nodes.size();
    return result;
}
SurfacePaintHierarchySnapshot path_edge_fixture(uint32_t facet, uint32_t spine)
{
    std::vector<SurfacePaintHierarchyNodeSnapshot> nodes;
    const auto build = [&](const auto& self, SurfacePaintCellKey key) -> void {
        nodes.push_back({key, SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid});
        for (uint32_t child = 0u; child < 4u; ++child) {
            SurfacePaintCellKey next;
            check(surface_paint_child_cell_key(key, static_cast<SurfacePaintChild>(child), next), "path edge child");
            if (next.level < kSurfacePaintMaxLevel && child == spine) self(self, next);
            else {
                const SurfacePaintState states[]{SurfacePaintState::Material2, SurfacePaintState::Material3,
                    static_cast<SurfacePaintState>(64u), SurfacePaintState::Unpainted};
                nodes.push_back({next, SurfacePaintHierarchyNodeKind::Uniform, states[child]});
            }
        }
    };
    build(build, surface_paint_root_cell_key(facet));
    std::sort(nodes.begin(), nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    SurfacePaintHierarchySnapshot result; result.nodes.assign(nodes.begin(), nodes.end());
    check(surface_paint_hierarchy_snapshot_is_valid(result), "path edge complete canonical tree");
    return result;
}
// Keep key-domain, sort order and level widths valid while moving one
// child to another logical parent. The independent snapshot validator and
// both real encoder specializations must reject that late grammar error.
void validated_child_relation_failures()
{
    const auto budget = SurfacePaintCompatibilityBudget::unlimited();
    const auto zero = path_edge_fixture(1u, 0u), high = path_edge_fixture(1u, 3u);
    SurfacePaintCompatibilityBuildReport report;
    std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot> encoded;
    check(surface_paint_encode_compatibility_root(zero, 3u, 1u, budget, encoded, report) == Result::Success,
        "child relation retained root");
    const auto previous = encoded;
    const SurfacePaintHierarchyNodeSnapshot prefix_node{surface_paint_root_cell_key(0u),
        SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState::Material2};
    for (unsigned fault = 0u; fault < 3u; ++fault) {
        const auto& valid = fault == 1u ? high : zero;
        auto broken = valid;
        std::vector<SurfacePaintHierarchyNodeSnapshot> invalid_sequence(valid.nodes.begin(), valid.nodes.end());
        const uint16_t level = fault == 2u ? kSurfacePaintMaxLevel : 2u;
        auto node = std::find_if(invalid_sequence.begin(), invalid_sequence.end(),
            [&](const auto& value) { return value.key.level == level; });
        check(node != invalid_sequence.end(), "child relation fixture level");
        ++node->key.child_path;
        broken.nodes.assign(invalid_sequence.begin(), invalid_sequence.end());
        check(surface_paint_cell_key_is_valid(node->key) &&
            std::is_sorted(broken.nodes.begin(), broken.nodes.end(),
                [](const auto& a, const auto& b) { return a.key < b.key; }) &&
            !surface_paint_hierarchy_snapshot_is_valid(broken),
            "orphan fixture must fail parent relation, not scalar key domain/order");
        check(surface_paint_encode_compatibility_root(broken, 3u, 1u, budget, encoded, report) ==
            Result::InvalidSnapshot && encoded == previous, "snapshot orphan child changed retained output");
        SurfacePaintSparseStructuralIdentityBuilder prefix;
        check(prefix.begin(valid.default_state, valid.nodes.size() + 1u) && prefix.append(prefix_node),
            "child relation private prefix");
        const auto invalid_nodes = projected_nodes(broken);
        const SurfacePaintCompatibilityRootNodeView invalid{invalid_nodes.data(), invalid_nodes.size(), broken.default_state};
        check(surface_paint_encode_compatibility_root(invalid, 3u, 1u, budget, encoded, report, &prefix) ==
            Result::InvalidSnapshot && encoded == previous, "view orphan child changed output or accepted grammar");
        SurfacePaintHierarchySnapshot expected;
        expected.default_state = valid.default_state;
        expected.nodes.push_back(prefix_node);
        expected.nodes.insert(expected.nodes.end(), valid.nodes.begin(), valid.nodes.end());
        SurfacePaintSparseStructuralIdentity independent, actual;
        check(surface_paint_sparse_structural_identity(expected, independent), "child relation prefix reference");
        const auto valid_nodes = projected_nodes(valid);
        const SurfacePaintCompatibilityRootNodeView view{valid_nodes.data(), valid_nodes.size(), valid.default_state};
        auto recovered_output = previous;
        check(surface_paint_encode_compatibility_root(view, 3u, 1u, budget, recovered_output, report, &prefix) ==
            Result::Success && prefix.finish(actual) && actual == independent,
            "orphan rejection advanced the private identity checkpoint");
    }
    std::cout << "PASS validated_child_relation_orphan_grammar late_failure_atomic=1 level16=1\n";
}

void path_hash_byte_oracle_regression()
{
    const auto budget = SurfacePaintCompatibilityBudget::unlimited();
    const auto dense = fixture(1u, 8u); // All 65536 short paths occur in real leaves.
    const auto zero = path_edge_fixture(1u, 0u), high = path_edge_fixture(1u, 3u);
    bool have_ffff = false, have_10000 = false, have_uint32 = false;
    for (const auto* snapshot : {&dense, &zero, &high}) {
        for (const auto& node : snapshot->nodes) {
            have_ffff = have_ffff || node.key.child_path == 65535u;
            have_10000 = have_10000 || node.key.child_path == 65536u;
            have_uint32 = have_uint32 || node.key.child_path == uint64_t(UINT32_MAX);
        }
        const auto expected = reference_snapshot_identity(*snapshot);
        SurfacePaintSparseStructuralIdentityBuilder direct;
        SurfacePaintSparseStructuralIdentity actual;
        check(direct.begin(snapshot->default_state, snapshot->nodes.size()), "byte oracle identity begin");
        for (const auto& node : snapshot->nodes) check(direct.append(node), "byte oracle identity append");
        check(direct.finish(actual) && actual == expected,
            "public IdentityBuilder differs from full-width little-endian byte oracle");
        const auto nodes = projected_nodes(*snapshot);
        const SurfacePaintCompatibilityRootNodeView view{nodes.data(), nodes.size(), snapshot->default_state};
        SurfacePaintSparseStructuralIdentityBuilder fused;
        SurfacePaintCompatibilityBuildReport report;
        std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot> encoded, by_snapshot;
        check(fused.begin(snapshot->default_state, snapshot->nodes.size()) &&
            surface_paint_encode_compatibility_root(view, 3u, 1u, budget, encoded, report, &fused) == Result::Success &&
            fused.finish(actual) && actual == expected &&
            encoded->source_hierarchy_hash() == reference_snapshot_lane(*snapshot, false),
            "actual fused encoder differs from independent eight-byte path oracle");
        check(surface_paint_encode_compatibility_root(*snapshot, 3u, 1u, budget, by_snapshot, report) == Result::Success &&
            by_snapshot->source_hierarchy_hash() == reference_snapshot_lane(*snapshot, false) &&
            encoded->packed_bytes() == by_snapshot->packed_bytes() && encoded->proof_hash() == by_snapshot->proof_hash(),
            "snapshot and projected encoder changed path bytes or packed proof");
        std::unique_ptr<SurfacePaintCompatibilityEncodedAssembler> assembler;
        check(SurfacePaintCompatibilityEncodedAssembler::begin(3u, snapshot->default_state, budget, 8ull << 20u,
            assembler, report) == Result::Success &&
            assembler->append_uniform(0u, snapshot->default_state, report) == Result::Success &&
            assembler->append_encoded(*encoded, report) == Result::Success &&
            assembler->append_uniform(2u, snapshot->default_state, report) == Result::Success,
            "path oracle output assembly");
        std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> receipt;
        check(assembler->finish(receipt, report) == Result::Success &&
            surface_paint_validate_compatibility_encoded_receipt(*snapshot, *receipt, report) == Result::Success,
            "path oracle output differs from independent legacy builder");
        check_output_tokens(*receipt);
    }
    check(have_ffff && have_10000 && have_uint32, "path oracle did not exercise fast/fallback boundaries");
    std::cout << "PASS path_hash_byte_oracle all_uint16_paths=1 level16_fallback=1 full_width_bytes=8\n";
}
void compact_root_view_regression()
{
    const auto budget = SurfacePaintCompatibilityBudget::unlimited();
    SurfacePaintCompatibilityBuildReport report;
    const auto broad = fixture(1u, 5u, 17u);
    const auto deep = asymmetric_identity_fixture(1u);
    for (const auto* snapshot : {&broad, &deep}) {
        std::vector<SurfacePaintCompatibilityCompactRootNode> nodes;
        for (const auto& node : snapshot->nodes) {
            check(node.key.level <= 16u && node.key.child_path <= UINT32_MAX, "compact fixture domain");
            nodes.push_back({uint32_t(node.key.child_path), node.key.level,
                uint8_t(node.kind == SurfacePaintHierarchyNodeKind::Mixed ? 3u : 1u), uint8_t(node.state)});
        }
        const SurfacePaintCompatibilityCompactRootNodeView view{nodes.data(), nodes.size(), snapshot->default_state};
        std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot> encoded, reference;
        SurfacePaintSparseStructuralIdentityBuilder builder;
        check(builder.begin(snapshot->default_state, nodes.size()), "compact identity begin");
        {
            SurfacePaintHostMemoryScope scratch(4u * nodes.size() + 32u);
            check(surface_paint_encode_compatibility_root(view, 3u, 1u, budget, encoded, report, &builder) == Result::Success &&
                scratch.valid && !scratch.used_bytes, "compact adapter allocated a full Snapshot");
        }
        SurfacePaintSparseStructuralIdentity identity, expected;
        check(builder.finish(identity) && surface_paint_sparse_structural_identity(*snapshot, expected) && identity == expected &&
            surface_paint_encode_compatibility_root(*snapshot, 3u, 1u, budget, reference, report) == Result::Success &&
            encoded->packed_bytes() == reference->packed_bytes() && encoded->proof_hash() == reference->proof_hash(),
            "compact projection changed packed bytes, source hash, seal or identity");
        const auto retained = encoded;
        for (unsigned mutation = 0u; mutation < 6u; ++mutation) {
            auto broken = nodes;
            if (mutation == 0u) broken[1].level = 17u;
            if (mutation == 1u) broken[0].kind = 7u;
            if (mutation == 2u) broken.back().state = 128u;
            if (mutation == 3u) broken[1].child_path |= uint32_t(1u) << 31u;
            if (mutation == 4u) std::swap(broken[1], broken[2]);
            if (mutation == 5u) broken.pop_back();
            SurfacePaintSparseStructuralIdentityBuilder unchanged;
            check(unchanged.begin(snapshot->default_state, nodes.size()), "compact invalid begin");
            const SurfacePaintCompatibilityCompactRootNodeView invalid{broken.data(), broken.size(), snapshot->default_state};
            check(surface_paint_encode_compatibility_root(invalid, 3u, 1u, budget, encoded, report, &unchanged) == Result::InvalidSnapshot &&
                encoded == retained, "compact invalid input replaced previous encoded root");
            append_old_identity(*snapshot, unchanged);
            check(unchanged.finish(identity) && identity == expected, "compact rejection advanced caller identity");
        }
        std::atomic<bool> cancel{true};
        check(surface_paint_encode_compatibility_root(view, 3u, 1u, budget, encoded, report, nullptr, &cancel) == Result::PendingWork &&
            encoded == retained, "compact cancellation replaced previous root");
        {
            SurfacePaintHostMemoryScope tiny(1u);
            check(surface_paint_encode_compatibility_root(view, 3u, 1u, budget, encoded, report) == Result::BudgetExceeded &&
                encoded == retained && tiny.rejected_bytes && !tiny.used_bytes, "compact scratch cap bypassed");
        }
    }
    std::cout << "PASS compact root view exact level16/material64 grammar cancellation memory\n";
}

void benchmark_fused_encoder()
{
    const auto snapshot = fixture(1u, 8u, 5606u);
    const auto nodes = projected_nodes(snapshot);
    const SurfacePaintCompatibilityRootNodeView view{nodes.data(), nodes.size(), snapshot.default_state};
    const auto expected = reference_snapshot_identity(snapshot);
    const auto source_hash = reference_snapshot_lane(snapshot, false);
    const auto budget = SurfacePaintCompatibilityBudget::unlimited();
    constexpr size_t samples = 15u, iterations = 16u;
    size_t short_paths = 0u;
    for (const auto& node : snapshot.nodes) if (node.key.child_path <= uint64_t(UINT16_MAX)) ++short_paths;
    SurfacePaintCompatibilityBuildReport report;
    std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot> encoded;
    SurfacePaintSparseStructuralIdentityBuilder warm;
    SurfacePaintSparseStructuralIdentity identity;
    check(warm.begin(snapshot.default_state, snapshot.nodes.size()) &&
        surface_paint_encode_compatibility_root(view, 3u, 1u, budget, encoded, report, &warm) == Result::Success &&
        warm.finish(identity) && identity == expected && encoded->source_hierarchy_hash() == source_hash,
        "fused benchmark untimed warm/reference");
    const auto proof_hash = encoded->proof_hash();
    for (size_t sample = 0u; sample < samples; ++sample) {
        uint64_t encode_us = 0u, identity_us = 0u, scratch_peak = 0u;
        uint64_t fingerprint = 14695981039346656037ULL;
        {
            SurfacePaintHostMemoryScope scope(24ull << 20u);
            const auto start = std::chrono::steady_clock::now();
            for (size_t iteration = 0u; iteration < iterations; ++iteration) {
                SurfacePaintSparseStructuralIdentityBuilder builder;
                check(builder.begin(snapshot.default_state, snapshot.nodes.size()) &&
                    surface_paint_encode_compatibility_root(view, 3u, 1u, budget, encoded, report, &builder) == Result::Success &&
                    builder.finish(identity) && identity == expected &&
                    encoded->source_hierarchy_hash() == source_hash && encoded->proof_hash() == proof_hash,
                    "fused benchmark changed source bytes, proof or legacy identity");
                fingerprint = (fingerprint ^ encoded->source_hierarchy_hash() ^ identity.structure_hash ^ iteration) * 1099511628211ULL;
            }
            encode_us = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - start).count());
            check(scope.valid && scope.used_bytes == 0u, "fused benchmark scratch ownership");
            scratch_peak = scope.peak_bytes;
        }
        {
            SurfacePaintHostMemoryScope scope(24ull << 20u);
            const auto start = std::chrono::steady_clock::now();
            for (size_t iteration = 0u; iteration < iterations; ++iteration) {
                SurfacePaintSparseStructuralIdentityBuilder builder;
                check(builder.begin(snapshot.default_state, snapshot.nodes.size()), "direct benchmark begin");
                for (const auto& node : snapshot.nodes) check(builder.append(node), "direct benchmark append");
                check(builder.finish(identity) && identity == expected, "direct benchmark byte identity changed");
                fingerprint = (fingerprint ^ identity.visible_hash ^ identity.structure_hash ^ iteration) * 1099511628211ULL;
            }
            identity_us = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - start).count());
            check(scope.valid && scope.used_bytes == 0u, "direct benchmark ownership");
        }
        std::cout << "BENCH fused_encoder sample=" << sample << " samples=" << samples
            << " iterations=" << iterations << " nodes_per_root=" << snapshot.nodes.size()
            << " short_path_nodes=" << short_paths << " fallback_path_nodes=" << snapshot.nodes.size() - short_paths
            << " fused_encode_us=" << encode_us << " direct_identity_us=" << identity_us
            << " scratch_peak_bytes=" << scratch_peak << " encoded_capacity_bytes=" << encoded->capacity_bytes()
            << " source_hash=" << source_hash << " proof_hash=" << proof_hash
            << " visible_hash=" << expected.visible_hash << " structure_hash=" << expected.structure_hash
            << " fingerprint=" << fingerprint << " full_width_byte_oracle=1\n";
    }
}

void benchmark_packed_identity()
{
    const auto snapshot = fixture(2u, 8u, 5606u);
    const size_t iterations = size_t((90000000ull + snapshot.nodes.size() - 1u) / snapshot.nodes.size());
    SurfacePaintCompatibilityBuildReport report;
    std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot> root;
    check(surface_paint_encode_compatibility_root(snapshot, 3u, 2u, SurfacePaintCompatibilityBudget::unlimited(), root, report) == Result::Success,
        "identity benchmark encode");
    SurfacePaintSparseStructuralIdentity expected;
    check(surface_paint_sparse_structural_identity(snapshot, expected), "identity benchmark reference");
    const auto run = [&](bool compact, uint64_t& peak) {
        SurfacePaintHostMemoryScope scope(24ull << 20u);
        const auto start = std::chrono::steady_clock::now();
        for (size_t i = 0u; i < iterations; ++i) {
            SurfacePaintSparseStructuralIdentityBuilder builder;
            check(builder.begin(snapshot.default_state, snapshot.nodes.size()), "identity benchmark begin");
            if (compact) check(surface_paint_append_compatibility_encoded_root_identity(*root, builder, report) == Result::Success, "compact identity benchmark");
            else {
                SurfacePaintHierarchySnapshot decoded;
                check(surface_paint_decode_compatibility_encoded_root(*root, decoded, report) == Result::Success, "old identity benchmark decode");
                append_old_identity(decoded, builder);
            }
            SurfacePaintSparseStructuralIdentity actual;
            check(builder.finish(actual) && actual == expected, "identity benchmark changed legacy bits");
        }
        const auto elapsed = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
        check(scope.valid && scope.used_bytes == 0u, "identity benchmark scratch leak"); peak = scope.peak_bytes; return elapsed;
    };
    uint64_t old_peak = 0u, new_peak = 0u;
    const uint64_t old_us = run(false, old_peak), new_us = run(true, new_peak);
    std::cout << "BENCH packed_identity nodes_per_root=" << snapshot.nodes.size() << " iterations=" << iterations
        << " total_nodes=" << uint64_t(iterations) * snapshot.nodes.size() << " old_decode_append_us=" << old_us
        << " new_stream_append_us=" << new_us << " old_scratch_peak=" << old_peak << " new_scratch_peak=" << new_peak
        << " exact_identity_equal=1 packed_proof_checked=1\n";
}
void malformed_subdivision_proofs()
{
    auto root = fixture(1u, 1u);
    const auto budget = SurfacePaintCompatibilityBudget::unlimited();
    SurfacePaintCompatibilityBuildReport report;
    std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot> output;
    check(surface_paint_encode_compatibility_root(root, 3u, 1u, budget, output, report) == Result::Success,
        "prior proof fixture");
    const auto prior = output;
    const auto proof = prior->proof_hash();
    for (const size_t index : {0u, 1u}) {
        std::vector<SurfacePaintHierarchyNodeSnapshot> nodes(root.nodes.begin(), root.nodes.end());
        nodes[index].subdivision = SurfacePaintSubdivision::Bisect0;
        auto invalid = root;
        invalid.nodes.assign(nodes.begin(), nodes.end());
        check(surface_paint_encode_compatibility_root(invalid, 3u, 1u, budget, output, report) == Result::InvalidSnapshot &&
            output == prior && output->proof_hash() == proof, "malformed subdivision replaced retained proof");
    }
}

void failures_and_defaults()
{
    const auto budget = SurfacePaintCompatibilityBudget::unlimited();
    auto root = fixture(1u, 3u);
    SurfacePaintCompatibilityBuildReport report;
    std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot> encoded;
    check(surface_paint_encode_compatibility_root(root, 3u, 1u, budget, encoded, report) == Result::Success, "initial root");
    auto previous = encoded;
    auto invalid = root; std::vector<SurfacePaintHierarchyNodeSnapshot> nodes(root.nodes.begin(), root.nodes.end()); nodes.pop_back(); invalid.nodes.assign(nodes.begin(), nodes.end());
    check(surface_paint_encode_compatibility_root(invalid, 3u, 1u, budget, encoded, report) == Result::InvalidSnapshot && encoded == previous, "invalid grammar overwrote output");
    auto tight = budget; tight.max_nodes = 1u;
    check(surface_paint_encode_compatibility_root(root, 3u, 1u, tight, encoded, report) == Result::BudgetExceeded && encoded == previous, "tight count budget");
    auto& bytes = const_cast<std::vector<uint8_t>&>(encoded->packed_bytes()); bytes[0u] ^= 1u;
    SurfacePaintHierarchySnapshot decoded;
    check(surface_paint_decode_compatibility_encoded_root(*encoded, decoded, report) == Result::PlanMismatch, "corruption accepted"); bytes[0u] ^= 1u;
    std::atomic<bool> cancel{false}; SurfacePaintBackgroundWorkControl work; work.pause_for_ms(30000u);
    Result cancelled = Result::Success;
    std::thread worker([&] { SurfacePaintCompatibilityBuildReport local;
        cancelled = surface_paint_encode_compatibility_root(root, 3u, 1u, budget, encoded, local, &cancel, &work); });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const auto start = std::chrono::steady_clock::now(); cancel.store(true); worker.join();
    check(cancelled == Result::PendingWork && encoded == previous && std::chrono::steady_clock::now() - start < std::chrono::seconds(2), "paused cancellation failed");
    for (const auto state : {SurfacePaintState::Unpainted, SurfacePaintState::Material2, static_cast<SurfacePaintState>(63u)}) {
        SurfacePaintHierarchySnapshot empty; empty.default_state = state;
        check(surface_paint_encode_compatibility_root(empty, 3u, 1u, budget, encoded, report) == Result::Success && encoded->implicit_default(), "default root");
        check(surface_paint_decode_compatibility_encoded_root(*encoded, decoded, report) == Result::Success && decoded == empty, "default decode");
        std::unique_ptr<SurfacePaintCompatibilityEncodedAssembler> assembler;
        check(SurfacePaintCompatibilityEncodedAssembler::begin(3u, state, budget, 1u << 20, assembler, report) == Result::Success, "default begin");
        for (uint32_t facet = 0u; facet < 3u; ++facet) check(assembler->append_uniform(facet, state, report) == Result::Success, "default append");
        std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> receipt;
        check(assembler->finish(receipt, report) == Result::Success && surface_paint_validate_compatibility_encoded_receipt(empty, *receipt, report) == Result::Success,
            "default reference");
        check_output_tokens(*receipt);
        const uint64_t direct_token = receipt->annotation_token();
        const uint64_t direct_hash = receipt->proof_hash();
        check(SurfacePaintCompatibilityEncodedAssembler::begin(3u, state, budget, 1u << 20, assembler, report) == Result::Success, "artifact default begin");
        for (uint32_t facet = 0u; facet < 3u; ++facet) {
            check(surface_paint_encode_compatibility_root(empty, 3u, facet, budget, encoded, report) == Result::Success &&
                assembler->append_encoded(*encoded, report) == Result::Success, "artifact default append");
        }
        check(assembler->finish(receipt, report) == Result::Success && receipt->proof_hash() == direct_hash, "uniform direct/artifact changed canonical seal");
        check_output_tokens(*receipt);
        check(receipt->annotation_token() == direct_token, "uniform direct/artifact changed annotation token");
        // A cancelled final hash operation leaves the previously sealed output
        // untouched, and retry seals the exact same legacy token.
        check(SurfacePaintCompatibilityEncodedAssembler::begin(3u, state, budget, 1u << 20, assembler, report) == Result::Success,
            "cancelled finish begin");
        for (uint32_t facet = 0u; facet < 3u; ++facet)
            check(assembler->append_uniform(facet, state, report) == Result::Success, "cancelled finish append");
        const auto* previous_receipt = receipt.get();
        cancel.store(true);
        check(assembler->finish(receipt, report, &cancel) == Result::PendingWork && receipt.get() == previous_receipt &&
            receipt->annotation_token() == direct_token, "cancelled finish replaced sealed output/token");
        cancel.store(false);
        check(assembler->finish(receipt, report) == Result::Success && receipt->annotation_token() == direct_token,
            "finish retry changed annotation token");
        check_output_tokens(*receipt);
    }
    encoded.reset(); previous.reset();
    const uint64_t baseline = SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes();
    auto full = SurfacePaintCompatibilityEncodedMemoryLease::try_acquire(SurfacePaintCompatibilityEncodedMemoryLease::process_limit_bytes() - baseline);
    check(bool(full) && !SurfacePaintCompatibilityEncodedMemoryLease::try_acquire(1u), "global cap");
    const uint64_t held = full->bytes(); check(!full->try_resize(held + 1u) && full->bytes() == held, "failed growth changed lease");
    { SurfacePaintHostMemoryScope scope(1u); full.reset(); check(scope.valid && scope.used_bytes == 0u, "persistent release polluted later scope"); }
    check(SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes() == baseline, "global pool leak");
}
}
int main(int argc, char** argv)
{
    try {
        malformed_subdivision_proofs();
        equivalent(1u, 0u); equivalent(4u, 0u); equivalent(8u, 5606u); failures_and_defaults(); identity_paths_and_failures(); projected_root_view_regression();
        compact_root_view_regression();
        validated_child_relation_failures();
        path_hash_byte_oracle_regression();
        if (argc > 1 && std::string(argv[1]) == "--identity-benchmark") benchmark_packed_identity();
        if (argc > 1 && std::string(argv[1]) == "--encoder-benchmark") benchmark_fused_encoder();
        check(SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes() == 0u, "final global leak");
        std::cout << "PASS page encoded artifacts\n"; return 0;
    } catch (const std::exception& error) { std::cerr << "FAIL " << error.what() << '\n'; return 1; }
}
