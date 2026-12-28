#include "SurfacePaintCompatibilityMaterialization.hpp"
#include "SurfacePaintSparseStructuralStore.hpp"
#include "SurfacePaintBackgroundWork.hpp"

#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>
#include <tbb/parallel_sort.h>
#include <tbb/parallel_reduce.h>
#include <tbb/task_arena.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <list>
#include <mutex>
#include <new>
#include <numeric>
#include <tuple>
#include <utility>

namespace Slic3r {
namespace {

constexpr uint64_t kAccountingHeaderBytes = 96u +
    4u * (kSurfacePaintMaterialCount / 32u);
constexpr uint64_t kAccountingFacetBytes = 48u;
constexpr uint64_t kAccountingNodeBytes = 64u;
constexpr uint64_t kAccountingLeafIndexBytes = 4u;
constexpr uint64_t kAccountingLeafEdgeBytes = 32u;
constexpr uint64_t kAccountingStitchPairBytes = 24u;
constexpr uint64_t kAccountingFacetSeamExtraBytes = 168u;
constexpr uint64_t kAccountingSelectorNibbleBytes = 2u;

// Bound geometric growth explicitly on all supported STL implementations.
// Admission charges three payloads at a growth point: retained old capacity
// plus a replacement of twice the live count.
template<class T> void reserve_stitch_append(std::vector<T>& values)
{
    if (values.size() == values.capacity()) {
        const size_t growth = std::max(size_t(1), values.size());
        if (growth > values.max_size() - values.size())
            throw std::bad_alloc();
        values.reserve(values.size() + growth);
    }
}
static_assert(sizeof(SurfacePaintCompatibilityStitchPair) * 3u <= kAccountingStitchPairBytes);
static_assert(sizeof(SurfacePaintCompatibilityFacetSeam) * 3u <=
              kAccountingStitchPairBytes + kAccountingFacetSeamExtraBytes);

void fnv1a_append_byte(uint64_t& hash, uint8_t value)
{
    constexpr uint64_t kFnvPrime = 1099511628211ULL;
    hash ^= value;
    hash *= kFnvPrime;
}

template<class Integer> void fnv1a_append_integer(uint64_t& hash, Integer value)
{
    for (size_t byte = 0u; byte < sizeof(Integer); ++byte)
        fnv1a_append_byte(hash,
            static_cast<uint8_t>((value >> (8u * byte)) &
                                 static_cast<Integer>(0xffu)));
}

uint64_t saturating_add(uint64_t lhs, uint64_t rhs)
{
    return rhs > std::numeric_limits<uint64_t>::max() - lhs ?
               std::numeric_limits<uint64_t>::max() : lhs + rhs;
}

uint64_t saturating_multiply(uint64_t lhs, uint64_t rhs)
{
    if (lhs == 0u || rhs == 0u)
        return 0u;
    return lhs > std::numeric_limits<uint64_t>::max() / rhs ?
               std::numeric_limits<uint64_t>::max() : lhs * rhs;
}

SurfacePaintCompatibilityMemoryUsage make_usage(
    uint64_t facet_count,
    uint64_t node_count,
    uint64_t leaf_count,
    uint64_t edge_count,
    uint64_t stitch_count,
    uint64_t nibble_count,
    uint64_t facet_seam_count = 0u,
    uint64_t peak_scratch_bytes = 0u)
{
    SurfacePaintCompatibilityMemoryUsage usage;
    usage.materialized_facets = facet_count;
    usage.nodes = node_count;
    usage.leaves = leaf_count;
    usage.leaf_edges = edge_count;
    usage.stitch_pairs = stitch_count;
    usage.selector_nibbles = nibble_count;

    uint64_t bytes = kAccountingHeaderBytes;
    bytes = saturating_add(bytes,
        saturating_multiply(facet_count, kAccountingFacetBytes));
    bytes = saturating_add(bytes,
        saturating_multiply(node_count, kAccountingNodeBytes));
    bytes = saturating_add(bytes,
        saturating_multiply(leaf_count, kAccountingLeafIndexBytes));
    bytes = saturating_add(bytes,
        saturating_multiply(edge_count, kAccountingLeafEdgeBytes));
    bytes = saturating_add(bytes,
        saturating_multiply(stitch_count, kAccountingStitchPairBytes));
    // v3 charges compact edges plus boundary indices, vector growth (old and
    // new stitch/seam allocations), selector output, and facet-local scratch.
    bytes = saturating_add(bytes,
        saturating_multiply(facet_seam_count,
                            kAccountingFacetSeamExtraBytes));
    bytes = saturating_add(bytes,
        saturating_multiply(nibble_count, kAccountingSelectorNibbleBytes));
    usage.total_accounted_bytes = saturating_add(bytes, peak_scratch_bytes);
    return usage;
}

bool within_budget(const SurfacePaintCompatibilityMemoryUsage& usage,
                   const SurfacePaintCompatibilityBudget& budget)
{
    return usage.materialized_facets <= budget.max_materialized_facets &&
           usage.nodes <= budget.max_nodes &&
           usage.leaves <= budget.max_leaves &&
           usage.leaf_edges <= budget.max_leaf_edges &&
           usage.stitch_pairs <= budget.max_stitch_pairs &&
           usage.selector_nibbles <= budget.max_selector_nibbles &&
           usage.total_accounted_bytes <= budget.max_accounted_bytes;
}

uint8_t selector_state_code(SurfacePaintState state)
{
    return surface_paint_state_is_valid(state) ?
        static_cast<uint8_t>(state) : std::numeric_limits<uint8_t>::max();
}

uint64_t selector_nibbles_for_state(SurfacePaintState state)
{
    const uint8_t code = selector_state_code(state);
    return code < 3u ? 1u : 2u + (code - 3u) / 15u;
}

struct NodeSeed {
    SurfacePaintHierarchyNodeSnapshot snapshot;
    bool implicit_default = false;
};

SurfacePaintCompatibilityResult fail(
    SurfacePaintCompatibilityResult result,
    SurfacePaintCompatibilityBuildReport& report);

bool adjacency_less(const SurfacePaintCompatibilityFacetAdjacency& lhs,
                    const SurfacePaintCompatibilityFacetAdjacency& rhs)
{
    return std::tie(lhs.facet_id, lhs.source_edge,
                    lhs.neighbor_facet_id, lhs.neighbor_source_edge,
                    lhs.reverse_interval) <
           std::tie(rhs.facet_id, rhs.source_edge,
                    rhs.neighbor_facet_id, rhs.neighbor_source_edge,
                    rhs.reverse_interval);
}

SurfacePaintCompatibilityResult canonicalize_topology(
    const SurfacePaintCompatibilityTopology& topology,
    std::vector<SurfacePaintCompatibilityFacetAdjacency>& canonical,
    uint64_t& topology_hash,
    SurfacePaintCompatibilityBuildReport& report)
{
    if (topology.topology_version != kSurfacePaintCompatibilityTopologyVersion ||
        topology.facet_count > static_cast<uint32_t>(INT_MAX) ||
        topology.facet_edges.size() !=
            static_cast<size_t>(topology.facet_count) * 3u)
        return fail(SurfacePaintCompatibilityResult::InvalidTopology, report);

    canonical = topology.facet_edges;
    constexpr size_t kTopologyGrainSize = 64u * 1024u;
    const size_t edge_count = canonical.size();
    const auto atomic_min = [](std::atomic<size_t>& target, size_t value) {
        size_t current = target.load(std::memory_order_relaxed);
        while (value < current &&
               !target.compare_exchange_weak(
                   current, value, std::memory_order_relaxed,
                   std::memory_order_relaxed)) {
        }
    };

    // Phase-1 produces (facet_id, source_edge) order already. Detect that
    // common case in parallel and avoid sorting tens of millions of records;
    // generic callers with unordered input retain canonical behavior through
    // a deterministic TBB parallel sort.
    std::atomic<size_t> first_out_of_order{edge_count};
    tbb::parallel_for(
        tbb::blocked_range<size_t>(0u, edge_count, kTopologyGrainSize),
        [&](const tbb::blocked_range<size_t>& range) {
            size_t idx = std::max<size_t>(1u, range.begin());
            for (; idx < range.end(); ++idx) {
                if (adjacency_less(canonical[idx], canonical[idx - 1u])) {
                    atomic_min(first_out_of_order, idx);
                    break;
                }
            }
        });
    if (first_out_of_order.load(std::memory_order_relaxed) != edge_count)
        tbb::parallel_sort(canonical.begin(), canonical.end(), adjacency_less);

    // Every worker only reads the now-frozen vector. Keep the lowest failing
    // index atomically so diagnostics remain identical and deterministic.
    std::atomic<size_t> first_invalid{edge_count};
    tbb::parallel_for(
        tbb::blocked_range<size_t>(0u, edge_count, kTopologyGrainSize),
        [&](const tbb::blocked_range<size_t>& range) {
            for (size_t idx = range.begin(); idx < range.end(); ++idx) {
                const SurfacePaintCompatibilityFacetAdjacency& edge =
                    canonical[idx];
                const uint32_t expected_facet =
                    static_cast<uint32_t>(idx / 3u);
                const uint8_t expected_edge =
                    static_cast<uint8_t>(idx % 3u);
                bool valid = edge.facet_id == expected_facet &&
                             edge.source_edge == expected_edge;
                if (valid) {
                    const bool boundary = edge.neighbor_facet_id ==
                        kSurfacePaintCompatibilityInvalidIndex;
                    if (boundary) {
                        valid = edge.neighbor_source_edge ==
                                    kSurfacePaintCompatibilityInvalidEdge &&
                                !edge.reverse_interval;
                    } else {
                        valid = edge.neighbor_facet_id < topology.facet_count &&
                                edge.neighbor_source_edge < 3u &&
                                edge.neighbor_facet_id != edge.facet_id;
                        if (valid) {
                            const auto& reciprocal = canonical[
                                static_cast<size_t>(edge.neighbor_facet_id) *
                                    3u + edge.neighbor_source_edge];
                            valid = reciprocal.neighbor_facet_id ==
                                        edge.facet_id &&
                                    reciprocal.neighbor_source_edge ==
                                        edge.source_edge &&
                                    reciprocal.reverse_interval ==
                                        edge.reverse_interval;
                        }
                    }
                }
                if (!valid)
                    atomic_min(first_invalid, idx);
            }
        });
    const size_t failed_index =
        first_invalid.load(std::memory_order_relaxed);
    if (failed_index != edge_count) {
        const auto& edge = canonical[failed_index];
        report.first_failed_key = surface_paint_root_cell_key(
            std::min(edge.facet_id, topology.facet_count));
        report.first_failed_edge_index = failed_index;
        return fail(SurfacePaintCompatibilityResult::InvalidTopology, report);
    }

    // This FNV stream is a persisted compatibility identity. It deliberately
    // remains sequential: an ordinary parallel reduction would change the
    // byte order and invalidate existing Store/registry data.
    topology_hash = 14695981039346656037ULL;
    fnv1a_append_integer(topology_hash, topology.topology_version);
    fnv1a_append_integer(topology_hash, topology.facet_count);
    fnv1a_append_integer(topology_hash, static_cast<uint64_t>(canonical.size()));
    for (const SurfacePaintCompatibilityFacetAdjacency& edge : canonical) {
        fnv1a_append_integer(topology_hash, edge.facet_id);
        fnv1a_append_integer(topology_hash, edge.source_edge);
        fnv1a_append_integer(topology_hash, edge.neighbor_facet_id);
        fnv1a_append_integer(topology_hash, edge.neighbor_source_edge);
        fnv1a_append_integer(topology_hash,
                             static_cast<uint8_t>(edge.reverse_interval));
    }
    return SurfacePaintCompatibilityResult::Success;
}

uint32_t find_node_index(const std::vector<SurfacePaintCompatibilityNode>& nodes,
                         const SurfacePaintCellKey& key, size_t begin, size_t end)
{
    const auto found = std::lower_bound(nodes.begin() + begin, nodes.begin() + end, key,
        [](const SurfacePaintCompatibilityNode& node,
           const SurfacePaintCellKey& candidate) { return node.key < candidate; });
    if (found == nodes.begin() + end || found->key != key)
        return kSurfacePaintCompatibilityInvalidIndex;
    return static_cast<uint32_t>(found - nodes.begin());
}

using LineGroupKey = std::tuple<int32_t, int32_t, int64_t>;

// Work in one facet at a time. Normalize the tangent and scale the signed
// intercept to a common denominator so collinear coarse and fine edges agree.
LineGroupKey line_group_key(const SurfacePaintCompatibilityLeafEdge& edge)
{
    int32_t dx = int32_t(edge.second[0]) - int32_t(edge.first[0]);
    int32_t dy = int32_t(edge.second[1]) - int32_t(edge.first[1]);
    const int32_t divisor = std::gcd(dx, dy) * ((dx < 0 || (!dx && dy < 0)) ? -1 : 1);
    dx /= divisor;
    dy /= divisor;
    const int64_t intercept = int64_t(dx) * edge.first[1] - int64_t(dy) * edge.first[0];
    return {dx, dy, intercept * (int64_t{1} << (kSurfacePaintMaxLevel - edge.level))};
}

// Root seams follow the selector's directed local edge. Internal intervals
// use x unless the line is vertical; this projection is injective on the line.
std::pair<uint32_t, uint32_t> edge_coordinates(const SurfacePaintCompatibilityLeafEdge& edge)
{
    const uint8_t axis = edge.source_edge == kSurfacePaintCompatibilityInvalidEdge ?
        uint8_t(edge.first[0] == edge.second[0]) : uint8_t((edge.source_edge + 1) % 3);
    const auto project = [&](const auto& point) {
        return axis < 2 ? point[axis] : (uint32_t{1} << edge.level) - point[0] - point[1];
    };
    return {project(edge.first), project(edge.second)};
}

bool compatibility_leaf_triangle(const std::vector<SurfacePaintCompatibilityNode>& nodes, uint32_t leaf,
                                 SurfacePaintDyadicTriangle& triangle)
{
    std::array<uint32_t, kSurfacePaintMaxLevel> trail;
    const uint16_t depth = nodes[leaf].key.level;
    if (depth > trail.size()) return false;
    uint32_t index = leaf;
    for (uint16_t level = depth; level; --level) {
        trail[level - 1] = index;
        index = nodes[index].parent_node_index;
        if (index >= nodes.size()) return false;
    }
    if (!surface_paint_cell_dyadic_triangle(nodes[index].key, triangle)) return false;
    for (uint16_t level = 0; level < depth; ++level) {
        const auto& parent = nodes[index];
        index = trail[level];
        SurfacePaintSubdivision split;
        if (!surface_paint_subdivision_from_selector(parent.selector_split_sides, parent.selector_special_side, split) ||
            !surface_paint_subdivision_child_triangle(triangle, split,
                static_cast<SurfacePaintChild>(nodes[index].selector_child_index), triangle)) return false;
    }
    return true;
}

bool append_selector_node(
    uint32_t node_index,
    const std::vector<SurfacePaintCompatibilityNode>& nodes,
    std::vector<uint8_t>& nibbles,
    SurfacePaintCompatibilityStateMask& used_state_mask)
{
    if (node_index >= nodes.size())
        return false;
    const SurfacePaintCompatibilityNode& node = nodes[node_index];
    if (node.kind == SurfacePaintHierarchyNodeKind::Uniform) {
        if (node.selector_split_sides != 0u || !surface_paint_state_code_is_valid(node.selector_state_code))
            return false;
        const uint8_t state = node.selector_state_code;
        used_state_mask[state / 32u] |= uint32_t{1u} << (state % 32u);
        if (state < 3u) {
            nibbles.emplace_back(static_cast<uint8_t>(state << 2u));
        } else {
            // Match TriangleSelector: 0xC marker, 0xF continuation nibbles,
            // then a remainder below 15. Split bits remain zero.
            nibbles.emplace_back(static_cast<uint8_t>(0x0cu));
            uint32_t remainder = state - 3u;
            while (remainder >= 15u) {
                nibbles.emplace_back(static_cast<uint8_t>(0x0fu));
                remainder -= 15u;
            }
            nibbles.emplace_back(static_cast<uint8_t>(remainder));
        }
        return true;
    }
    SurfacePaintSubdivision split;
    if (node.kind != SurfacePaintHierarchyNodeKind::Mixed ||
        !surface_paint_subdivision_from_selector(node.selector_split_sides, node.selector_special_side, split))
        return false;

    nibbles.emplace_back(uint8_t((node.selector_special_side << 2) | node.selector_split_sides));
    // TriangleSelector serializes children in reverse selector-index order for
    // compatibility with its historical bitstream. Resolve through the
    // explicit mapping instead of assuming enum ordinals are forever stable.
    for (int selector_child = node.selector_split_sides; selector_child >= 0; --selector_child) {
        uint32_t child_node = kSurfacePaintCompatibilityInvalidIndex;
        for (uint8_t logical_child = 0u;
             logical_child < kSurfacePaintChildCount; ++logical_child) {
            if (surface_paint_triangle_selector_child_index(
                    static_cast<SurfacePaintChild>(logical_child)) ==
                static_cast<uint8_t>(selector_child)) {
                child_node = node.child_node_indices[logical_child];
                break;
            }
        }
        if (child_node == kSurfacePaintCompatibilityInvalidIndex ||
            !append_selector_node(child_node, nodes, nibbles, used_state_mask))
            return false;
    }
    return true;
}

SurfacePaintCompatibilityResult fail(
    SurfacePaintCompatibilityResult result,
    SurfacePaintCompatibilityBuildReport& report)
{
    report.result = result;
    return result;
}

} // namespace

const char* surface_paint_compatibility_result_name(
    SurfacePaintCompatibilityResult result)
{
    switch (result) {
    case SurfacePaintCompatibilityResult::Success: return "success";
    case SurfacePaintCompatibilityResult::InvalidInput: return "invalid_input";
    case SurfacePaintCompatibilityResult::InvalidSnapshot: return "invalid_snapshot";
    case SurfacePaintCompatibilityResult::FacetOutOfRange: return "facet_out_of_range";
    case SurfacePaintCompatibilityResult::LegacyIndexOverflow: return "legacy_index_overflow";
    case SurfacePaintCompatibilityResult::BudgetExceeded: return "budget_exceeded";
    case SurfacePaintCompatibilityResult::NonConformingLeafPartition: return "nonconforming_leaf_partition";
    case SurfacePaintCompatibilityResult::InvalidTopology: return "invalid_topology";
    case SurfacePaintCompatibilityResult::NonConformingFacetSeam: return "nonconforming_facet_seam";
    case SurfacePaintCompatibilityResult::UnsupportedFacetSeamRatio: return "unsupported_facet_seam_ratio";
    case SurfacePaintCompatibilityResult::PlanMismatch: return "plan_mismatch";
    case SurfacePaintCompatibilityResult::PendingWork: return "pending_work";
    case SurfacePaintCompatibilityResult::UnpublishedSnapshot: return "unpublished_snapshot";
    case SurfacePaintCompatibilityResult::HierarchyHashMismatch: return "hierarchy_hash_mismatch";
    }
    return "unknown";
}

SurfacePaintCompatibilityBudget SurfacePaintCompatibilityBudget::unlimited()
{
    return {};
}

bool SurfacePaintCompatibilityMemoryUsage::operator==(
    const SurfacePaintCompatibilityMemoryUsage& other) const
{
    return accounting_version == other.accounting_version &&
           materialized_facets == other.materialized_facets &&
           nodes == other.nodes && leaves == other.leaves &&
           leaf_edges == other.leaf_edges &&
           stitch_pairs == other.stitch_pairs &&
           selector_nibbles == other.selector_nibbles &&
           total_accounted_bytes == other.total_accounted_bytes;
}

bool SurfacePaintCompatibilityFacet::operator==(
    const SurfacePaintCompatibilityFacet& other) const
{
    return facet_id == other.facet_id &&
           root_node_index == other.root_node_index &&
           first_selector_nibble == other.first_selector_nibble &&
           selector_nibble_count == other.selector_nibble_count &&
           leaf_count == other.leaf_count && max_level == other.max_level &&
           implicit_default == other.implicit_default;
}

bool SurfacePaintCompatibilityNode::operator==(
    const SurfacePaintCompatibilityNode& other) const
{
    return key == other.key && kind == other.kind && state == other.state &&
           parent_node_index == other.parent_node_index &&
           child_node_indices == other.child_node_indices &&
           selector_child_index == other.selector_child_index &&
           selector_split_sides == other.selector_split_sides &&
           selector_special_side == other.selector_special_side &&
           selector_state_code == other.selector_state_code &&
           implicit_default == other.implicit_default;
}

bool SurfacePaintCompatibilityLeafEdge::operator==(
    const SurfacePaintCompatibilityLeafEdge& other) const
{
    return leaf_node_index == other.leaf_node_index &&
           local_edge == other.local_edge && level == other.level &&
           first == other.first && second == other.second &&
           source_edge == other.source_edge;
}

bool SurfacePaintCompatibilityStitchPair::operator==(
    const SurfacePaintCompatibilityStitchPair& other) const
{
    return coarse_edge_index == other.coarse_edge_index &&
           fine_edge_index == other.fine_edge_index;
}

bool SurfacePaintCompatibilityFacetAdjacency::operator==(
    const SurfacePaintCompatibilityFacetAdjacency& other) const
{
    return facet_id == other.facet_id && source_edge == other.source_edge &&
           neighbor_facet_id == other.neighbor_facet_id &&
           neighbor_source_edge == other.neighbor_source_edge &&
           reverse_interval == other.reverse_interval;
}

bool SurfacePaintCompatibilityFacetSeam::operator==(
    const SurfacePaintCompatibilityFacetSeam& other) const
{
    return first_leaf_edge_index == other.first_leaf_edge_index &&
           second_leaf_edge_index == other.second_leaf_edge_index &&
           first_facet_id == other.first_facet_id &&
           second_facet_id == other.second_facet_id &&
           first_source_edge == other.first_source_edge &&
           second_source_edge == other.second_source_edge &&
           first_level == other.first_level &&
           second_level == other.second_level &&
           common_level == other.common_level &&
           interval_begin == other.interval_begin &&
           interval_end == other.interval_end &&
           reverse_interval == other.reverse_interval;
}

bool SurfacePaintCompatibilityMaterializationPlan::operator==(
    const SurfacePaintCompatibilityMaterializationPlan& other) const
{
    return plan_version == other.plan_version &&
           child_permutation_version == other.child_permutation_version &&
           facet_count == other.facet_count &&
           default_state == other.default_state &&
           source_hierarchy_hash == other.source_hierarchy_hash &&
           source_topology_hash == other.source_topology_hash &&
           streamed_proof_hash == other.streamed_proof_hash &&
           facets == other.facets && nodes == other.nodes &&
           leaf_node_indices == other.leaf_node_indices &&
           leaf_edges == other.leaf_edges &&
           internal_stitches == other.internal_stitches &&
           facet_seams == other.facet_seams &&
           selector_nibbles == other.selector_nibbles &&
           used_state_mask == other.used_state_mask &&
           memory_usage == other.memory_usage && plan_hash == other.plan_hash;
}

bool SurfacePaintCompatibilityBarrierToken::operator==(
    const SurfacePaintCompatibilityBarrierToken& other) const
{
    return barrier_version == other.barrier_version &&
           volume_id == other.volume_id &&
           mesh_revision == other.mesh_revision &&
           domain_revision == other.domain_revision &&
           commit_revision == other.commit_revision &&
           store_logical_hash == other.store_logical_hash &&
           hierarchy_hash == other.hierarchy_hash &&
           materialization_plan_hash == other.materialization_plan_hash &&
           facet_count == other.facet_count &&
           selector_bit_count == other.selector_bit_count &&
           input_hash == other.input_hash;
}

uint64_t surface_paint_compatibility_plan_hash(
    const SurfacePaintCompatibilityMaterializationPlan& plan)
{
    uint64_t hash = 14695981039346656037ULL;
    fnv1a_append_integer(hash, kSurfacePaintCompatibilityHashVersion);
    fnv1a_append_integer(hash, plan.plan_version);
    fnv1a_append_integer(hash, plan.child_permutation_version);
    fnv1a_append_integer(hash, plan.facet_count);
    fnv1a_append_integer(hash, static_cast<uint8_t>(plan.default_state));
    fnv1a_append_integer(hash, plan.source_hierarchy_hash);
    fnv1a_append_integer(hash, plan.source_topology_hash);
    if (plan.plan_version == kSurfacePaintCompatibilityStreamPlanVersion ||
        plan.plan_version == kSurfacePaintCompatibilityRootFragmentPlanVersion ||
        plan.plan_version == kSurfacePaintCompatibilityHybridPlanVersion)
        fnv1a_append_integer(hash, plan.streamed_proof_hash);

    fnv1a_append_integer(hash, static_cast<uint64_t>(plan.facets.size()));
    for (const SurfacePaintCompatibilityFacet& facet : plan.facets) {
        fnv1a_append_integer(hash, facet.facet_id);
        fnv1a_append_integer(hash, facet.root_node_index);
        fnv1a_append_integer(hash, facet.first_selector_nibble);
        fnv1a_append_integer(hash, facet.selector_nibble_count);
        fnv1a_append_integer(hash, facet.leaf_count);
        fnv1a_append_integer(hash, facet.max_level);
        fnv1a_append_integer(hash, static_cast<uint8_t>(facet.implicit_default));
    }

    fnv1a_append_integer(hash, static_cast<uint64_t>(plan.nodes.size()));
    for (const SurfacePaintCompatibilityNode& node : plan.nodes) {
        fnv1a_append_integer(hash, node.key.facet_id);
        fnv1a_append_integer(hash, node.key.level);
        fnv1a_append_integer(hash, node.key.child_path);
        fnv1a_append_integer(hash, static_cast<uint8_t>(node.kind));
        fnv1a_append_integer(hash, static_cast<uint8_t>(node.state));
        fnv1a_append_integer(hash, node.parent_node_index);
        for (uint32_t child : node.child_node_indices)
            fnv1a_append_integer(hash, child);
        fnv1a_append_integer(hash, node.selector_child_index);
        fnv1a_append_integer(hash, node.selector_split_sides);
        fnv1a_append_integer(hash, node.selector_special_side);
        fnv1a_append_integer(hash, node.selector_state_code);
        fnv1a_append_integer(hash, static_cast<uint8_t>(node.implicit_default));
    }

    fnv1a_append_integer(hash,
        static_cast<uint64_t>(plan.leaf_node_indices.size()));
    for (uint32_t node_index : plan.leaf_node_indices)
        fnv1a_append_integer(hash, node_index);

    fnv1a_append_integer(hash, static_cast<uint64_t>(plan.leaf_edges.size()));
    for (const SurfacePaintCompatibilityLeafEdge& edge : plan.leaf_edges) {
        fnv1a_append_integer(hash, edge.leaf_node_index);
        fnv1a_append_integer(hash, edge.local_edge);
        fnv1a_append_integer(hash, edge.level);
        for (auto coordinate : edge.first) fnv1a_append_integer(hash, coordinate);
        for (auto coordinate : edge.second) fnv1a_append_integer(hash, coordinate);
        fnv1a_append_integer(hash, edge.source_edge);
    }

    fnv1a_append_integer(hash,
        static_cast<uint64_t>(plan.internal_stitches.size()));
    for (const SurfacePaintCompatibilityStitchPair& stitch :
         plan.internal_stitches) {
        fnv1a_append_integer(hash, stitch.coarse_edge_index);
        fnv1a_append_integer(hash, stitch.fine_edge_index);
    }

    fnv1a_append_integer(hash,
        static_cast<uint64_t>(plan.facet_seams.size()));
    for (const SurfacePaintCompatibilityFacetSeam& seam : plan.facet_seams) {
        fnv1a_append_integer(hash, seam.first_leaf_edge_index);
        fnv1a_append_integer(hash, seam.second_leaf_edge_index);
        fnv1a_append_integer(hash, seam.first_facet_id);
        fnv1a_append_integer(hash, seam.second_facet_id);
        fnv1a_append_integer(hash, seam.first_source_edge);
        fnv1a_append_integer(hash, seam.second_source_edge);
        fnv1a_append_integer(hash, seam.first_level);
        fnv1a_append_integer(hash, seam.second_level);
        fnv1a_append_integer(hash, seam.common_level);
        fnv1a_append_integer(hash, seam.interval_begin);
        fnv1a_append_integer(hash, seam.interval_end);
        fnv1a_append_integer(hash, static_cast<uint8_t>(seam.reverse_interval));
    }

    fnv1a_append_integer(hash,
        static_cast<uint64_t>(plan.selector_nibbles.size()));
    for (uint8_t nibble : plan.selector_nibbles)
        fnv1a_append_integer(hash, nibble);
    for (uint32_t word : plan.used_state_mask)
        fnv1a_append_integer(hash, word);

    fnv1a_append_integer(hash, plan.memory_usage.accounting_version);
    fnv1a_append_integer(hash, plan.memory_usage.materialized_facets);
    fnv1a_append_integer(hash, plan.memory_usage.nodes);
    fnv1a_append_integer(hash, plan.memory_usage.leaves);
    fnv1a_append_integer(hash, plan.memory_usage.leaf_edges);
    fnv1a_append_integer(hash, plan.memory_usage.stitch_pairs);
    fnv1a_append_integer(hash, plan.memory_usage.selector_nibbles);
    fnv1a_append_integer(hash, plan.memory_usage.total_accounted_bytes);
    return hash;
}

static SurfacePaintCompatibilityResult build_compatibility_materialization_impl(
    const SurfacePaintHierarchySnapshot& snapshot,
    uint32_t facet_count,
    const std::vector<SurfacePaintCompatibilityFacetAdjacency>& canonical_topology,
    uint64_t topology_hash,
    bool evaluate_seams,
    const SurfacePaintCompatibilityBudget& budget,
    SurfacePaintCompatibilityMaterializationPlan& out_plan,
    SurfacePaintCompatibilityBuildReport& out_report,
    bool canonical_facet_range_verified = false)
{
    SurfacePaintCompatibilityBuildReport report;
    report.source_node_count = snapshot.nodes.size();

    if (!canonical_facet_range_verified && !surface_paint_hierarchy_snapshot_is_valid(snapshot)) {
        out_report = report;
        return fail(SurfacePaintCompatibilityResult::InvalidSnapshot, out_report);
    }
    if (facet_count > static_cast<uint32_t>(INT_MAX)) {
        out_report = report;
        return fail(SurfacePaintCompatibilityResult::LegacyIndexOverflow, out_report);
    }
    struct NodeScanSummary {
        uint64_t explicit_root_count = 0u;
        uint64_t leaf_count = 0u;
        uint64_t selector_nibble_count = 0u;
        size_t first_out_of_range = 0u;
    };
    constexpr size_t kNodeScanGrainSize = 16u * 1024u;
    const NodeScanSummary scan = tbb::parallel_reduce(
        tbb::blocked_range<size_t>(0u, snapshot.nodes.size(),
                                   kNodeScanGrainSize),
        NodeScanSummary{0u, 0u, 0u, snapshot.nodes.size()},
        [&](const tbb::blocked_range<size_t>& range,
            NodeScanSummary local) {
            auto input = snapshot.nodes.begin() + range.begin();
            for (size_t idx = range.begin(); idx < range.end(); ++idx, ++input) {
                const SurfacePaintHierarchyNodeSnapshot& node = *input;
                if (node.key.facet_id >= facet_count) {
                    local.first_out_of_range =
                        std::min(local.first_out_of_range, idx);
                    continue;
                }
                if (node.key.level == 0u)
                    ++local.explicit_root_count;
                if (node.kind == SurfacePaintHierarchyNodeKind::Uniform) {
                    ++local.leaf_count;
                    local.selector_nibble_count = saturating_add(
                        local.selector_nibble_count,
                        selector_nibbles_for_state(node.state));
                } else {
                    local.selector_nibble_count = saturating_add(
                        local.selector_nibble_count, 1u);
                }
            }
            return local;
        },
        [](NodeScanSummary lhs, const NodeScanSummary& rhs) {
            lhs.explicit_root_count = saturating_add(
                lhs.explicit_root_count, rhs.explicit_root_count);
            lhs.leaf_count = saturating_add(lhs.leaf_count, rhs.leaf_count);
            lhs.selector_nibble_count = saturating_add(
                lhs.selector_nibble_count, rhs.selector_nibble_count);
            lhs.first_out_of_range =
                std::min(lhs.first_out_of_range, rhs.first_out_of_range);
            return lhs;
        });
    if (scan.first_out_of_range != snapshot.nodes.size()) {
        report.first_failed_key =
            snapshot.nodes[scan.first_out_of_range].key;
        out_report = report;
        return fail(SurfacePaintCompatibilityResult::FacetOutOfRange,
                    out_report);
    }
    const uint64_t explicit_root_count = scan.explicit_root_count;
    uint64_t leaf_count = scan.leaf_count;
    uint64_t selector_nibble_count = scan.selector_nibble_count;

    const bool materialize_implicit_default =
        snapshot.default_state != SurfacePaintState::Unpainted;
    const uint64_t implicit_root_count = materialize_implicit_default ?
        static_cast<uint64_t>(facet_count) - explicit_root_count : 0u;
    report.implicit_default_root_count = implicit_root_count;
    leaf_count = saturating_add(leaf_count, implicit_root_count);
    selector_nibble_count = saturating_add(selector_nibble_count,
        saturating_multiply(implicit_root_count,
            selector_nibbles_for_state(snapshot.default_state)));

    const uint64_t node_count = saturating_add(snapshot.nodes.size(),
                                               implicit_root_count);
    const uint64_t materialized_facet_count = materialize_implicit_default ?
        facet_count : explicit_root_count;
    const uint64_t edge_count = saturating_multiply(leaf_count, 3u);
    report.node_seed_staging_bytes = implicit_root_count == 0u ? 0u :
        saturating_multiply(node_count, sizeof(NodeSeed));
    report.leaf_edge_payload_bytes = saturating_multiply(edge_count,
        sizeof(SurfacePaintCompatibilityLeafEdge));
    report.required = make_usage(materialized_facet_count, node_count,
                                 leaf_count, edge_count, 0u,
                                 selector_nibble_count);

    if (node_count > std::numeric_limits<uint32_t>::max() ||
        edge_count > std::numeric_limits<uint32_t>::max() ||
        selector_nibble_count > static_cast<uint64_t>(INT_MAX / 4)) {
        out_report = report;
        return fail(SurfacePaintCompatibilityResult::LegacyIndexOverflow,
                    out_report);
    }
    if (!within_budget(report.required, budget)) {
        out_report = report;
        return fail(SurfacePaintCompatibilityResult::BudgetExceeded,
                    out_report);
    }

    try {
        SurfacePaintCompatibilityMaterializationPlan candidate;
        candidate.facet_count = facet_count;
        candidate.default_state = snapshot.default_state;
        candidate.source_hierarchy_hash =
            surface_paint_hierarchy_snapshot_logical_hash(snapshot);
        candidate.source_topology_hash = topology_hash;

        constexpr size_t kNodeBuildGrainSize = 8u * 1024u;
        std::vector<NodeSeed> seeds;
        // A validated snapshot is already canonical. Only insertion of implicit
        // painted roots needs the legacy merge/sort staging vector.
        if (implicit_root_count != 0u) {
            seeds.resize(static_cast<size_t>(node_count));
            tbb::parallel_for(
                tbb::blocked_range<size_t>(0u, snapshot.nodes.size(),
                                           kNodeBuildGrainSize),
                [&](const tbb::blocked_range<size_t>& range) {
                    for (size_t idx = range.begin(); idx < range.end(); ++idx)
                        seeds[idx] = {snapshot.nodes[idx], false};
                });

            size_t seed_write_idx = snapshot.nodes.size();
            if (materialize_implicit_default) {
                std::vector<uint32_t> explicit_root_facets;
                explicit_root_facets.reserve(static_cast<size_t>(explicit_root_count));
                for (const SurfacePaintHierarchyNodeSnapshot& node : snapshot.nodes) {
                    if (node.key.level == 0u)
                        explicit_root_facets.emplace_back(node.key.facet_id);
                }
                size_t explicit_idx = 0u;
                for (uint32_t facet_id = 0u; facet_id < facet_count; ++facet_id) {
                    if (explicit_idx < explicit_root_facets.size() &&
                        explicit_root_facets[explicit_idx] == facet_id) {
                        ++explicit_idx;
                        continue;
                    }
                    NodeSeed seed;
                    seed.snapshot.key = surface_paint_root_cell_key(facet_id);
                    seed.snapshot.kind = SurfacePaintHierarchyNodeKind::Uniform;
                    seed.snapshot.state = snapshot.default_state;
                    seed.implicit_default = true;
                    seeds[seed_write_idx++] = seed;
                }
            }
            if (seed_write_idx != seeds.size()) {
                out_report = report;
                return fail(SurfacePaintCompatibilityResult::InvalidSnapshot,
                            out_report);
            }
            // Keep compatibility materialization sparse. Cross-facet conformity
            // is represented below as exact dyadic overlap obligations; it must not
            // synthesize a boundary frame across the source topology component.
            tbb::parallel_sort(seeds.begin(), seeds.end(),
                [](const NodeSeed& lhs, const NodeSeed& rhs) {
                    return lhs.snapshot.key < rhs.snapshot.key;
                });
        }

        candidate.nodes.resize(static_cast<size_t>(node_count));
        tbb::parallel_for(
            tbb::blocked_range<size_t>(0u, candidate.nodes.size(),
                                       kNodeBuildGrainSize),
            [&](const tbb::blocked_range<size_t>& range) {
                auto input = snapshot.nodes.begin() + std::min(range.begin(), snapshot.nodes.size());
                for (size_t idx = range.begin(); idx < range.end(); ++idx) {
                    const NodeSeed seed = implicit_root_count == 0u ? NodeSeed{*input++, false} : seeds[idx];
                    SurfacePaintCompatibilityNode& node =
                        candidate.nodes[idx];
                    node.key = seed.snapshot.key;
                    node.kind = seed.snapshot.kind;
                    node.state = seed.snapshot.state;
                    node.implicit_default = seed.implicit_default;
                    if (node.kind == SurfacePaintHierarchyNodeKind::Mixed) {
                        node.selector_split_sides = surface_paint_subdivision_split_sides(seed.snapshot.subdivision);
                        node.selector_special_side = surface_paint_subdivision_special_side(seed.snapshot.subdivision);
                        node.selector_state_code =
                            std::numeric_limits<uint8_t>::max();
                    } else {
                        node.selector_split_sides = 0u;
                        node.selector_special_side = 0u;
                        node.selector_state_code =
                            selector_state_code(node.state);
                    }
                }
            });

        const auto resolve_node_links =
            [&](size_t node_idx, size_t facet_begin, size_t facet_end, SurfacePaintCellKey& failed_key) {
                SurfacePaintCompatibilityNode& node =
                    candidate.nodes[node_idx];
                if (node.key.level > 0u) {
                    SurfacePaintCellKey parent_key;
                    SurfacePaintChild logical_child =
                        SurfacePaintChild::Invalid;
                    if (!surface_paint_parent_cell_key(node.key, parent_key) ||
                        !surface_paint_cell_child_at_depth(
                            node.key, node.key.level, logical_child)) {
                        failed_key = node.key;
                        return false;
                    }
                    node.parent_node_index =
                        find_node_index(candidate.nodes, parent_key, facet_begin, facet_end);
                    node.selector_child_index =
                        surface_paint_triangle_selector_child_index(
                            logical_child);
                    if (node.parent_node_index ==
                            kSurfacePaintCompatibilityInvalidIndex ||
                        node.selector_child_index ==
                            kSurfacePaintInvalidChildIndex) {
                        failed_key = node.key;
                        return false;
                    }
                }
                if (node.kind == SurfacePaintHierarchyNodeKind::Mixed) {
                    for (uint8_t child_idx = 0u;
                         child_idx <= node.selector_split_sides; ++child_idx) {
                        SurfacePaintCellKey child_key;
                        if (!surface_paint_child_cell_key(
                                node.key,
                                static_cast<SurfacePaintChild>(child_idx),
                                child_key)) {
                            failed_key = node.key;
                            return false;
                        }
                        node.child_node_indices[child_idx] =
                            find_node_index(candidate.nodes, child_key, facet_begin, facet_end);
                        if (node.child_node_indices[child_idx] ==
                            kSurfacePaintCompatibilityInvalidIndex) {
                            failed_key = child_key;
                            return false;
                        }
                    }
                }
                return true;
            };
        const auto atomic_min_index =
            [](std::atomic<size_t>& target, size_t value) {
                size_t current = target.load(std::memory_order_relaxed);
                while (value < current &&
                       !target.compare_exchange_weak(
                           current, value, std::memory_order_relaxed,
                           std::memory_order_relaxed)) {
                }
            };

        const auto link_start = std::chrono::steady_clock::now();
        std::atomic<size_t> first_invalid_node{candidate.nodes.size()};
        if (canonical_facet_range_verified) {
            // The private streamed caller partitions a validated immutable
            // snapshot only between complete facets. Level-order cursors
            // resolve each exact parent/child key once, without binary search.
            const auto resolve_facet = [&](size_t facet_begin, size_t facet_end) {
                const uint32_t facet = candidate.nodes[facet_begin].key.facet_id;
                std::array<size_t, kSurfacePaintMaxLevel + 1u> level_begin{};
                std::array<size_t, kSurfacePaintMaxLevel + 1u> level_end{};
                size_t cursor = facet_begin;
                for (uint16_t level = 0u; level <= kSurfacePaintMaxLevel; ++level) {
                    level_begin[level] = cursor;
                    while (cursor < facet_end && candidate.nodes[cursor].key.level == level)
                        ++cursor;
                    level_end[level] = cursor;
                }
                if (cursor != facet_end || level_end[0u] - level_begin[0u] != 1u ||
                    candidate.nodes[facet_begin].key != surface_paint_root_cell_key(facet))
                    return false;
                for (uint16_t level = 0u; level < kSurfacePaintMaxLevel; ++level) {
                    std::array<size_t, kSurfacePaintChildCount> widths{}, children{};
                    for (size_t parent = level_begin[level]; parent < level_end[level]; ++parent) {
                        const auto& node = candidate.nodes[parent];
                        if (node.kind == SurfacePaintHierarchyNodeKind::Mixed)
                            for (uint8_t child = 0; child <= node.selector_split_sides; ++child) ++widths[child];
                    }
                    size_t next = level_begin[level + 1];
                    for (uint8_t child = 0; child < children.size(); ++child) {
                        children[child] = next;
                        next += widths[child];
                    }
                    if (next != level_end[level + 1]) return false;
                    for (size_t parent = level_begin[level]; parent < level_end[level]; ++parent) {
                        auto& node = candidate.nodes[parent];
                        if (node.kind != SurfacePaintHierarchyNodeKind::Mixed) continue;
                        for (uint8_t child = 0u; child <= node.selector_split_sides; ++child) {
                            const size_t child_index = children[child]++;
                            auto& child_node = candidate.nodes[child_index];
                            SurfacePaintCellKey expected;
                            const auto logical_child = static_cast<SurfacePaintChild>(child);
                            const uint8_t selector_child = surface_paint_triangle_selector_child_index(logical_child);
                            if (!surface_paint_child_cell_key(node.key, logical_child, expected) ||
                                child_node.key != expected || selector_child == kSurfacePaintInvalidChildIndex)
                                return false;
                            node.child_node_indices[child] = static_cast<uint32_t>(child_index);
                            child_node.parent_node_index = static_cast<uint32_t>(parent);
                            child_node.selector_child_index = selector_child;
                        }
                    }
                }
                return true;
            };
            tbb::parallel_for(
                tbb::blocked_range<size_t>(0u, candidate.nodes.size(), kNodeBuildGrainSize),
                [&](const tbb::blocked_range<size_t>& range) {
                    size_t node = range.begin();
                    while (node < range.end()) {
                        // Only the task containing the root owns this complete
                        // facet, even when its children cross task boundaries.
                        if (candidate.nodes[node].key.level != 0u) { ++node; continue; }
                        const size_t facet_begin = node;
                        const uint32_t facet = candidate.nodes[node].key.facet_id;
                        while (node < candidate.nodes.size() && candidate.nodes[node].key.facet_id == facet)
                            ++node;
                        if (!resolve_facet(facet_begin, node))
                            atomic_min_index(first_invalid_node, facet_begin);
                    }
                });
        } else tbb::parallel_for(
            tbb::blocked_range<size_t>(0u, candidate.nodes.size(),
                                       kNodeBuildGrainSize),
            [&](const tbb::blocked_range<size_t>& range) {
                size_t facet_begin = range.begin(), facet_end = range.begin();
                for (size_t node_idx = range.begin(); node_idx < range.end(); ++node_idx) {
                    if (node_idx >= facet_end) {
                        const uint32_t facet = candidate.nodes[node_idx].key.facet_id;
                        // A task may start inside a facet. Resolve its full range
                        // once; every parent/child lookup then stays in that facet.
                        facet_begin = size_t(std::lower_bound(candidate.nodes.begin(),
                            candidate.nodes.begin() + node_idx, facet,
                            [](const auto& node, uint32_t id) { return node.key.facet_id < id; }) - candidate.nodes.begin());
                        facet_end = size_t(std::upper_bound(candidate.nodes.begin() + node_idx,
                            candidate.nodes.end(), facet,
                            [](uint32_t id, const auto& node) { return id < node.key.facet_id; }) - candidate.nodes.begin());
                    }
                    SurfacePaintCellKey failed_key;
                    if (!resolve_node_links(node_idx, facet_begin, facet_end, failed_key))
                        atomic_min_index(first_invalid_node, node_idx);
                }
            });
        report.node_link_resolve_us = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - link_start).count());
        const size_t failed_node =
            first_invalid_node.load(std::memory_order_relaxed);
        if (failed_node != candidate.nodes.size()) {
            SurfacePaintCellKey failed_key;
            if (canonical_facet_range_verified) failed_key = candidate.nodes[failed_node].key;
            else (void) resolve_node_links(failed_node, 0u, candidate.nodes.size(), failed_key);
            report.first_failed_key = failed_key;
            out_report = report;
            return fail(SurfacePaintCompatibilityResult::InvalidSnapshot,
                        out_report);
        }

        // All seed fields have now been copied into the canonical nodes and
        // every link has been resolved. Release this model-sized duplicate
        // before allocating leaf edges and seam staging.
        std::vector<NodeSeed>().swap(seeds);

        candidate.leaf_node_indices.reserve(static_cast<size_t>(leaf_count));
        for (size_t node_idx = 0u; node_idx < candidate.nodes.size();
             ++node_idx) {
            if (candidate.nodes[node_idx].kind !=
                SurfacePaintHierarchyNodeKind::Mixed)
                candidate.leaf_node_indices.emplace_back(
                    static_cast<uint32_t>(node_idx));
        }

        candidate.facets.reserve(static_cast<size_t>(materialized_facet_count));
        candidate.selector_nibbles.reserve(
            static_cast<size_t>(selector_nibble_count));
        for (uint32_t node_idx = 0u; node_idx < candidate.nodes.size();
             ++node_idx) {
            const SurfacePaintCompatibilityNode& root = candidate.nodes[node_idx];
            if (root.key.level != 0u)
                continue;
            SurfacePaintCompatibilityFacet facet;
            facet.facet_id = root.key.facet_id;
            facet.root_node_index = node_idx;
            facet.first_selector_nibble = candidate.selector_nibbles.size();
            facet.implicit_default = root.implicit_default;
            // Nodes use (facet, level, path) ordering, so one facet occupies a
            // contiguous range beginning at its root. Scanning only that range
            // keeps materialization O(node_count), including a non-Unpainted
            // default over a large source mesh.
            for (size_t facet_node_idx = node_idx;
                 facet_node_idx < candidate.nodes.size() &&
                 candidate.nodes[facet_node_idx].key.facet_id == facet.facet_id;
                 ++facet_node_idx) {
                const SurfacePaintCompatibilityNode& node =
                    candidate.nodes[facet_node_idx];
                facet.max_level = std::max(facet.max_level, node.key.level);
                if (node.kind == SurfacePaintHierarchyNodeKind::Uniform)
                    ++facet.leaf_count;
            }
            if (!append_selector_node(node_idx, candidate.nodes,
                                      candidate.selector_nibbles,
                                      candidate.used_state_mask)) {
                report.first_failed_key = root.key;
                out_report = report;
                return fail(SurfacePaintCompatibilityResult::InvalidSnapshot,
                            out_report);
            }
            facet.selector_nibble_count = candidate.selector_nibbles.size() -
                                          facet.first_selector_nibble;
            candidate.facets.emplace_back(facet);
        }
        if (candidate.selector_nibbles.size() != selector_nibble_count) {
            out_report = report;
            return fail(SurfacePaintCompatibilityResult::InvalidSnapshot,
                        out_report);
        }

        uint64_t largest_facet_leaves = 0u;
        for (const auto& facet : candidate.facets)
            largest_facet_leaves = std::max(largest_facet_leaves, facet.leaf_count);
        // Local line entries, segments and coverage, including two adjacent
        // source facets, are bounded by the largest materialized facet.
        const uint64_t peak_scratch_bytes = saturating_multiply(largest_facet_leaves, 512u);
        report.peak_scratch_bytes = peak_scratch_bytes;
        report.required = make_usage(materialized_facet_count, node_count,
            leaf_count, edge_count, 0u, selector_nibble_count, 0u, peak_scratch_bytes);
        if (!within_budget(report.required, budget)) {
            out_report = report;
            return fail(SurfacePaintCompatibilityResult::BudgetExceeded, out_report);
        }
        const auto admit_stitch = [&](bool seam) {
            report.required = make_usage(candidate.facets.size(), candidate.nodes.size(),
                candidate.leaf_node_indices.size(), candidate.leaf_edges.size(),
                candidate.internal_stitches.size() + candidate.facet_seams.size() + 1u,
                candidate.selector_nibbles.size(), candidate.facet_seams.size() + (seam ? 1u : 0u),
                peak_scratch_bytes);
            return within_budget(report.required, budget);
        };
        candidate.leaf_edges.resize(static_cast<size_t>(edge_count));
        std::atomic<size_t> first_invalid_triangle{
            candidate.leaf_node_indices.size()};
        std::atomic<size_t> first_nonconforming_leaf{
            candidate.leaf_node_indices.size()};
        tbb::parallel_for(
            tbb::blocked_range<size_t>(
                0u, candidate.leaf_node_indices.size(),
                kNodeBuildGrainSize),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t leaf_idx = range.begin();
                     leaf_idx < range.end(); ++leaf_idx) {
                    const uint32_t leaf_node_idx =
                        candidate.leaf_node_indices[leaf_idx];
                    const SurfacePaintCompatibilityNode& leaf =
                        candidate.nodes[leaf_node_idx];
                    SurfacePaintDyadicTriangle triangle;
                    if (!compatibility_leaf_triangle(candidate.nodes, leaf_node_idx, triangle)) {
                        atomic_min_index(first_invalid_triangle, leaf_idx);
                        continue;
                    }

                    bool leaf_valid = true;
                    for (uint8_t local_edge = 0u;
                         local_edge < 3u; ++local_edge) {
                        const SurfacePaintDyadicBarycentric& first =
                            triangle.vertices[local_edge];
                        const SurfacePaintDyadicBarycentric& second =
                            triangle.vertices[(local_edge + 1u) % 3u];
                        SurfacePaintCompatibilityLeafEdge edge;
                        edge.leaf_node_index = leaf_node_idx;
                        edge.local_edge = local_edge;
                        edge.level = leaf.key.level;
                        edge.first = {uint32_t(first.numerator[0]), uint32_t(first.numerator[1])};
                        edge.second = {uint32_t(second.numerator[0]), uint32_t(second.numerator[1])};
                        if (edge.first == edge.second) { leaf_valid = false; break; }
                        for (uint8_t axis = 0; axis < 3; ++axis)
                            if (!first.numerator[axis] && !second.numerator[axis])
                                edge.source_edge = (axis + 1) % 3;
                        candidate.leaf_edges[leaf_idx * 3u + local_edge] =
                            edge;
                    }
                    if (!leaf_valid)
                        atomic_min_index(first_nonconforming_leaf, leaf_idx);
                }
            });

        const size_t invalid_triangle =
            first_invalid_triangle.load(std::memory_order_relaxed);
        const size_t nonconforming_leaf =
            first_nonconforming_leaf.load(std::memory_order_relaxed);
        const size_t failed_leaf =
            std::min(invalid_triangle, nonconforming_leaf);
        if (failed_leaf != candidate.leaf_node_indices.size()) {
            report.first_failed_key = candidate.nodes[
                candidate.leaf_node_indices[failed_leaf]].key;
            out_report = report;
            return fail(
                failed_leaf == invalid_triangle ?
                    SurfacePaintCompatibilityResult::InvalidSnapshot :
                    SurfacePaintCompatibilityResult::
                        NonConformingLeafPartition,
                out_report);
        }

        // Every materialized source facet must expose an exact, gap-free
        // partition of each of its three root edges. These records are the
        // complete cross-facet hand-off: SurfacePaintTopology can map their
        // (level, interval_index) values to a neighbor without reconstructing
        // leaf geometry or using a floating-point tolerance.
        // Store source-boundary membership as one flat sorted index. The old
        // map<key, vector> allocated a tree node and a heap-backed vector for
        // every materialized facet edge, which dominated transient memory on
        // multi-million-facet plans.
        if (candidate.facets.size() >
            (std::numeric_limits<size_t>::max() - 1u) / 3u) {
            out_report = report;
            return fail(SurfacePaintCompatibilityResult::LegacyIndexOverflow,
                        out_report);
        }
        const size_t source_boundary_group_count = candidate.facets.size() * 3u;
        std::vector<uint32_t> source_boundary_edge_indices;
        const size_t source_boundary_edge_count = static_cast<size_t>(
            std::count_if(candidate.leaf_edges.begin(),
                          candidate.leaf_edges.end(),
                          [](const SurfacePaintCompatibilityLeafEdge& edge) {
                              return edge.source_edge != kSurfacePaintCompatibilityInvalidEdge;
                          }));
        // Reserve exactly once. Boundary subdivisions may produce more records
        // than the three-groups-per-facet lower bound, and geometric growth
        // would temporarily retain both large allocations near the peak.
        source_boundary_edge_indices.reserve(source_boundary_edge_count);
        for (uint32_t edge_idx = 0u; edge_idx < candidate.leaf_edges.size();
             ++edge_idx) {
            const SurfacePaintCompatibilityLeafEdge& edge =
                candidate.leaf_edges[edge_idx];
            if (edge.source_edge != kSurfacePaintCompatibilityInvalidEdge)
                source_boundary_edge_indices.emplace_back(edge_idx);
        }
        const auto source_boundary_key = [&](uint32_t edge_idx) {
            const SurfacePaintCompatibilityLeafEdge& edge =
                candidate.leaf_edges[edge_idx];
            return std::make_pair(
                candidate.nodes[edge.leaf_node_index].key.facet_id,
                edge.source_edge);
        };
        tbb::parallel_sort(
            source_boundary_edge_indices.begin(),
            source_boundary_edge_indices.end(),
            [&](uint32_t lhs, uint32_t rhs) {
                const auto lhs_key = source_boundary_key(lhs);
                const auto rhs_key = source_boundary_key(rhs);
                return lhs_key != rhs_key ? lhs_key < rhs_key : lhs < rhs;
            });

        std::vector<uint32_t> source_boundary_group_offsets(
            source_boundary_group_count + 1u, 0u);
        size_t boundary_cursor = 0u;
        for (size_t facet_idx = 0u; facet_idx < candidate.facets.size();
             ++facet_idx) {
            const SurfacePaintCompatibilityFacet& facet =
                candidate.facets[facet_idx];
            for (uint8_t source_edge = 0u; source_edge < 3u; ++source_edge) {
                const size_t group_index = facet_idx * 3u + source_edge;
                source_boundary_group_offsets[group_index] =
                    static_cast<uint32_t>(boundary_cursor);
                const auto expected_key =
                    std::make_pair(facet.facet_id, source_edge);
                const size_t group_begin = boundary_cursor;
                while (boundary_cursor <
                           source_boundary_edge_indices.size() &&
                       source_boundary_key(
                           source_boundary_edge_indices[boundary_cursor]) ==
                           expected_key)
                    ++boundary_cursor;
                if (group_begin == boundary_cursor) {
                    report.first_failed_key =
                        surface_paint_root_cell_key(facet.facet_id);
                    out_report = report;
                    return fail(
                        SurfacePaintCompatibilityResult::NonConformingLeafPartition,
                        out_report);
                }
                uint16_t common_level = 0u;
                for (size_t position = group_begin;
                     position < boundary_cursor; ++position) {
                    const uint32_t edge_idx =
                        source_boundary_edge_indices[position];
                    common_level = std::max(common_level,
                        candidate.leaf_edges[edge_idx].level);
                }
                if (boundary_cursor - group_begin == 1u) {
                    const SurfacePaintCompatibilityLeafEdge& edge =
                        candidate.leaf_edges[
                            source_boundary_edge_indices[group_begin]];
                    const auto [a, b] = edge_coordinates(edge);
                    if (std::min(a, b) != 0u || std::max(a, b) != (uint32_t{1} << edge.level)) {
                        report.first_failed_key =
                            surface_paint_root_cell_key(facet.facet_id);
                        out_report = report;
                        return fail(
                            SurfacePaintCompatibilityResult::
                                NonConformingLeafPartition,
                            out_report);
                    }
                    continue;
                }
                std::vector<std::pair<uint64_t, uint64_t>> intervals;
                intervals.reserve(boundary_cursor - group_begin);
                for (size_t position = group_begin;
                     position < boundary_cursor; ++position) {
                    const uint32_t edge_idx =
                        source_boundary_edge_indices[position];
                    const SurfacePaintCompatibilityLeafEdge& edge =
                        candidate.leaf_edges[edge_idx];
                    const uint16_t shift = static_cast<uint16_t>(
                        common_level - edge.level);
                    const auto [a, b] = edge_coordinates(edge);
                    intervals.emplace_back(uint64_t(std::min(a, b)) << shift, uint64_t(std::max(a, b)) << shift);
                }
                std::sort(intervals.begin(), intervals.end());
                uint64_t cursor = 0u;
                for (const auto& interval : intervals) {
                    if (interval.first != cursor ||
                        interval.second <= interval.first) {
                        report.first_failed_key =
                            surface_paint_root_cell_key(facet.facet_id);
                        out_report = report;
                        return fail(
                            SurfacePaintCompatibilityResult::NonConformingLeafPartition,
                            out_report);
                    }
                    cursor = interval.second;
                }
                if (cursor != (uint64_t{1u} << common_level)) {
                    report.first_failed_key =
                        surface_paint_root_cell_key(facet.facet_id);
                    out_report = report;
                    return fail(
                        SurfacePaintCompatibilityResult::NonConformingLeafPartition,
                        out_report);
                }
            }
        }
        source_boundary_group_offsets.back() =
            static_cast<uint32_t>(boundary_cursor);
        if (boundary_cursor != source_boundary_edge_indices.size()) {
            out_report = report;
            return fail(SurfacePaintCompatibilityResult::InvalidSnapshot,
                        out_report);
        }

        const auto materialized_facet_index = [&](uint32_t facet_id) {
            const auto found = std::lower_bound(
                candidate.facets.begin(), candidate.facets.end(), facet_id,
                [](const SurfacePaintCompatibilityFacet& facet,
                   uint32_t requested_facet_id) {
                    return facet.facet_id < requested_facet_id;
                });
            return found != candidate.facets.end() &&
                           found->facet_id == facet_id ?
                       static_cast<size_t>(found - candidate.facets.begin()) :
                       std::numeric_limits<size_t>::max();
        };
        const auto source_boundary_range =
            [&](uint32_t facet_id, uint8_t source_edge, size_t& out_begin,
                size_t& out_end) {
                const size_t facet_idx = materialized_facet_index(facet_id);
                if (facet_idx == std::numeric_limits<size_t>::max() ||
                    source_edge >= 3u)
                    return false;
                const size_t group_index = facet_idx * 3u + source_edge;
                out_begin = source_boundary_group_offsets[group_index];
                out_end = source_boundary_group_offsets[group_index + 1u];
                return out_begin < out_end;
            };

        // Cross-facet correspondence is evaluated only against the frozen
        // source topology. An omitted implicit-Unpainted facet contributes one
        // virtual level-zero interval, preserving legacy omission while still
        // making the authority seam contract complete.
        if (evaluate_seams) {
            struct BoundarySegment {
                uint32_t edge_index = kSurfacePaintCompatibilityInvalidIndex;
                uint16_t level = 0u;
                uint64_t interval_index = 0u;
                uint64_t start = 0u;
                uint64_t end = 0u;
            };
            auto boundary_segments = [&](uint32_t facet_id,
                                         uint8_t source_edge,
                                         uint16_t common_level,
                                         bool map_reverse) {
                std::vector<BoundarySegment> segments;
                size_t group_begin = 0u;
                size_t group_end = 0u;
                if (!source_boundary_range(facet_id, source_edge,
                                           group_begin, group_end)) {
                    const uint64_t denominator = uint64_t{1u} << common_level;
                    segments.push_back({kSurfacePaintCompatibilityInvalidIndex,
                                        0u, 0u, 0u, denominator});
                    return segments;
                }
                segments.reserve(group_end - group_begin);
                const uint64_t denominator = uint64_t{1u} << common_level;
                for (size_t position = group_begin; position < group_end;
                     ++position) {
                    const uint32_t edge_index =
                        source_boundary_edge_indices[position];
                    const SurfacePaintCompatibilityLeafEdge& edge =
                        candidate.leaf_edges[edge_index];
                    const uint16_t shift = static_cast<uint16_t>(
                        common_level - edge.level);
                    const auto [a, b] = edge_coordinates(edge);
                    uint64_t start = uint64_t(std::min(a, b)) << shift;
                    uint64_t end = uint64_t(std::max(a, b)) << shift;
                    if (map_reverse) {
                        const uint64_t mapped_start = denominator - end;
                        end = denominator - start;
                        start = mapped_start;
                    }
                    segments.push_back({edge_index, edge.level,
                                        std::min(a, b), start, end});
                }
                std::sort(segments.begin(), segments.end(),
                    [](const BoundarySegment& lhs, const BoundarySegment& rhs) {
                        return std::tie(lhs.start, lhs.end, lhs.edge_index) <
                               std::tie(rhs.start, rhs.end, rhs.edge_index);
                    });
                return segments;
            };

            // Only adjacencies of materialized facets can create seam
            // obligations. canonical_topology is indexed by facet_id * 3 +
            // source_edge. Iterating the compact offset table preserves the
            // previous lexicographic order without a map node per edge group.
            for (size_t group_index = 0u;
                 group_index < source_boundary_group_count; ++group_index) {
                const uint32_t materialized_facet_id =
                    candidate.facets[group_index / 3u].facet_id;
                const uint8_t materialized_source_edge =
                    static_cast<uint8_t>(group_index % 3u);
                SurfacePaintCompatibilityFacetAdjacency adjacency =
                    canonical_topology[
                        static_cast<size_t>(materialized_facet_id) * 3u +
                        materialized_source_edge];
                if (adjacency.neighbor_facet_id ==
                    kSurfacePaintCompatibilityInvalidIndex)
                    continue;
                const bool neighbor_materialized =
                    materialized_facet_index(adjacency.neighbor_facet_id) !=
                    std::numeric_limits<size_t>::max();
                if (neighbor_materialized &&
                    std::tie(adjacency.facet_id, adjacency.source_edge) >
                    std::tie(adjacency.neighbor_facet_id,
                             adjacency.neighbor_source_edge))
                    continue;
                if (!neighbor_materialized &&
                    std::tie(adjacency.facet_id, adjacency.source_edge) >
                    std::tie(adjacency.neighbor_facet_id,
                             adjacency.neighbor_source_edge)) {
                    // The full-mesh scan would have evaluated this pair from
                    // the omitted neighbor's side. Reconstruct that orientation
                    // so the seam keeps first_* as the smaller side.
                    // reverse_interval is symmetric and stays unchanged.
                    const uint32_t original_facet_id = adjacency.facet_id;
                    const uint8_t original_source_edge =
                        adjacency.source_edge;
                    adjacency.facet_id = adjacency.neighbor_facet_id;
                    adjacency.source_edge =
                        adjacency.neighbor_source_edge;
                    adjacency.neighbor_facet_id = original_facet_id;
                    adjacency.neighbor_source_edge = original_source_edge;
                }

                uint16_t common_level = 0u;
                size_t first_begin = 0u;
                size_t first_end = 0u;
                const bool first_materialized = source_boundary_range(
                    adjacency.facet_id, adjacency.source_edge,
                    first_begin, first_end);
                if (first_materialized) {
                    for (size_t position = first_begin; position < first_end;
                         ++position) {
                        const uint32_t edge_index =
                            source_boundary_edge_indices[position];
                        common_level = std::max(
                            common_level,
                            candidate.leaf_edges[edge_index].level);
                    }
                }
                size_t second_begin = 0u;
                size_t second_end = 0u;
                const bool second_materialized = source_boundary_range(
                    adjacency.neighbor_facet_id,
                    adjacency.neighbor_source_edge,
                    second_begin, second_end);
                // Two omitted implicit-Unpainted facets need no compatibility
                // record. Skipping this virtual/virtual pair keeps the plan
                // proportional to the materialized hierarchy rather than the
                // full source topology.
                if (!first_materialized && !second_materialized)
                    continue;
                if (second_materialized) {
                    for (size_t position = second_begin;
                         position < second_end; ++position) {
                        const uint32_t edge_index =
                            source_boundary_edge_indices[position];
                        common_level = std::max(
                            common_level,
                            candidate.leaf_edges[edge_index].level);
                    }
                }
                if (common_level >= 64u) {
                    report.first_failed_key =
                        surface_paint_root_cell_key(adjacency.facet_id);
                    out_report = report;
                    return fail(
                        SurfacePaintCompatibilityResult::NonConformingFacetSeam,
                        out_report);
                }

                std::vector<BoundarySegment> first_segments =
                    boundary_segments(adjacency.facet_id,
                                      adjacency.source_edge, common_level,
                                      false);
                std::vector<BoundarySegment> second_segments =
                    boundary_segments(adjacency.neighbor_facet_id,
                                      adjacency.neighbor_source_edge,
                                      common_level,
                                      adjacency.reverse_interval);
                std::vector<uint64_t> first_covered(first_segments.size(), 0u);
                std::vector<uint64_t> second_covered(second_segments.size(), 0u);
                for (size_t first_idx = 0u;
                     first_idx < first_segments.size(); ++first_idx) {
                    for (size_t second_idx = 0u;
                         second_idx < second_segments.size(); ++second_idx) {
                        const uint64_t overlap_begin = std::max(
                            first_segments[first_idx].start,
                            second_segments[second_idx].start);
                        const uint64_t overlap_end = std::min(
                            first_segments[first_idx].end,
                            second_segments[second_idx].end);
                        if (overlap_begin >= overlap_end)
                            continue;
                        const uint16_t first_level =
                            first_segments[first_idx].level;
                        const uint16_t second_level =
                            second_segments[second_idx].level;
                        // Exact integer overlap at common_level supports any
                        // dyadic coarse/fine ratio. TriangleSelector's strict
                        // consumer triangulates the resulting T-junctions.
                        if (!admit_stitch(true)) {
                            out_report = report;
                            return fail(
                                SurfacePaintCompatibilityResult::BudgetExceeded,
                                out_report);
                        }
                        const uint64_t overlap = overlap_end - overlap_begin;
                        first_covered[first_idx] = saturating_add(
                            first_covered[first_idx], overlap);
                        second_covered[second_idx] = saturating_add(
                            second_covered[second_idx], overlap);
                        reserve_stitch_append(candidate.facet_seams);
                        candidate.facet_seams.push_back({
                            first_segments[first_idx].edge_index,
                            second_segments[second_idx].edge_index,
                            adjacency.facet_id,
                            adjacency.neighbor_facet_id,
                            adjacency.source_edge,
                            adjacency.neighbor_source_edge,
                            first_level,
                            second_level,
                            common_level,
                            overlap_begin,
                            overlap_end,
                            adjacency.reverse_interval});
                    }
                }
                for (size_t idx = 0u; idx < first_segments.size(); ++idx) {
                    if (first_covered[idx] !=
                        first_segments[idx].end - first_segments[idx].start) {
                        report.first_failed_key = surface_paint_root_cell_key(
                            adjacency.facet_id);
                        report.first_failed_edge_index =
                            first_segments[idx].edge_index;
                        out_report = report;
                        return fail(
                            SurfacePaintCompatibilityResult::NonConformingFacetSeam,
                            out_report);
                    }
                }
                for (size_t idx = 0u; idx < second_segments.size(); ++idx) {
                    if (second_covered[idx] !=
                        second_segments[idx].end - second_segments[idx].start) {
                        report.first_failed_key = surface_paint_root_cell_key(
                            adjacency.neighbor_facet_id);
                        report.first_failed_edge_index =
                            second_segments[idx].edge_index;
                        out_report = report;
                        return fail(
                            SurfacePaintCompatibilityResult::NonConformingFacetSeam,
                            out_report);
                    }
                }
            }
            tbb::parallel_sort(candidate.facet_seams.begin(),
                      candidate.facet_seams.end(),
                [](const SurfacePaintCompatibilityFacetSeam& lhs,
                   const SurfacePaintCompatibilityFacetSeam& rhs) {
                    return std::tie(lhs.first_facet_id, lhs.first_source_edge,
                                    lhs.second_facet_id, lhs.second_source_edge,
                                    lhs.interval_begin, lhs.interval_end,
                                    lhs.first_level, lhs.second_level,
                                    lhs.first_leaf_edge_index,
                                    lhs.second_leaf_edge_index) <
                           std::tie(rhs.first_facet_id, rhs.first_source_edge,
                                    rhs.second_facet_id, rhs.second_source_edge,
                                    rhs.interval_begin, rhs.interval_end,
                                    rhs.first_level, rhs.second_level,
                                    rhs.first_leaf_edge_index,
                                    rhs.second_leaf_edge_index);
                });
        }

        // Boundary lookup is complete. These compact staging arrays are not
        // part of the immutable plan; release them before internal-edge work.
        std::vector<uint32_t>().swap(source_boundary_edge_indices);
        std::vector<uint32_t>().swap(source_boundary_group_offsets);

        // Internal line identity never crosses a source facet. Process one
        // facet at a time instead of sorting a model-wide vector containing
        // every interior leaf edge. This preserves the canonical
        // (facet, line-key, edge-index) order while bounding staging memory by
        // the most subdivided single facet rather than the whole model.
        struct Segment {
            uint32_t edge_index = 0u;
            uint64_t start = 0u;
            uint64_t end = 0u;
            uint64_t length = 0u;
            uint16_t level = 0u;
            bool direction_forward = false;
        };

        std::vector<std::pair<LineGroupKey, uint32_t>> line_group_entries;
        size_t leaf_cursor = 0u;
        for (const SurfacePaintCompatibilityFacet& facet : candidate.facets) {
            const size_t facet_leaf_begin = leaf_cursor;
            while (leaf_cursor < candidate.leaf_node_indices.size() &&
                   candidate.nodes[candidate.leaf_node_indices[leaf_cursor]]
                           .key.facet_id == facet.facet_id)
                ++leaf_cursor;
            const size_t facet_leaf_count = leaf_cursor - facet_leaf_begin;
            if (facet_leaf_count != facet.leaf_count ||
                facet_leaf_count >
                    std::numeric_limits<size_t>::max() / 3u) {
                report.first_failed_key =
                    surface_paint_root_cell_key(facet.facet_id);
                out_report = report;
                return fail(SurfacePaintCompatibilityResult::InvalidSnapshot,
                            out_report);
            }

            line_group_entries.clear();
            const size_t facet_edge_count = facet_leaf_count * 3u;
            if (line_group_entries.capacity() < facet_edge_count)
                line_group_entries.reserve(facet_edge_count);
            for (size_t leaf_position = facet_leaf_begin;
                 leaf_position < leaf_cursor; ++leaf_position) {
                const uint32_t leaf_node_index =
                    candidate.leaf_node_indices[leaf_position];
                for (uint8_t local_edge = 0u; local_edge < 3u; ++local_edge) {
                    const uint32_t edge_idx = static_cast<uint32_t>(
                        leaf_position * 3u + local_edge);
                    const SurfacePaintCompatibilityLeafEdge& edge =
                        candidate.leaf_edges[edge_idx];
                    if (edge.leaf_node_index != leaf_node_index ||
                        edge.local_edge != local_edge) {
                        report.first_failed_key =
                            candidate.nodes[leaf_node_index].key;
                        report.first_failed_edge_index = edge_idx;
                        out_report = report;
                        return fail(
                            SurfacePaintCompatibilityResult::InvalidSnapshot,
                            out_report);
                    }
                    if (edge.source_edge == kSurfacePaintCompatibilityInvalidEdge)
                        line_group_entries.emplace_back(
                            line_group_key(edge), edge_idx);
                }
            }
            if (line_group_entries.size() > 4096u) {
                tbb::parallel_sort(line_group_entries.begin(),
                    line_group_entries.end(),
                    [](const std::pair<LineGroupKey, uint32_t>& lhs,
                       const std::pair<LineGroupKey, uint32_t>& rhs) {
                        return lhs.first != rhs.first ? lhs.first < rhs.first :
                                                        lhs.second < rhs.second;
                    });
            } else if (line_group_entries.size() > 1u) {
                std::sort(line_group_entries.begin(),
                    line_group_entries.end(),
                    [](const std::pair<LineGroupKey, uint32_t>& lhs,
                       const std::pair<LineGroupKey, uint32_t>& rhs) {
                        return lhs.first != rhs.first ? lhs.first < rhs.first :
                                                        lhs.second < rhs.second;
                    });
            }

            for (size_t group_begin = 0u;
                 group_begin < line_group_entries.size();) {
                const LineGroupKey& group_key =
                    line_group_entries[group_begin].first;
                size_t group_end = group_begin + 1u;
                while (group_end < line_group_entries.size() &&
                       line_group_entries[group_end].first == group_key)
                    ++group_end;
                const auto group_edge_index =
                    [&](size_t position) -> uint32_t {
                        return line_group_entries[position].second;
                    };

                uint16_t common_level = 0u;
                for (size_t position = group_begin; position < group_end;
                     ++position)
                    common_level = std::max(
                        common_level,
                        candidate.leaf_edges[
                            group_edge_index(position)].level);

                std::vector<Segment> segments;
                segments.reserve(group_end - group_begin);
                for (size_t position = group_begin; position < group_end;
                     ++position) {
                    const SurfacePaintCompatibilityLeafEdge& edge =
                        candidate.leaf_edges[group_edge_index(position)];
                    const uint16_t shift = static_cast<uint16_t>(
                        common_level - edge.level);
                    const auto [a, b] = edge_coordinates(edge);
                    const uint64_t start = uint64_t(std::min(a, b)) << shift;
                    const uint64_t end = uint64_t(std::max(a, b)) << shift;
                    segments.push_back({group_edge_index(position), start, end,
                                        end - start, edge.level,
                                        a < b});
                }
                std::sort(segments.begin(), segments.end(),
                    [](const Segment& lhs, const Segment& rhs) {
                        return std::tie(lhs.start, lhs.end, lhs.edge_index) <
                               std::tie(rhs.start, rhs.end, rhs.edge_index);
                    });
                std::vector<uint64_t> covered(segments.size(), 0u);
                for (size_t first_idx = 0u; first_idx < segments.size();
                     ++first_idx) {
                    for (size_t second_idx = first_idx + 1u;
                         second_idx < segments.size() &&
                         segments[second_idx].start < segments[first_idx].end;
                         ++second_idx) {
                        const uint64_t overlap_start = std::max(
                            segments[first_idx].start,
                            segments[second_idx].start);
                        const uint64_t overlap_end = std::min(
                            segments[first_idx].end,
                            segments[second_idx].end);
                        if (overlap_start >= overlap_end)
                            continue;
                        if (segments[first_idx].direction_forward ==
                            segments[second_idx].direction_forward) {
                            report.first_failed_edge_index =
                                segments[first_idx].edge_index;
                            out_report = report;
                            return fail(
                                SurfacePaintCompatibilityResult::
                                    NonConformingLeafPartition,
                                out_report);
                        }
                        const uint64_t overlap = overlap_end - overlap_start;
                        covered[first_idx] = saturating_add(
                            covered[first_idx], overlap);
                        covered[second_idx] = saturating_add(
                            covered[second_idx], overlap);
                        if (segments[first_idx].length !=
                            segments[second_idx].length) {
                            const Segment& coarse =
                                segments[first_idx].length >
                                        segments[second_idx].length ?
                                    segments[first_idx] : segments[second_idx];
                            const Segment& fine =
                                segments[first_idx].length >
                                        segments[second_idx].length ?
                                    segments[second_idx] : segments[first_idx];
                            if (!admit_stitch(false)) {
                                out_report = report;
                                return fail(
                                    SurfacePaintCompatibilityResult::
                                        BudgetExceeded,
                                    out_report);
                            }
                            reserve_stitch_append(candidate.internal_stitches);
                            candidate.internal_stitches.push_back(
                                {coarse.edge_index, fine.edge_index});
                        }
                    }
                }
                for (size_t segment_idx = 0u;
                     segment_idx < segments.size(); ++segment_idx) {
                    if (covered[segment_idx] !=
                        segments[segment_idx].length) {
                        report.first_failed_edge_index =
                            segments[segment_idx].edge_index;
                        out_report = report;
                        return fail(
                            SurfacePaintCompatibilityResult::
                                NonConformingLeafPartition,
                            out_report);
                    }
                }
                group_begin = group_end;
            }
        }
        if (leaf_cursor != candidate.leaf_node_indices.size()) {
            out_report = report;
            return fail(SurfacePaintCompatibilityResult::InvalidSnapshot,
                        out_report);
        }
        std::vector<std::pair<LineGroupKey, uint32_t>>().swap(
            line_group_entries);
        tbb::parallel_sort(candidate.internal_stitches.begin(),
                  candidate.internal_stitches.end(),
            [](const SurfacePaintCompatibilityStitchPair& lhs,
               const SurfacePaintCompatibilityStitchPair& rhs) {
                return std::tie(lhs.coarse_edge_index, lhs.fine_edge_index) <
                       std::tie(rhs.coarse_edge_index, rhs.fine_edge_index);
            });
        candidate.internal_stitches.erase(
            std::unique(candidate.internal_stitches.begin(),
                        candidate.internal_stitches.end()),
            candidate.internal_stitches.end());

        candidate.memory_usage = make_usage(
            candidate.facets.size(), candidate.nodes.size(),
            candidate.leaf_node_indices.size(), candidate.leaf_edges.size(),
            candidate.internal_stitches.size() + candidate.facet_seams.size(),
            candidate.selector_nibbles.size(), candidate.facet_seams.size(),
            peak_scratch_bytes);
        // Deduplication does not release vector capacity or erase a previous
        // construction peak. Preserve its admitted high-water byte requirement.
        candidate.memory_usage.total_accounted_bytes = std::max(
            candidate.memory_usage.total_accounted_bytes, report.required.total_accounted_bytes);
        report.required = candidate.memory_usage;
        if (!within_budget(candidate.memory_usage, budget)) {
            out_report = report;
            return fail(SurfacePaintCompatibilityResult::BudgetExceeded,
                        out_report);
        }

        candidate.plan_hash = surface_paint_compatibility_plan_hash(candidate);
        report.expected_plan_hash = candidate.plan_hash;
        report.actual_plan_hash = candidate.plan_hash;
        report.result = SurfacePaintCompatibilityResult::Success;
        out_plan = std::move(candidate);
        out_report = report;
        return SurfacePaintCompatibilityResult::Success;
    } catch (const std::bad_alloc&) {
        out_report = report;
        return fail(SurfacePaintCompatibilityResult::BudgetExceeded, out_report);
    }
}

SurfacePaintCompatibilityResult surface_paint_build_canonical_compatibility_topology(
    const SurfacePaintCompatibilityTopology& topology,
    SurfacePaintCanonicalCompatibilityTopology& out_canonical,
    SurfacePaintCompatibilityBuildReport& out_report)
{
    SurfacePaintCompatibilityBuildReport report;
    SurfacePaintCanonicalCompatibilityTopology candidate;
    candidate.facet_count = topology.facet_count;
    const SurfacePaintCompatibilityResult topology_result =
        canonicalize_topology(topology, candidate.canonical,
                              candidate.hash, report);
    if (topology_result != SurfacePaintCompatibilityResult::Success) {
        out_report = report;
        return topology_result;
    }
    out_canonical = std::move(candidate);
    return SurfacePaintCompatibilityResult::Success;
}

SurfacePaintCompatibilityResult surface_paint_build_compatibility_materialization(
    const SurfacePaintHierarchySnapshot& snapshot,
    uint32_t facet_count,
    const SurfacePaintCompatibilityBudget& budget,
    SurfacePaintCompatibilityMaterializationPlan& out_plan,
    SurfacePaintCompatibilityBuildReport& out_report)
{
    return build_compatibility_materialization_impl(
        snapshot, facet_count, {}, 0u, false, budget, out_plan, out_report);
}

SurfacePaintCompatibilityResult surface_paint_build_compatibility_materialization(
    const SurfacePaintHierarchySnapshot& snapshot,
    const SurfacePaintCompatibilityTopology& topology,
    const SurfacePaintCompatibilityBudget& budget,
    SurfacePaintCompatibilityMaterializationPlan& out_plan,
    SurfacePaintCompatibilityBuildReport& out_report)
{
    SurfacePaintCompatibilityBuildReport report;
    SurfacePaintCanonicalCompatibilityTopology canonical;
    const SurfacePaintCompatibilityResult topology_result =
        surface_paint_build_canonical_compatibility_topology(
            topology, canonical, report);
    if (topology_result != SurfacePaintCompatibilityResult::Success) {
        out_report = report;
        return topology_result;
    }
    return build_compatibility_materialization_impl(
        snapshot, canonical.facet_count, canonical.canonical, canonical.hash,
        true, budget, out_plan, out_report);
}

SurfacePaintCompatibilityResult surface_paint_build_compatibility_materialization(
    const SurfacePaintHierarchySnapshot& snapshot,
    const SurfacePaintCanonicalCompatibilityTopology& canonical_topology,
    const SurfacePaintCompatibilityBudget& budget,
    SurfacePaintCompatibilityMaterializationPlan& out_plan,
    SurfacePaintCompatibilityBuildReport& out_report)
{
    if (canonical_topology.canonical.size() !=
        static_cast<size_t>(canonical_topology.facet_count) * 3u) {
        SurfacePaintCompatibilityBuildReport report;
        out_report = report;
        return fail(SurfacePaintCompatibilityResult::InvalidTopology,
                    out_report);
    }
    return build_compatibility_materialization_impl(
        snapshot, canonical_topology.facet_count, canonical_topology.canonical,
        canonical_topology.hash, true, budget, out_plan, out_report);
}

#include "SurfacePaintCompatibilityFragmentCache.ipp"
#include "SurfacePaintCompatibilityStream.ipp"
#include "SurfacePaintCompatibilityEncoded.ipp"

SurfacePaintCompatibilityResult surface_paint_validate_compatibility_materialization(
    const SurfacePaintHierarchySnapshot& snapshot,
    uint32_t facet_count,
    const SurfacePaintCompatibilityMaterializationPlan& plan,
    SurfacePaintCompatibilityBuildReport& out_report)
{
    SurfacePaintCompatibilityMaterializationPlan expected;
    SurfacePaintCompatibilityBuildReport report;
    const SurfacePaintCompatibilityResult build_result =
        surface_paint_build_compatibility_materialization(
            snapshot, facet_count, SurfacePaintCompatibilityBudget::unlimited(),
            expected, report);
    if (build_result != SurfacePaintCompatibilityResult::Success) {
        out_report = report;
        return build_result;
    }
    report.expected_plan_hash = expected.plan_hash;
    report.actual_plan_hash = surface_paint_compatibility_plan_hash(plan);
    if (plan.plan_hash != report.actual_plan_hash || plan != expected) {
        out_report = report;
        return fail(SurfacePaintCompatibilityResult::PlanMismatch, out_report);
    }
    report.result = SurfacePaintCompatibilityResult::Success;
    out_report = report;
    return SurfacePaintCompatibilityResult::Success;
}

SurfacePaintCompatibilityResult surface_paint_validate_compatibility_materialization(
    const SurfacePaintHierarchySnapshot& snapshot,
    const SurfacePaintCompatibilityTopology& topology,
    const SurfacePaintCompatibilityMaterializationPlan& plan,
    SurfacePaintCompatibilityBuildReport& out_report)
{
    if (plan.plan_version == kSurfacePaintCompatibilityStreamPlanVersion ||
        plan.plan_version == kSurfacePaintCompatibilityRootFragmentPlanVersion ||
        plan.plan_version == kSurfacePaintCompatibilityHybridPlanVersion) {
        SurfacePaintCanonicalCompatibilityTopology canonical;
        const auto result = surface_paint_build_canonical_compatibility_topology(topology, canonical, out_report);
        if (result != SurfacePaintCompatibilityResult::Success) return result;
        return surface_paint_validate_compatibility_materialization(snapshot, canonical, plan, out_report);
    }
    SurfacePaintCompatibilityMaterializationPlan expected;
    SurfacePaintCompatibilityBuildReport report;
    const SurfacePaintCompatibilityResult build_result =
        surface_paint_build_compatibility_materialization(
            snapshot, topology, SurfacePaintCompatibilityBudget::unlimited(),
            expected, report);
    if (build_result != SurfacePaintCompatibilityResult::Success) {
        out_report = report;
        return build_result;
    }
    report.expected_plan_hash = expected.plan_hash;
    report.actual_plan_hash = surface_paint_compatibility_plan_hash(plan);
    if (plan.plan_hash != report.actual_plan_hash || plan != expected) {
        out_report = report;
        return fail(SurfacePaintCompatibilityResult::PlanMismatch, out_report);
    }
    report.result = SurfacePaintCompatibilityResult::Success;
    out_report = report;
    return SurfacePaintCompatibilityResult::Success;
}

SurfacePaintCompatibilityResult surface_paint_validate_compatibility_materialization(
    const SurfacePaintHierarchySnapshot& snapshot,
    const SurfacePaintCanonicalCompatibilityTopology& canonical_topology,
    const SurfacePaintCompatibilityMaterializationPlan& plan,
    SurfacePaintCompatibilityBuildReport& out_report)
{
    SurfacePaintCompatibilityMaterializationPlan expected;
    SurfacePaintCompatibilityBuildReport report;
    const SurfacePaintCompatibilityResult build_result =
        plan.plan_version == kSurfacePaintCompatibilityHybridPlanVersion ?
        build_streamed_compatibility_materialization_impl(snapshot, canonical_topology,
            SurfacePaintCompatibilityBudget::unlimited(), expected, report, nullptr, 4u, nullptr, nullptr, nullptr, true, true) :
        plan.plan_version == kSurfacePaintCompatibilityRootFragmentPlanVersion ?
        build_streamed_compatibility_materialization_impl(snapshot, canonical_topology,
            SurfacePaintCompatibilityBudget::unlimited(), expected, report, nullptr, 4u, nullptr, nullptr, nullptr, true) :
        plan.plan_version == kSurfacePaintCompatibilityStreamPlanVersion ?
        surface_paint_build_streamed_compatibility_materialization(
            snapshot, canonical_topology, SurfacePaintCompatibilityBudget::unlimited(), expected, report) :
        surface_paint_build_compatibility_materialization(
            snapshot, canonical_topology,
            SurfacePaintCompatibilityBudget::unlimited(), expected, report);
    if (build_result != SurfacePaintCompatibilityResult::Success) {
        out_report = report;
        return build_result;
    }
    report.expected_plan_hash = expected.plan_hash;
    report.actual_plan_hash = surface_paint_compatibility_plan_hash(plan);
    if (plan.plan_hash != report.actual_plan_hash || plan != expected) {
        out_report = report;
        return fail(SurfacePaintCompatibilityResult::PlanMismatch, out_report);
    }
    report.result = SurfacePaintCompatibilityResult::Success;
    out_report = report;
    return SurfacePaintCompatibilityResult::Success;
}

static SurfacePaintCompatibilityResult
materialize_validated_triangle_splitting_data(
    const SurfacePaintCompatibilityMaterializationPlan& plan,
    TriangleSelector::TriangleSplittingData& out_data,
    SurfacePaintCompatibilityBuildReport& out_report)
{
    SurfacePaintCompatibilityBuildReport report;
    try {
        TriangleSelector::TriangleSplittingData candidate;
        candidate.triangles_to_split.clear();
        candidate.bitstream.clear();
        candidate.reset_used_states();
        candidate.triangles_to_split.reserve(plan.facets.size());
        candidate.bitstream.reserve(plan.selector_nibbles.size() * 4u);

        uint64_t expected_first_nibble = 0u;
        for (const SurfacePaintCompatibilityFacet& facet : plan.facets) {
            if (facet.facet_id > static_cast<uint32_t>(INT_MAX) ||
                facet.first_selector_nibble != expected_first_nibble ||
                facet.first_selector_nibble >
                    static_cast<uint64_t>(INT_MAX / 4) ||
                facet.selector_nibble_count > plan.selector_nibbles.size() -
                    facet.first_selector_nibble) {
                report.first_failed_key =
                    surface_paint_root_cell_key(facet.facet_id);
                out_report = report;
                return fail(SurfacePaintCompatibilityResult::PlanMismatch,
                            out_report);
            }
            candidate.triangles_to_split.emplace_back(
                static_cast<int>(facet.facet_id),
                static_cast<int>(facet.first_selector_nibble * 4u));
            expected_first_nibble += facet.selector_nibble_count;
        }
        if (expected_first_nibble != plan.selector_nibbles.size()) {
            out_report = report;
            return fail(SurfacePaintCompatibilityResult::PlanMismatch,
                        out_report);
        }

        for (uint8_t nibble : plan.selector_nibbles) {
            if (nibble > 0x0fu) {
                out_report = report;
                return fail(SurfacePaintCompatibilityResult::PlanMismatch,
                            out_report);
            }
            for (uint8_t bit = 0u; bit < 4u; ++bit)
                candidate.bitstream.emplace_back(
                    (nibble & static_cast<uint8_t>(1u << bit)) != 0u);
        }
        for (size_t state = 0u; state < candidate.used_states.size(); ++state) {
            candidate.used_states[state] = surface_paint_state_code_is_valid(state) &&
                (plan.used_state_mask[state / 32u] & (uint32_t{1u} << (state % 32u))) != 0u;
        }

        out_data = std::move(candidate);
        report.result = SurfacePaintCompatibilityResult::Success;
        out_report = report;
        return SurfacePaintCompatibilityResult::Success;
    } catch (const std::bad_alloc&) {
        out_report = report;
        return fail(SurfacePaintCompatibilityResult::BudgetExceeded,
                    out_report);
    }
}

SurfacePaintCompatibilityResult
surface_paint_materialize_triangle_splitting_data_verified(
    const SurfacePaintCompatibilityMaterializationPlan& plan,
    TriangleSelector::TriangleSplittingData& out_data,
    SurfacePaintCompatibilityBuildReport& out_report)
{
    return materialize_validated_triangle_splitting_data(
        plan, out_data, out_report);
}

SurfacePaintCompatibilityResult
surface_paint_materialize_triangle_splitting_data(
    const SurfacePaintHierarchySnapshot& snapshot,
    uint32_t facet_count,
    const SurfacePaintCompatibilityMaterializationPlan& plan,
    TriangleSelector::TriangleSplittingData& out_data,
    SurfacePaintCompatibilityBuildReport& out_report)
{
    SurfacePaintCompatibilityBuildReport report;
    const SurfacePaintCompatibilityResult validation_result =
        surface_paint_validate_compatibility_materialization(
            snapshot, facet_count, plan, report);
    if (validation_result != SurfacePaintCompatibilityResult::Success) {
        out_report = report;
        return validation_result;
    }
    return materialize_validated_triangle_splitting_data(
        plan, out_data, out_report);
}

SurfacePaintCompatibilityResult
surface_paint_materialize_triangle_splitting_data(
    const SurfacePaintHierarchySnapshot& snapshot,
    const SurfacePaintCompatibilityTopology& topology,
    const SurfacePaintCompatibilityMaterializationPlan& plan,
    TriangleSelector::TriangleSplittingData& out_data,
    SurfacePaintCompatibilityBuildReport& out_report)
{
    SurfacePaintCompatibilityBuildReport report;
    const SurfacePaintCompatibilityResult validation_result =
        surface_paint_validate_compatibility_materialization(
            snapshot, topology, plan, report);
    if (validation_result != SurfacePaintCompatibilityResult::Success) {
        out_report = report;
        return validation_result;
    }
    return materialize_validated_triangle_splitting_data(
        plan, out_data, out_report);
}

static SurfacePaintCompatibilityResult make_compatibility_barrier_token_impl(
    const SurfacePaintCompatibilityBarrierRequest& request,
    const SurfacePaintCompatibilityMaterializationPlan& plan,
    uint64_t actual_plan_hash,
    SurfacePaintCompatibilityBarrierToken& out_token)
{
    if (request.volume_id == std::numeric_limits<uint64_t>::max() ||
        (plan.plan_version != kSurfacePaintCompatibilityPlanVersion &&
         plan.plan_version != kSurfacePaintCompatibilityStreamPlanVersion &&
         plan.plan_version != kSurfacePaintCompatibilityRootFragmentPlanVersion &&
         plan.plan_version != kSurfacePaintCompatibilityHybridPlanVersion) ||
        plan.child_permutation_version !=
            kSurfacePaintTriangleSelectorPermutationVersion)
        return SurfacePaintCompatibilityResult::InvalidInput;
    if (request.has_pending_work)
        return SurfacePaintCompatibilityResult::PendingWork;
    if (!request.committed_snapshot_published)
        return SurfacePaintCompatibilityResult::UnpublishedSnapshot;
    if (request.expected_hierarchy_hash != plan.source_hierarchy_hash)
        return SurfacePaintCompatibilityResult::HierarchyHashMismatch;
    if (actual_plan_hash != plan.plan_hash)
        return SurfacePaintCompatibilityResult::PlanMismatch;
    if ((plan.plan_version == kSurfacePaintCompatibilityStreamPlanVersion ||
         plan.plan_version == kSurfacePaintCompatibilityRootFragmentPlanVersion ||
        plan.plan_version == kSurfacePaintCompatibilityHybridPlanVersion) &&
        (plan.streamed_proof_hash == 0u || !plan.nodes.empty() || !plan.leaf_node_indices.empty() ||
         !plan.leaf_edges.empty() || !plan.internal_stitches.empty() || !plan.facet_seams.empty() ||
         plan.memory_usage.accounting_version !=
            (plan.plan_version == kSurfacePaintCompatibilityHybridPlanVersion ? 7u :
             plan.plan_version == kSurfacePaintCompatibilityRootFragmentPlanVersion ? 6u : 5u)))
        return SurfacePaintCompatibilityResult::PlanMismatch;

    SurfacePaintCompatibilityBarrierToken token;
    token.volume_id = request.volume_id;
    token.mesh_revision = request.mesh_revision;
    token.domain_revision = request.domain_revision;
    token.commit_revision = request.commit_revision;
    token.store_logical_hash = request.store_logical_hash;
    token.hierarchy_hash = plan.source_hierarchy_hash;
    token.materialization_plan_hash = plan.plan_hash;
    token.facet_count = plan.facet_count;
    token.selector_bit_count = saturating_multiply(
        plan.selector_nibbles.size(), 4u);

    uint64_t hash = 14695981039346656037ULL;
    fnv1a_append_integer(hash, kSurfacePaintCompatibilityBarrierVersion);
    fnv1a_append_integer(hash, token.volume_id);
    fnv1a_append_integer(hash, token.mesh_revision);
    fnv1a_append_integer(hash, token.domain_revision);
    fnv1a_append_integer(hash, token.commit_revision);
    fnv1a_append_integer(hash, token.store_logical_hash);
    fnv1a_append_integer(hash, token.hierarchy_hash);
    fnv1a_append_integer(hash, token.materialization_plan_hash);
    fnv1a_append_integer(hash, token.facet_count);
    fnv1a_append_integer(hash, token.selector_bit_count);
    token.input_hash = hash;
    out_token = token;
    return SurfacePaintCompatibilityResult::Success;
}

SurfacePaintCompatibilityResult surface_paint_make_compatibility_barrier_token(
    const SurfacePaintCompatibilityBarrierRequest& request,
    const SurfacePaintCompatibilityMaterializationPlan& plan,
    SurfacePaintCompatibilityBarrierToken& out_token)
{
    return make_compatibility_barrier_token_impl(
        request, plan, surface_paint_compatibility_plan_hash(plan), out_token);
}

SurfacePaintCompatibilityResult surface_paint_make_compatibility_barrier_token_verified(
    const SurfacePaintCompatibilityBarrierRequest& request,
    const SurfacePaintCompatibilityMaterializationPlan& plan,
    uint64_t verified_plan_hash,
    SurfacePaintCompatibilityBarrierToken& out_token)
{
    return make_compatibility_barrier_token_impl(
        request, plan, verified_plan_hash, out_token);
}

SurfacePaintCompatibilityResult
surface_paint_rebase_compatibility_barrier_token(
    const SurfacePaintCompatibilityBarrierRequest& request,
    const SurfacePaintCompatibilityBarrierToken& persisted_proof,
    uint32_t expected_facet_count,
    SurfacePaintCompatibilityBarrierToken& out_token)
{
    if (request.volume_id == std::numeric_limits<uint64_t>::max() ||
        request.has_pending_work || !request.committed_snapshot_published ||
        (persisted_proof.barrier_version != kSurfacePaintCompatibilityBarrierVersion &&
         persisted_proof.barrier_version != kSurfacePaintExactImportBarrierVersion) ||
        expected_facet_count == 0u ||
        persisted_proof.facet_count != expected_facet_count ||
        persisted_proof.hierarchy_hash == 0u ||
        persisted_proof.materialization_plan_hash == 0u ||
        persisted_proof.hierarchy_hash !=
            request.expected_hierarchy_hash ||
        request.store_logical_hash != request.expected_hierarchy_hash)
        return SurfacePaintCompatibilityResult::InvalidInput;

    SurfacePaintCompatibilityBarrierToken token;
    token.barrier_version = persisted_proof.barrier_version;
    token.volume_id = request.volume_id;
    token.mesh_revision = request.mesh_revision;
    token.domain_revision = request.domain_revision;
    token.commit_revision = request.commit_revision;
    token.store_logical_hash = request.store_logical_hash;
    token.hierarchy_hash = persisted_proof.hierarchy_hash;
    token.materialization_plan_hash =
        persisted_proof.materialization_plan_hash;
    token.facet_count = persisted_proof.facet_count;
    token.selector_bit_count = persisted_proof.selector_bit_count;

    uint64_t hash = 14695981039346656037ULL;
    fnv1a_append_integer(hash, token.barrier_version);
    fnv1a_append_integer(hash, token.volume_id);
    fnv1a_append_integer(hash, token.mesh_revision);
    fnv1a_append_integer(hash, token.domain_revision);
    fnv1a_append_integer(hash, token.commit_revision);
    fnv1a_append_integer(hash, token.store_logical_hash);
    fnv1a_append_integer(hash, token.hierarchy_hash);
    fnv1a_append_integer(hash, token.materialization_plan_hash);
    fnv1a_append_integer(hash, token.facet_count);
    fnv1a_append_integer(hash, token.selector_bit_count);
    token.input_hash = hash;
    out_token = token;
    return SurfacePaintCompatibilityResult::Success;
}

} // namespace Slic3r
