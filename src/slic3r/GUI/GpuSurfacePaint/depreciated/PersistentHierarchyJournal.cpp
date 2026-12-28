#include "PersistentHierarchyJournal.hpp"

#include "../Working/PersistentHierarchyWorkingRuntime.hpp"

#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>
#include <tbb/parallel_sort.h>
#include <tbb/task_arena.h>

#include <algorithm>
#include <atomic>
#include <array>
#include <chrono>
#include <iterator>
#include <limits>
#include <utility>

namespace Slic3r::GUI {

namespace {

GpuPaintPersistentHierarchyJournalStatus fail(
    GpuPaintPersistentHierarchyJournalStatus status,
    GpuPaintPersistentHierarchyJournalReport& report,
    GpuPaintPersistentHierarchyJournalReport& out_report)
{
    report.status = status;
    report.touched_roots.clear();
    out_report = std::move(report);
    return status;
}

SurfacePaintRevision readback_revision(
    const GpuPaintPersistentHierarchyWorkingJournalReadback& readback)
{
    SurfacePaintRevision revision;
    revision.mesh_revision = readback.mesh_revision;
    revision.domain_revision = readback.domain_revision;
    revision.commit_revision = readback.base_commit_revision;
    revision.stroke_id = readback.stroke_id;
    return revision;
}

bool build_logical_value(
    const SurfacePaintCellKey& key,
    uint32_t kind,
    uint32_t state,
    uint32_t child_slot,
    uint32_t child_generation,
    SurfacePaintHierarchyJournalV2NodeValue& out_value)
{
    SurfacePaintHierarchyJournalV2NodeValue value;
    if (kind == static_cast<uint32_t>(SurfacePaintHierarchyNodeKind::Uniform)) {
        if (!surface_paint_hierarchy_state_is_valid(
                static_cast<SurfacePaintState>(state)) ||
            child_slot != kGpuPaintSparseInvalidSlot ||
            child_generation != kGpuPaintSparseInvalidGeneration)
            return false;
        value.state = static_cast<SurfacePaintState>(state);
    } else if (kind == static_cast<uint32_t>(SurfacePaintHierarchyNodeKind::Mixed)) {
        if (state != static_cast<uint32_t>(SurfacePaintState::Invalid) ||
            child_slot == kGpuPaintSparseInvalidSlot ||
            child_generation == kGpuPaintSparseInvalidGeneration ||
            key.level >= kSurfacePaintMaxLevel)
            return false;
        value.kind = SurfacePaintHierarchyNodeKind::Mixed;
        value.state = SurfacePaintState::Invalid;
        value.child_count = kSurfacePaintChildCount;
        for (uint8_t index = 0u; index < kSurfacePaintChildCount; ++index) {
            if (!surface_paint_child_cell_key(
                    key, static_cast<SurfacePaintChild>(index), value.children[index]))
                return false;
        }
    } else {
        return false;
    }
    if (!surface_paint_hierarchy_journal_v2_node_value_is_valid(key, value))
        return false;
    out_value = value;
    return true;
}

bool build_physical_proof(
    const GpuPaintPersistentHierarchyJournalGpuRecord& record,
    const SurfacePaintCellKey& key,
    SurfacePaintHierarchyJournalV2PhysicalProof& out_proof)
{
    SurfacePaintHierarchyJournalV2PhysicalProof proof;
    const uint32_t root_kind = static_cast<uint32_t>(GpuPaintSparseParentKind::Root);
    const uint32_t child_kind = static_cast<uint32_t>(GpuPaintSparseParentKind::ChildNode);
    if (record.physical_node_kind == root_kind) {
        if (key.level != 0u || record.physical_node_index != key.facet_id ||
            record.physical_expected_generation != kGpuPaintSparseInvalidGeneration ||
            record.physical_observed_generation != kGpuPaintSparseInvalidGeneration)
            return false;
    } else if (record.physical_node_kind == child_kind) {
        if (key.level == 0u ||
            record.physical_node_index == kGpuPaintSparseInvalidSlot ||
            record.physical_expected_generation == kGpuPaintSparseInvalidGeneration ||
            record.physical_observed_generation == kGpuPaintSparseInvalidGeneration)
            return false;
        SurfacePaintChild deepest = SurfacePaintChild::Invalid;
        if (!surface_paint_cell_child_at_depth(key, key.level, deepest) ||
            record.physical_node_index % kSurfacePaintChildCount !=
                static_cast<uint32_t>(deepest))
            return false;
        proof.present = true;
        proof.slot = record.physical_node_index / kSurfacePaintChildCount;
        proof.generation = record.physical_observed_generation;
        proof.expected_generation = record.physical_expected_generation;
    } else {
        return false;
    }
    out_proof = proof;
    return true;
}

SurfacePaintCellKey journal_record_key(
    const GpuPaintPersistentHierarchyJournalGpuRecord& record)
{
    SurfacePaintCellKey key;
    key.facet_id = record.facet_id;
    key.level = static_cast<uint16_t>(record.level);
    key.child_path = uint64_t(record.path_lo) |
                     (uint64_t(record.path_hi) << 32u);
    return key;
}

bool same_physical_allocation(
    const SurfacePaintHierarchyJournalV2PhysicalProof& lhs,
    const SurfacePaintHierarchyJournalV2PhysicalProof& rhs)
{
    return lhs.slot == rhs.slot && lhs.generation == rhs.generation &&
           lhs.expected_generation == rhs.expected_generation;
}

bool explicit_facets_in_range(
    const SurfacePaintHierarchySnapshot& snapshot,
    uint32_t facet_count)
{
    constexpr size_t kParallelScanThreshold = 16u * 1024u;
    if (snapshot.nodes.size() < kParallelScanThreshold) {
        return std::all_of(
            snapshot.nodes.begin(), snapshot.nodes.end(),
            [facet_count](const SurfacePaintHierarchyNodeSnapshot& node) {
                return node.key.facet_id < facet_count;
            });
    }
    std::atomic<bool> valid{true};
    tbb::parallel_for(
        tbb::blocked_range<size_t>(0u, snapshot.nodes.size(),
                                   kParallelScanThreshold),
        [&](const tbb::blocked_range<size_t>& range) {
            if (!valid.load(std::memory_order_relaxed))
                return;
            for (size_t index = range.begin(); index < range.end(); ++index) {
                if (snapshot.nodes[index].key.facet_id >= facet_count) {
                    valid.store(false, std::memory_order_relaxed);
                    break;
                }
            }
        });
    return valid.load(std::memory_order_relaxed);
}

[[maybe_unused]] bool snapshot_node_value(
    const SurfacePaintHierarchySnapshot& snapshot,
    const SurfacePaintCellKey& key,
    SurfacePaintHierarchyJournalV2NodeValue& out_value)
{
    if (!surface_paint_cell_key_is_valid(key))
        return false;
    SurfacePaintCellKey current = key;
    for (;;) {
        const auto found = std::lower_bound(
            snapshot.nodes.begin(), snapshot.nodes.end(), current,
            [](const SurfacePaintHierarchyNodeSnapshot& node,
               const SurfacePaintCellKey& target) { return node.key < target; });
        if (found != snapshot.nodes.end() && found->key == current) {
            SurfacePaintHierarchyJournalV2NodeValue value;
            if (found->kind == SurfacePaintHierarchyNodeKind::Uniform) {
                if (!surface_paint_hierarchy_state_is_valid(found->state))
                    return false;
                value.state = found->state;
                out_value = value;
                return true;
            }
            if (found->kind != SurfacePaintHierarchyNodeKind::Mixed || current != key)
                return false;
            value.kind = SurfacePaintHierarchyNodeKind::Mixed;
            value.state = SurfacePaintState::Invalid;
            value.child_count = kSurfacePaintChildCount;
            for (uint8_t index = 0u; index < kSurfacePaintChildCount; ++index) {
                if (!surface_paint_child_cell_key(
                        key, static_cast<SurfacePaintChild>(index), value.children[index]))
                    return false;
            }
            out_value = value;
            return true;
        }
        if (current.level == 0u)
            break;
        SurfacePaintCellKey parent;
        if (!surface_paint_parent_cell_key(current, parent))
            return false;
        current = parent;
    }
    SurfacePaintHierarchyJournalV2NodeValue implicit;
    implicit.state = snapshot.default_state;
    out_value = implicit;
    return true;
}

enum class SnapshotMaterializeStatus : uint8_t {
    Success = 0,
    InvalidInput,
    NodeBudgetExceeded,
    BeforeMismatch
};

struct SnapshotMaterializeNode {
    SurfacePaintCellKey key;
    SurfacePaintHierarchyNodeKind baseline_kind =
        SurfacePaintHierarchyNodeKind::Uniform;
    SurfacePaintState baseline_state = SurfacePaintState::Unpainted;
    SurfacePaintHierarchyNodeKind kind =
        SurfacePaintHierarchyNodeKind::Uniform;
    SurfacePaintState state = SurfacePaintState::Unpainted;
    size_t parent_index = std::numeric_limits<size_t>::max();
    uint8_t uniform_child_count = 0u;
    bool uniform_children_same = true;
    SurfacePaintState uniform_child_state = SurfacePaintState::Invalid;
};

// Materializes the final reachable hierarchy directly in canonical breadth-
// first key order. Journal-V2 and snapshots share (facet, level, path) order,
// so baseline nodes and after-values are consumed once. A Mixed node generates
// its four logical children without per-node map lookup; a final Uniform node
// prunes all stale descendant journal records. Bottom-up collapse and top-down
// reachability are both linear per affected facet.
[[maybe_unused]] SnapshotMaterializeStatus materialize_authoritative_snapshot(
    const SurfacePaintHierarchySnapshot& baseline,
    const SurfacePaintHierarchyJournalV2& journal,
    size_t node_budget,
    SurfacePaintHierarchySnapshot& out_snapshot,
    std::vector<SurfacePaintCellKey>& out_touched_roots)
{
    if (node_budget == 0u)
        return SnapshotMaterializeStatus::InvalidInput;

    SurfacePaintHierarchySnapshot result;
    result.default_state = baseline.default_state;
    const size_t reserve_count = baseline.nodes.size() >
            std::numeric_limits<size_t>::max() - journal.deltas.size() ?
        node_budget :
        std::min(node_budget, baseline.nodes.size() + journal.deltas.size());
    result.nodes.reserve(reserve_count);
    std::vector<SurfacePaintCellKey> touched_roots;
    touched_roots.reserve(std::min<size_t>(
        journal.deltas.size(), static_cast<size_t>(journal.facet_count)));

    size_t baseline_index = 0u;
    size_t delta_index = 0u;
    while (baseline_index < baseline.nodes.size() ||
           delta_index < journal.deltas.size()) {
        const uint32_t baseline_facet = baseline_index < baseline.nodes.size() ?
            baseline.nodes[baseline_index].key.facet_id :
            std::numeric_limits<uint32_t>::max();
        const uint32_t delta_facet = delta_index < journal.deltas.size() ?
            journal.deltas[delta_index].key.facet_id :
            std::numeric_limits<uint32_t>::max();
        const uint32_t facet = std::min(baseline_facet, delta_facet);
        if (facet == std::numeric_limits<uint32_t>::max())
            break;

        const size_t baseline_begin = baseline_index;
        while (baseline_index < baseline.nodes.size() &&
               baseline.nodes[baseline_index].key.facet_id == facet)
            ++baseline_index;
        const size_t baseline_end = baseline_index;
        const size_t delta_begin = delta_index;
        while (delta_index < journal.deltas.size() &&
               journal.deltas[delta_index].key.facet_id == facet)
            ++delta_index;
        const size_t delta_end = delta_index;

        if (delta_begin == delta_end) {
            if (baseline_end - baseline_begin >
                node_budget - result.nodes.size())
                return SnapshotMaterializeStatus::NodeBudgetExceeded;
            result.nodes.insert(result.nodes.end(),
                                baseline.nodes.begin() + baseline_begin,
                                baseline.nodes.begin() + baseline_end);
            continue;
        }
        touched_roots.emplace_back(surface_paint_root_cell_key(facet));

        size_t baseline_cursor = baseline_begin;
        size_t delta_cursor = delta_begin;
        std::vector<SurfacePaintHostVector<SnapshotMaterializeNode>> levels;
        levels.emplace_back();

        const auto append_node = [&](const SurfacePaintCellKey& key,
                                     size_t parent_index,
                                     bool has_parent,
                                     SurfacePaintHierarchyNodeKind parent_baseline_kind,
                                     SurfacePaintState parent_baseline_state,
                                     SurfacePaintHostVector<SnapshotMaterializeNode>& target) {
            while (baseline_cursor < baseline_end &&
                   baseline.nodes[baseline_cursor].key < key)
                ++baseline_cursor;
            SnapshotMaterializeNode node;
            node.key = key;
            node.parent_index = parent_index;
            if (baseline_cursor < baseline_end &&
                baseline.nodes[baseline_cursor].key == key) {
                node.baseline_kind = baseline.nodes[baseline_cursor].kind;
                node.baseline_state = baseline.nodes[baseline_cursor].state;
                ++baseline_cursor;
            } else if (!has_parent) {
                node.baseline_kind = SurfacePaintHierarchyNodeKind::Uniform;
                node.baseline_state = baseline.default_state;
            } else if (parent_baseline_kind ==
                       SurfacePaintHierarchyNodeKind::Uniform) {
                node.baseline_kind = SurfacePaintHierarchyNodeKind::Uniform;
                node.baseline_state = parent_baseline_state;
            } else {
                return false;
            }

            node.kind = node.baseline_kind;
            node.state = node.baseline_state;
            while (delta_cursor < delta_end &&
                   journal.deltas[delta_cursor].key < key)
                ++delta_cursor;
            if (delta_cursor < delta_end &&
                journal.deltas[delta_cursor].key == key) {
                node.kind = journal.deltas[delta_cursor].after.kind;
                node.state = journal.deltas[delta_cursor].after.state;
                ++delta_cursor;
            }
            if (node.kind == SurfacePaintHierarchyNodeKind::Mixed)
                node.state = SurfacePaintState::Invalid;
            target.emplace_back(std::move(node));
            return true;
        };

        const SurfacePaintCellKey root = surface_paint_root_cell_key(facet);
        if (!append_node(root, std::numeric_limits<size_t>::max(), false,
                         SurfacePaintHierarchyNodeKind::Uniform,
                         baseline.default_state, levels.front()))
            return SnapshotMaterializeStatus::InvalidInput;

        for (uint16_t depth = 0u; depth < kSurfacePaintMaxLevel; ++depth) {
            const SurfacePaintHostVector<SnapshotMaterializeNode>& current = levels[depth];
            SurfacePaintHostVector<size_t> mixed_parents;
            mixed_parents.reserve(current.size());
            for (size_t index = 0u; index < current.size(); ++index) {
                if (current[index].kind ==
                    SurfacePaintHierarchyNodeKind::Mixed)
                    mixed_parents.emplace_back(index);
            }
            if (mixed_parents.empty())
                break;
            if (mixed_parents.size() >
                std::numeric_limits<size_t>::max() / kSurfacePaintChildCount)
                return SnapshotMaterializeStatus::NodeBudgetExceeded;
            levels.emplace_back();
            SurfacePaintHostVector<SnapshotMaterializeNode>& next = levels.back();
            next.reserve(mixed_parents.size() * kSurfacePaintChildCount);
            const SurfacePaintHostVector<SnapshotMaterializeNode>& stable_current =
                levels[depth];
            for (uint8_t child = 0u; child < kSurfacePaintChildCount; ++child) {
                for (size_t parent_index : mixed_parents) {
                    const SnapshotMaterializeNode& parent =
                        stable_current[parent_index];
                    SurfacePaintCellKey child_key;
                    if (!surface_paint_child_cell_key(
                            parent.key, static_cast<SurfacePaintChild>(child),
                            child_key) ||
                        !append_node(child_key, parent_index, true,
                                     parent.baseline_kind,
                                     parent.baseline_state, next))
                        return SnapshotMaterializeStatus::InvalidInput;
                }
            }
        }
        if (!levels.empty()) {
            for (const SnapshotMaterializeNode& node : levels.back()) {
                if (node.kind == SurfacePaintHierarchyNodeKind::Mixed &&
                    node.key.level >= kSurfacePaintMaxLevel)
                    return SnapshotMaterializeStatus::InvalidInput;
            }
        }

        for (size_t depth = levels.size(); depth > 1u; --depth) {
            SurfacePaintHostVector<SnapshotMaterializeNode>& children = levels[depth - 1u];
            SurfacePaintHostVector<SnapshotMaterializeNode>& parents = levels[depth - 2u];
            for (const SnapshotMaterializeNode& child : children) {
                if (child.parent_index >= parents.size())
                    return SnapshotMaterializeStatus::InvalidInput;
                SnapshotMaterializeNode& parent = parents[child.parent_index];
                if (parent.kind != SurfacePaintHierarchyNodeKind::Mixed)
                    continue;
                if (child.kind != SurfacePaintHierarchyNodeKind::Uniform) {
                    parent.uniform_children_same = false;
                    continue;
                }
                if (parent.uniform_child_count == 0u)
                    parent.uniform_child_state = child.state;
                else if (parent.uniform_child_state != child.state)
                    parent.uniform_children_same = false;
                ++parent.uniform_child_count;
            }
            for (SnapshotMaterializeNode& parent : parents) {
                if (parent.kind == SurfacePaintHierarchyNodeKind::Mixed &&
                    parent.uniform_child_count == kSurfacePaintChildCount &&
                    parent.uniform_children_same) {
                    parent.kind = SurfacePaintHierarchyNodeKind::Uniform;
                    parent.state = parent.uniform_child_state;
                }
            }
        }

        SurfacePaintHostVector<uint8_t> reachable(levels.front().size(), uint8_t{1u});
        for (size_t depth = 0u; depth < levels.size(); ++depth) {
            const SurfacePaintHostVector<SnapshotMaterializeNode>& current = levels[depth];
            if (reachable.size() != current.size())
                return SnapshotMaterializeStatus::InvalidInput;
            for (size_t index = 0u; index < current.size(); ++index) {
                if (reachable[index] == 0u)
                    continue;
                const SnapshotMaterializeNode& node = current[index];
                const bool implicit_default_root = depth == 0u &&
                    node.kind == SurfacePaintHierarchyNodeKind::Uniform &&
                    node.state == result.default_state;
                if (!implicit_default_root) {
                    if (result.nodes.size() >= node_budget)
                        return SnapshotMaterializeStatus::NodeBudgetExceeded;
                    if (!result.nodes.empty() &&
                        !(result.nodes.back().key < node.key))
                        return SnapshotMaterializeStatus::InvalidInput;
                    result.nodes.push_back({
                        node.key, node.kind,
                        node.kind == SurfacePaintHierarchyNodeKind::Uniform ?
                            node.state : SurfacePaintState::Invalid});
                }
            }
            if (depth + 1u >= levels.size())
                continue;
            const SurfacePaintHostVector<SnapshotMaterializeNode>& next = levels[depth + 1u];
            SurfacePaintHostVector<uint8_t> next_reachable(next.size(), uint8_t{0u});
            for (size_t index = 0u; index < next.size(); ++index) {
                const size_t parent_index = next[index].parent_index;
                if (parent_index >= current.size())
                    return SnapshotMaterializeStatus::InvalidInput;
                next_reachable[index] = reachable[parent_index] != 0u &&
                    current[parent_index].kind ==
                        SurfacePaintHierarchyNodeKind::Mixed ? uint8_t{1u} :
                                                               uint8_t{0u};
            }
            reachable = std::move(next_reachable);
        }
    }

    out_snapshot = std::move(result);
    out_touched_roots = std::move(touched_roots);
    return SnapshotMaterializeStatus::Success;
}

struct LinearSnapshotMaterializeNode {
    SurfacePaintCellKey key;
    SurfacePaintHierarchyNodeKind kind =
        SurfacePaintHierarchyNodeKind::Uniform;
    SurfacePaintState state = SurfacePaintState::Unpainted;
    size_t parent_index = std::numeric_limits<size_t>::max();
    bool children_use_baseline = false;
    SurfacePaintState children_inherited_state = SurfacePaintState::Invalid;
    bool validation_children_use_baseline = false;
    SurfacePaintState validation_children_inherited_state = SurfacePaintState::Invalid;
    uint8_t uniform_child_count = 0u;
    bool uniform_children_same = true;
    SurfacePaintState uniform_child_state = SurfacePaintState::Invalid;
};

bool make_logical_node_value(
    const SurfacePaintCellKey& key,
    SurfacePaintHierarchyNodeKind kind,
    SurfacePaintState state,
    SurfacePaintHierarchyJournalV2NodeValue& out_value)
{
    SurfacePaintHierarchyJournalV2NodeValue value;
    value.kind = kind;
    if (kind == SurfacePaintHierarchyNodeKind::Uniform) {
        if (!surface_paint_hierarchy_state_is_valid(state))
            return false;
        value.state = state;
    } else if (kind == SurfacePaintHierarchyNodeKind::Mixed &&
               key.level < kSurfacePaintMaxLevel) {
        value.state = SurfacePaintState::Invalid;
        value.child_count = kSurfacePaintChildCount;
        for (uint8_t child = 0u; child < kSurfacePaintChildCount; ++child) {
            if (!surface_paint_child_cell_key(
                    key, static_cast<SurfacePaintChild>(child),
                    value.children[child]))
                return false;
        }
    } else {
        return false;
    }
    out_value = value;
    return true;
}

// Preserves the old key-ordered replay semantics without mutating a std::map.
// A descendant delta forces every ancestor on its path to be Mixed, even when
// that ancestor's own final delta is Uniform: key order applies the parent
// first, then materializes the later child write. Baseline nodes, delta nodes,
// and generated nodes are each consumed once in canonical breadth-first order.
template<class Journal>
SnapshotMaterializeStatus materialize_authoritative_snapshot_linear_range(
    const SurfacePaintHierarchySnapshot& baseline,
    const Journal& journal,
    size_t node_budget,
    SurfacePaintHierarchySnapshot& out_snapshot,
    std::vector<SurfacePaintCellKey>& out_touched_roots,
    GpuPaintPersistentHierarchyJournalReport& report)
{
    if (node_budget == 0u)
        return SnapshotMaterializeStatus::InvalidInput;

    SurfacePaintHierarchySnapshot result;
    result.default_state = baseline.default_state;
    const size_t reserve_count = baseline.nodes.size() >
            std::numeric_limits<size_t>::max() - journal.deltas.size() ?
        node_budget :
        std::min(node_budget, baseline.nodes.size() + journal.deltas.size());
    result.nodes.reserve(reserve_count);
    std::vector<SurfacePaintCellKey> touched_roots;
    touched_roots.reserve(std::min<size_t>(
        journal.deltas.size(), static_cast<size_t>(journal.facet_count)));

    size_t baseline_index = 0u;
    size_t delta_index = 0u;
    while (baseline_index < baseline.nodes.size() ||
           delta_index < journal.deltas.size()) {
        const uint32_t baseline_facet = baseline_index < baseline.nodes.size() ?
            baseline.nodes[baseline_index].key.facet_id :
            std::numeric_limits<uint32_t>::max();
        const uint32_t delta_facet = delta_index < journal.deltas.size() ?
            journal.deltas[delta_index].key.facet_id :
            std::numeric_limits<uint32_t>::max();
        const uint32_t facet = std::min(baseline_facet, delta_facet);
        if (facet == std::numeric_limits<uint32_t>::max())
            break;

        const size_t baseline_begin = baseline_index;
        while (baseline_index < baseline.nodes.size() &&
               baseline.nodes[baseline_index].key.facet_id == facet)
            ++baseline_index;
        const size_t baseline_end = baseline_index;
        const size_t delta_begin = delta_index;
        while (delta_index < journal.deltas.size() &&
               journal.deltas[delta_index].key.facet_id == facet)
            ++delta_index;
        const size_t delta_end = delta_index;

        if (delta_begin == delta_end) {
            if (baseline_end - baseline_begin >
                node_budget - result.nodes.size())
                return SnapshotMaterializeStatus::NodeBudgetExceeded;
            result.nodes.insert(result.nodes.end(),
                                baseline.nodes.begin() + baseline_begin,
                                baseline.nodes.begin() + baseline_end);
            continue;
        }
        touched_roots.emplace_back(surface_paint_root_cell_key(facet));

        using KeyLevels = std::array<SurfacePaintHostVector<SurfacePaintCellKey>,
                                     kSurfacePaintMaxLevel + 1u>;
        KeyLevels delta_keys;
        for (size_t index = delta_begin; index < delta_end; ++index)
            delta_keys[journal.deltas[index].key.level].push_back(
                journal.deltas[index].key);

        // forced_mixed[d] contains level-d keys with at least one delta below
        // them. Building it bottom-up avoids an O(depth) ancestor lookup for
        // every node during materialization.
        KeyLevels forced_mixed;
        const auto collect_unique_parents = [](
                const SurfacePaintHostVector<SurfacePaintCellKey>& source,
                SurfacePaintHostVector<SurfacePaintCellKey>& parents) {
            parents.clear();
            parents.reserve(source.size());
            if (source.empty())
                return true;

            // At a fixed level, numeric child_path order consists of four
            // sorted lanes selected by the deepest child bits. Parent paths
            // reset between those lanes, so a plain adjacent unique pass is
            // not sorted. Merge the four lanes in O(N) instead.
            std::array<size_t, kSurfacePaintChildCount> positions{};
            std::array<size_t, kSurfacePaintChildCount> ends{};
            size_t cursor = 0u;
            for (uint8_t child = 0u; child < kSurfacePaintChildCount;
                 ++child) {
                positions[child] = cursor;
                while (cursor < source.size()) {
                    SurfacePaintChild deepest = SurfacePaintChild::Invalid;
                    if (!surface_paint_cell_child_at_depth(
                            source[cursor], source[cursor].level, deepest))
                        return false;
                    if (deepest != static_cast<SurfacePaintChild>(child))
                        break;
                    ++cursor;
                }
                ends[child] = cursor;
            }
            if (cursor != source.size())
                return false;

            for (;;) {
                bool have_smallest = false;
                SurfacePaintCellKey smallest;
                for (uint8_t lane = 0u; lane < kSurfacePaintChildCount;
                     ++lane) {
                    if (positions[lane] == ends[lane])
                        continue;
                    SurfacePaintCellKey parent;
                    if (!surface_paint_parent_cell_key(
                            source[positions[lane]], parent))
                        return false;
                    if (!have_smallest || parent < smallest) {
                        smallest = parent;
                        have_smallest = true;
                    }
                }
                if (!have_smallest)
                    break;
                if (parents.empty() || parents.back() != smallest)
                    parents.emplace_back(smallest);
                for (uint8_t lane = 0u; lane < kSurfacePaintChildCount;
                     ++lane) {
                    if (positions[lane] == ends[lane])
                        continue;
                    SurfacePaintCellKey parent;
                    if (!surface_paint_parent_cell_key(
                            source[positions[lane]], parent))
                        return false;
                    if (parent == smallest)
                        ++positions[lane];
                }
            }
            if (!std::is_sorted(parents.begin(), parents.end()))
                    return false;
            return true;
        };
        for (uint16_t depth = kSurfacePaintMaxLevel; depth > 0u; --depth) {
            SurfacePaintHostVector<SurfacePaintCellKey> delta_parents;
            SurfacePaintHostVector<SurfacePaintCellKey> forced_parents;
            if (!collect_unique_parents(delta_keys[depth], delta_parents) ||
                !collect_unique_parents(forced_mixed[depth], forced_parents))
                return SnapshotMaterializeStatus::InvalidInput;
            SurfacePaintHostVector<SurfacePaintCellKey>& target = forced_mixed[depth - 1u];
            target.reserve(delta_parents.size() + forced_parents.size());
            std::set_union(delta_parents.begin(), delta_parents.end(),
                           forced_parents.begin(), forced_parents.end(),
                           std::back_inserter(target));
        }

        size_t baseline_cursor = baseline_begin;
        size_t delta_cursor = delta_begin;
        std::array<size_t, kSurfacePaintMaxLevel + 1u> forced_cursors{};
        bool before_mismatch = false;
        std::vector<SurfacePaintHostVector<LinearSnapshotMaterializeNode>> levels;
        levels.emplace_back();

        const auto append_node = [&](const SurfacePaintCellKey& key,
                                     size_t parent_index,
                                     bool current_uses_baseline,
                                     SurfacePaintState current_inherited_state,
                                     bool validation_uses_baseline,
                                     SurfacePaintState validation_inherited_state,
                                     SurfacePaintHostVector<LinearSnapshotMaterializeNode>& target) {
            while (baseline_cursor < baseline_end &&
                   baseline.nodes[baseline_cursor].key < key)
                ++baseline_cursor;

            SurfacePaintHierarchyNodeKind baseline_kind =
                SurfacePaintHierarchyNodeKind::Uniform;
            SurfacePaintState baseline_state = validation_inherited_state;
            if (validation_uses_baseline) {
                if (baseline_cursor < baseline_end &&
                    baseline.nodes[baseline_cursor].key == key) {
                    baseline_kind = baseline.nodes[baseline_cursor].kind;
                    baseline_state = baseline.nodes[baseline_cursor].state;
                    ++baseline_cursor;
                } else if (key.level == 0u) {
                    baseline_state = baseline.default_state;
                } else {
                    return false;
                }
            }
            const SurfacePaintHierarchyNodeKind current_kind =
                current_uses_baseline ? baseline_kind :
                                        SurfacePaintHierarchyNodeKind::Uniform;
            const SurfacePaintState current_state =
                current_uses_baseline ? baseline_state :
                                        current_inherited_state;

            const uint16_t depth = key.level;
            size_t& forced_cursor = forced_cursors[depth];
            const SurfacePaintHostVector<SurfacePaintCellKey>& forced =
                forced_mixed[depth];
            while (forced_cursor < forced.size() &&
                   forced[forced_cursor] < key)
                ++forced_cursor;
            const bool descendant_delta = forced_cursor < forced.size() &&
                forced[forced_cursor] == key;

            SurfacePaintHierarchyNodeKind own_kind = current_kind;
            SurfacePaintState own_state = current_state;
            while (delta_cursor < delta_end &&
                   journal.deltas[delta_cursor].key < key)
                ++delta_cursor;
            if (delta_cursor < delta_end &&
                journal.deltas[delta_cursor].key == key) {
                SurfacePaintHierarchyJournalV2NodeValue actual_before;
                if (!make_logical_node_value(
                        key, baseline_kind, baseline_state, actual_before))
                    return false;
                if (actual_before != journal.deltas[delta_cursor].before) {
                    // Retain only the first failure. It is the actionable
                    // lineage boundary; later deltas were never evaluated and
                    // therefore must not be presented as additional evidence.
                    report.before_mismatch_valid = true;
                    report.before_mismatch_delta_index = delta_cursor;
                    report.before_mismatch_key = key;
                    report.before_mismatch_actual = actual_before;
                    report.before_mismatch_expected =
                        journal.deltas[delta_cursor].before;
                    before_mismatch = true;
                    return false;
                }
                own_kind = journal.deltas[delta_cursor].after.kind;
                own_state = journal.deltas[delta_cursor].after.state;
                ++delta_cursor;
            }

            LinearSnapshotMaterializeNode node;
            node.key = key;
            node.parent_index = parent_index;
            if (baseline_kind == SurfacePaintHierarchyNodeKind::Mixed) {
                if (!validation_uses_baseline)
                    return false;
                node.validation_children_use_baseline = true;
            } else {
                node.validation_children_use_baseline = false;
                node.validation_children_inherited_state = baseline_state;
            }
            if (own_kind == SurfacePaintHierarchyNodeKind::Uniform &&
                descendant_delta) {
                node.kind = SurfacePaintHierarchyNodeKind::Mixed;
                node.state = SurfacePaintState::Invalid;
                node.children_use_baseline = false;
                node.children_inherited_state = own_state;
            } else if (own_kind == SurfacePaintHierarchyNodeKind::Mixed) {
                node.kind = SurfacePaintHierarchyNodeKind::Mixed;
                node.state = SurfacePaintState::Invalid;
                if (current_kind == SurfacePaintHierarchyNodeKind::Mixed) {
                    if (!current_uses_baseline)
                        return false;
                    node.children_use_baseline = true;
                } else {
                    node.children_use_baseline = false;
                    node.children_inherited_state = current_state;
                }
            } else {
                node.kind = SurfacePaintHierarchyNodeKind::Uniform;
                node.state = own_state;
            }
            target.emplace_back(std::move(node));
            return true;
        };

        const SurfacePaintCellKey root = surface_paint_root_cell_key(facet);
        if (!append_node(
                root, std::numeric_limits<size_t>::max(), true,
                baseline.default_state, true, baseline.default_state,
                levels.front()))
            return before_mismatch ? SnapshotMaterializeStatus::BeforeMismatch :
                                     SnapshotMaterializeStatus::InvalidInput;

        for (uint16_t depth = 0u; depth < kSurfacePaintMaxLevel; ++depth) {
            const SurfacePaintHostVector<LinearSnapshotMaterializeNode>& current =
                levels[depth];
            SurfacePaintHostVector<size_t> mixed_parents;
            mixed_parents.reserve(current.size());
            for (size_t index = 0u; index < current.size(); ++index) {
                if (current[index].kind == SurfacePaintHierarchyNodeKind::Mixed)
                    mixed_parents.emplace_back(index);
            }
            if (mixed_parents.empty())
                break;
            if (mixed_parents.size() >
                std::numeric_limits<size_t>::max() / kSurfacePaintChildCount)
                return SnapshotMaterializeStatus::NodeBudgetExceeded;
            levels.emplace_back();
            SurfacePaintHostVector<LinearSnapshotMaterializeNode>& next = levels.back();
            next.reserve(mixed_parents.size() * kSurfacePaintChildCount);
            const SurfacePaintHostVector<LinearSnapshotMaterializeNode>& stable_current =
                levels[depth];
            for (uint8_t child = 0u; child < kSurfacePaintChildCount; ++child) {
                for (size_t parent_index : mixed_parents) {
                    const LinearSnapshotMaterializeNode& parent =
                        stable_current[parent_index];
                    SurfacePaintCellKey child_key;
                    if (!surface_paint_child_cell_key(
                            parent.key, static_cast<SurfacePaintChild>(child),
                            child_key) ||
                        !append_node(child_key, parent_index,
                                     parent.children_use_baseline,
                                     parent.children_inherited_state,
                                     parent.validation_children_use_baseline,
                                     parent.validation_children_inherited_state,
                                     next))
                        return before_mismatch ?
                            SnapshotMaterializeStatus::BeforeMismatch :
                            SnapshotMaterializeStatus::InvalidInput;
                }
            }
        }
        if (delta_cursor != delta_end)
            return SnapshotMaterializeStatus::InvalidInput;
        for (const LinearSnapshotMaterializeNode& node : levels.back()) {
            if (node.kind == SurfacePaintHierarchyNodeKind::Mixed &&
                node.key.level >= kSurfacePaintMaxLevel)
                return SnapshotMaterializeStatus::InvalidInput;
        }

        for (size_t depth = levels.size(); depth > 1u; --depth) {
            SurfacePaintHostVector<LinearSnapshotMaterializeNode>& children =
                levels[depth - 1u];
            SurfacePaintHostVector<LinearSnapshotMaterializeNode>& parents =
                levels[depth - 2u];
            for (const LinearSnapshotMaterializeNode& child : children) {
                if (child.parent_index >= parents.size())
                    return SnapshotMaterializeStatus::InvalidInput;
                LinearSnapshotMaterializeNode& parent =
                    parents[child.parent_index];
                if (parent.kind != SurfacePaintHierarchyNodeKind::Mixed)
                    continue;
                if (child.kind != SurfacePaintHierarchyNodeKind::Uniform) {
                    parent.uniform_children_same = false;
                    continue;
                }
                if (parent.uniform_child_count == 0u)
                    parent.uniform_child_state = child.state;
                else if (parent.uniform_child_state != child.state)
                    parent.uniform_children_same = false;
                ++parent.uniform_child_count;
            }
            for (LinearSnapshotMaterializeNode& parent : parents) {
                if (parent.kind == SurfacePaintHierarchyNodeKind::Mixed &&
                    parent.uniform_child_count == kSurfacePaintChildCount &&
                    parent.uniform_children_same) {
                    parent.kind = SurfacePaintHierarchyNodeKind::Uniform;
                    parent.state = parent.uniform_child_state;
                }
            }
        }

        SurfacePaintHostVector<uint8_t> reachable(levels.front().size(), uint8_t{1u});
        for (size_t depth = 0u; depth < levels.size(); ++depth) {
            const SurfacePaintHostVector<LinearSnapshotMaterializeNode>& current =
                levels[depth];
            if (reachable.size() != current.size())
                return SnapshotMaterializeStatus::InvalidInput;
            for (size_t index = 0u; index < current.size(); ++index) {
                if (reachable[index] == 0u)
                    continue;
                const LinearSnapshotMaterializeNode& node = current[index];
                const bool implicit_default_root = depth == 0u &&
                    node.kind == SurfacePaintHierarchyNodeKind::Uniform &&
                    node.state == result.default_state;
                if (!implicit_default_root) {
                    if (result.nodes.size() >= node_budget)
                        return SnapshotMaterializeStatus::NodeBudgetExceeded;
                    if (!result.nodes.empty() &&
                        !(result.nodes.back().key < node.key))
                        return SnapshotMaterializeStatus::InvalidInput;
                    result.nodes.push_back({
                        node.key, node.kind,
                        node.kind == SurfacePaintHierarchyNodeKind::Uniform ?
                            node.state : SurfacePaintState::Invalid});
                }
            }
            if (depth + 1u >= levels.size())
                continue;
            const SurfacePaintHostVector<LinearSnapshotMaterializeNode>& next =
                levels[depth + 1u];
            SurfacePaintHostVector<uint8_t> next_reachable(next.size(), uint8_t{0u});
            for (size_t index = 0u; index < next.size(); ++index) {
                const size_t parent_index = next[index].parent_index;
                if (parent_index >= current.size())
                    return SnapshotMaterializeStatus::InvalidInput;
                next_reachable[index] = reachable[parent_index] != 0u &&
                    current[parent_index].kind ==
                        SurfacePaintHierarchyNodeKind::Mixed ? uint8_t{1u} :
                                                               uint8_t{0u};
            }
            reachable = std::move(next_reachable);
        }
    }

    out_snapshot = std::move(result);
    out_touched_roots = std::move(touched_roots);
    return SnapshotMaterializeStatus::Success;
}

// A borrowed immutable delta range; partitioning never copies the wide journal.
struct SnapshotJournalRange {
    struct Deltas {
        const SurfacePaintHierarchyJournalV2& owner;
        size_t first = 0, last = 0;
        size_t size() const { return last - first; }
        const SurfacePaintHierarchyJournalV2Delta& operator[](size_t i) const { return owner.deltas[first + i]; }
    } deltas;
    uint32_t facet_count = 0;
};

SnapshotMaterializeStatus materialize_authoritative_snapshot_linear(
    const SurfacePaintHierarchySnapshot& baseline,
    const SurfacePaintHierarchyJournalV2& journal,
    size_t node_budget,
    SurfacePaintHierarchySnapshot& out_snapshot,
    std::vector<SurfacePaintCellKey>& out_touched_roots,
    GpuPaintPersistentHierarchyJournalReport& report)
{
    constexpr size_t lanes = 4u;
    if (journal.deltas.size() < 16384u)
        return materialize_authoritative_snapshot_linear_range(
            baseline, journal, node_budget, out_snapshot, out_touched_roots, report);

    std::array<size_t, lanes + 1u> delta_cuts{}, node_cuts{};
    delta_cuts[lanes] = journal.deltas.size();
    node_cuts[lanes] = baseline.nodes.size();
    for (size_t lane = 1u; lane < lanes; ++lane) {
        size_t cut = journal.deltas.size() * lane / lanes;
        while (cut < journal.deltas.size() && cut > 0u &&
               journal.deltas[cut - 1u].key.facet_id == journal.deltas[cut].key.facet_id) ++cut;
        delta_cuts[lane] = cut;
        node_cuts[lane] = cut == journal.deltas.size() ? baseline.nodes.size() :
            size_t(std::lower_bound(baseline.nodes.begin(), baseline.nodes.end(),
                surface_paint_root_cell_key(journal.deltas[cut].key.facet_id),
                [](const auto& node, const auto& key) { return node.key < key; }) - baseline.nodes.begin());
    }
    // Bound each disjoint facet range by its baseline plus the complete path
    // and children each delta could create. This is conservative even when
    // deltas share ancestors or collapse subtrees. Never multiply the caller's
    // node allowance by the worker count; tight budgets keep serial admission.
    std::array<size_t, lanes> limits{};
    tbb::task_arena arena(static_cast<int>(lanes));
    arena.execute([&] {
        tbb::parallel_for(size_t(0), lanes, [&](size_t lane) {
            size_t bound = node_cuts[lane + 1u] - node_cuts[lane];
            for (size_t i = delta_cuts[lane]; i < delta_cuts[lane + 1u]; ++i) {
                const auto& delta = journal.deltas[i];
                const size_t depth = size_t(delta.key.level) +
                    (delta.after.kind == SurfacePaintHierarchyNodeKind::Mixed ? 1u : 0u);
                const size_t addition = 1u + 4u * depth;
                if (bound > node_budget || addition > node_budget - bound) {
                    bound = node_budget;
                    break;
                }
                bound += addition;
            }
            limits[lane] = std::max(size_t(1), bound);
        });
    });
    size_t admitted = 0u;
    for (size_t limit : limits) {
        if (limit > node_budget - admitted)
            return materialize_authoritative_snapshot_linear_range(
                baseline, journal, node_budget, out_snapshot, out_touched_roots, report);
        admitted += limit;
    }
    struct Part {
        SurfacePaintHierarchySnapshot snapshot;
        std::vector<SurfacePaintCellKey> touched;
        GpuPaintPersistentHierarchyJournalReport report;
        SnapshotMaterializeStatus status = SnapshotMaterializeStatus::InvalidInput;
    };
    std::array<Part, lanes> parts;
    arena.execute([&] {
        tbb::parallel_for(size_t(0), lanes, [&](size_t lane) {
            SurfacePaintHierarchySnapshot base;
            base.default_state = baseline.default_state;
            base.nodes.insert(base.nodes.end(), baseline.nodes.begin() + node_cuts[lane],
                              baseline.nodes.begin() + node_cuts[lane + 1u]);
            const SnapshotJournalRange input{{journal, delta_cuts[lane], delta_cuts[lane + 1u]}, journal.facet_count};
            auto& part = parts[lane];
            part.report = report;
            part.status = materialize_authoritative_snapshot_linear_range(
                base, input, limits[lane], part.snapshot, part.touched, part.report);
        });
    });
    SurfacePaintHierarchySnapshot combined;
    combined.default_state = baseline.default_state;
    std::vector<SurfacePaintCellKey> touched;
    for (size_t lane = 0; lane < lanes; ++lane) {
        auto& part = parts[lane];
        if (part.status != SnapshotMaterializeStatus::Success) {
            report = std::move(part.report);
            if (report.before_mismatch_valid) report.before_mismatch_delta_index += delta_cuts[lane];
            return part.status;
        }
        if (part.snapshot.nodes.size() > node_budget - combined.nodes.size())
            return SnapshotMaterializeStatus::NodeBudgetExceeded;
        // Concatenate existing blocks, never expand/copy their node payloads.
        combined.nodes.insert(combined.nodes.end(), part.snapshot.nodes.begin(), part.snapshot.nodes.end());
        touched.insert(touched.end(), part.touched.begin(), part.touched.end());
    }
    report.parallel_snapshot_ranges = lanes;
    out_snapshot = std::move(combined);
    out_touched_roots = std::move(touched);
    return SnapshotMaterializeStatus::Success;
}

} // namespace

const char* gpu_paint_persistent_hierarchy_journal_status_name(
    GpuPaintPersistentHierarchyJournalStatus status)
{
    switch (status) {
    case GpuPaintPersistentHierarchyJournalStatus::Applied:                  return "applied";
    case GpuPaintPersistentHierarchyJournalStatus::NoChange:                 return "no_change";
    case GpuPaintPersistentHierarchyJournalStatus::InvalidInput:             return "invalid_input";
    case GpuPaintPersistentHierarchyJournalStatus::AbiMismatch:              return "abi_mismatch";
    case GpuPaintPersistentHierarchyJournalStatus::RevisionMismatch:         return "revision_mismatch";
    case GpuPaintPersistentHierarchyJournalStatus::UpdateSerialMismatch:     return "update_serial_mismatch";
    case GpuPaintPersistentHierarchyJournalStatus::InvalidRecord:            return "invalid_record";
    case GpuPaintPersistentHierarchyJournalStatus::CanonicalizationRejected: return "canonicalization_rejected";
    case GpuPaintPersistentHierarchyJournalStatus::BeforeMismatch:           return "before_mismatch";
    case GpuPaintPersistentHierarchyJournalStatus::ApplyRejected:            return "apply_rejected";
    case GpuPaintPersistentHierarchyJournalStatus::NodeBudgetExceeded:       return "node_budget_exceeded";
    case GpuPaintPersistentHierarchyJournalStatus::VisibleHashMismatch:      return "visible_hash_mismatch";
    case GpuPaintPersistentHierarchyJournalStatus::StructureHashMismatch:    return "structure_hash_mismatch";
    case GpuPaintPersistentHierarchyJournalStatus::ExpectedSnapshotMismatch: return "expected_snapshot_mismatch";
    }
    return "unknown";
}

GpuPaintPersistentHierarchyJournalStatus
gpu_paint_canonicalize_persistent_hierarchy_journal_readback(
    const GpuPaintPersistentHierarchyWorkingJournalReadback& readback,
    const SurfacePaintRevision& expected_revision,
    uint64_t expected_update_serial,
    uint32_t facet_count,
    uint64_t raw_capacity,
    SurfacePaintHierarchyJournalV2& out_journal,
    GpuPaintPersistentHierarchyJournalReport& out_report)
{
    GpuPaintPersistentHierarchyJournalReport report;
    report.update_serial = readback.update_serial;
    report.record_count = readback.records.size();
    if (facet_count == 0u || expected_update_serial == 0u)
        return fail(GpuPaintPersistentHierarchyJournalStatus::InvalidInput,
                    report, out_report);
    if (readback.abi_version != kGpuPaintPersistentHierarchyWorkingAbiVersion)
        return fail(GpuPaintPersistentHierarchyJournalStatus::AbiMismatch,
                    report, out_report);
    if (readback_revision(readback) != expected_revision)
        return fail(GpuPaintPersistentHierarchyJournalStatus::RevisionMismatch,
                    report, out_report);
    if (readback.update_serial != expected_update_serial)
        return fail(GpuPaintPersistentHierarchyJournalStatus::UpdateSerialMismatch,
                    report, out_report);
    if (uint64_t(readback.records.size()) > raw_capacity)
    {
        report.canonicalization_result =
            SurfacePaintHierarchyJournalV2Result::BudgetExceeded;
        return fail(GpuPaintPersistentHierarchyJournalStatus::CanonicalizationRejected,
                    report, out_report);
    }

    SurfacePaintHierarchyJournalV2 candidate;
    constexpr size_t kParallelJournalThreshold = 16u * 1024u;
    bool dense_gpu_order =
        readback.records.size() <= std::numeric_limits<uint32_t>::max();
    if (dense_gpu_order &&
        readback.records.size() < kParallelJournalThreshold) {
        for (size_t index = 0u; index < readback.records.size(); ++index) {
            if (readback.records[index].append_ordinal !=
                static_cast<uint32_t>(index)) {
                dense_gpu_order = false;
                break;
            }
        }
    } else if (dense_gpu_order) {
        std::atomic<bool> dense{true};
        tbb::parallel_for(
            tbb::blocked_range<size_t>(0u, readback.records.size(),
                                       kParallelJournalThreshold),
            [&](const tbb::blocked_range<size_t>& range) {
                if (!dense.load(std::memory_order_relaxed))
                    return;
                for (size_t index = range.begin(); index < range.end();
                     ++index) {
                    if (readback.records[index].append_ordinal !=
                        static_cast<uint32_t>(index)) {
                        dense.store(false, std::memory_order_relaxed);
                        break;
                    }
                }
            });
        dense_gpu_order = dense.load(std::memory_order_relaxed);
    }
    if (dense_gpu_order) {
        // W2 writes each coalesced record directly at its dense append ordinal.
        // Buffer position therefore proves sequence uniqueness: one key sort
        // replaces the full Mutation mirror plus sequence and key sorts.
        report.dense_gpu_fast_path = true;
        SurfacePaintHostVector<const GpuPaintPersistentHierarchyJournalGpuRecord*> ordered(
            readback.records.size(), nullptr);
        std::atomic<bool> records_valid{true};
        const auto fill_ordered = [&](size_t begin, size_t end) {
            for (size_t index = begin; index < end; ++index) {
                const auto& record = readback.records[index];
                if (record.level > kSurfacePaintMaxLevel)
                    records_valid.store(false, std::memory_order_relaxed);
                ordered[index] = &record;
            }
        };
        if (ordered.size() >= kParallelJournalThreshold) {
            tbb::parallel_for(
                tbb::blocked_range<size_t>(0u, ordered.size(),
                                           kParallelJournalThreshold),
                [&](const tbb::blocked_range<size_t>& range) {
                    fill_ordered(range.begin(), range.end());
                });
        } else {
            fill_ordered(0u, ordered.size());
        }
        if (!records_valid.load(std::memory_order_relaxed))
            return fail(
                GpuPaintPersistentHierarchyJournalStatus::InvalidRecord,
                report, out_report);
        const auto record_less = [](const auto* lhs, const auto* rhs) {
            const SurfacePaintCellKey lhs_key = journal_record_key(*lhs);
            const SurfacePaintCellKey rhs_key = journal_record_key(*rhs);
            if (lhs_key != rhs_key)
                return lhs_key < rhs_key;
            return lhs->append_ordinal < rhs->append_ordinal;
        };
        if (ordered.size() >= kParallelJournalThreshold)
            tbb::parallel_sort(ordered.begin(), ordered.end(), record_less);
        else
            std::sort(ordered.begin(), ordered.end(), record_less);

        candidate.revision = expected_revision;
        candidate.facet_count = facet_count;
        // Coalescing is independent across logical keys, but the full ordered
        // before/after and physical-generation chain of one key stays serial.
        // Four bounded ranges avoid one wide Mutation mirror per worker.
        constexpr size_t lanes = 4u;
        std::array<size_t, lanes + 1u> cuts{};
        cuts[lanes] = ordered.size();
        for (size_t lane = 1u; lane < lanes; ++lane) {
            size_t cut = ordered.size() * lane / lanes;
            while (cut < ordered.size() && cut > 0u &&
                   journal_record_key(*ordered[cut - 1u]) == journal_record_key(*ordered[cut]))
                ++cut;
            cuts[lane] = cut;
        }
        candidate.deltas.resize(ordered.size());
        std::array<size_t, lanes> ends{};
        std::array<GpuPaintPersistentHierarchyJournalReport, lanes> reports;
        std::array<GpuPaintPersistentHierarchyJournalStatus, lanes> statuses;
        const auto decode_range = [&](size_t begin, size_t end, size_t& write,
                                      GpuPaintPersistentHierarchyJournalReport& local) {
            write = begin;
            SurfacePaintHierarchyJournalV2Delta current;
            SurfacePaintHierarchyJournalV2PhysicalProof current_physical;
            bool have_current = false;
            const auto finish_current = [&]() {
                if (have_current && current.before != current.after)
                    candidate.deltas[write++] = std::move(current);
            };
            for (size_t index = begin; index < end; ++index) {
                const auto* record = ordered[index];
                const SurfacePaintCellKey key = journal_record_key(*record);
                SurfacePaintHierarchyJournalV2NodeValue before;
                SurfacePaintHierarchyJournalV2NodeValue after;
                SurfacePaintHierarchyJournalV2PhysicalProof physical;
                if (!surface_paint_cell_key_is_valid(key) ||
                    !build_logical_value(key, record->before_kind,
                                         record->before_state,
                                         record->before_slot,
                                         record->before_generation, before) ||
                    !build_logical_value(key, record->after_kind,
                                         record->after_state,
                                         record->after_slot,
                                         record->after_generation, after) ||
                    !build_physical_proof(*record, key, physical))
                    return GpuPaintPersistentHierarchyJournalStatus::InvalidRecord;
                if (key.facet_id >= facet_count) {
                    local.canonicalization_result =
                        SurfacePaintHierarchyJournalV2Result::FacetOutOfRange;
                    return GpuPaintPersistentHierarchyJournalStatus::CanonicalizationRejected;
                }
                if (physical.present &&
                    (physical.slot == kSurfacePaintHierarchyJournalV2InvalidSlot ||
                     physical.generation == 0u ||
                     physical.expected_generation == 0u)) {
                    local.canonicalization_result =
                        SurfacePaintHierarchyJournalV2Result::InvalidInput;
                    return GpuPaintPersistentHierarchyJournalStatus::CanonicalizationRejected;
                }
                if (physical.present &&
                    physical.generation != physical.expected_generation) {
                    local.canonicalization_result =
                        SurfacePaintHierarchyJournalV2Result::StalePhysicalGeneration;
                    return GpuPaintPersistentHierarchyJournalStatus::CanonicalizationRejected;
                }

                if (!have_current || current.key != key) {
                    finish_current();
                    current = {};
                    current.key = key;
                    current.before = before;
                    current.after = after;
                    current_physical = physical;
                    have_current = true;
                    continue;
                }
                if (current.after != before) {
                    local.canonicalization_result =
                        SurfacePaintHierarchyJournalV2Result::BrokenChain;
                    return GpuPaintPersistentHierarchyJournalStatus::CanonicalizationRejected;
                }
                if (current_physical.present && physical.present &&
                    !same_physical_allocation(current_physical, physical)) {
                    local.canonicalization_result =
                        SurfacePaintHierarchyJournalV2Result::PhysicalProofMismatch;
                    return GpuPaintPersistentHierarchyJournalStatus::CanonicalizationRejected;
                }
                if (!current_physical.present && physical.present)
                    current_physical = physical;
                current.after = after;
            }
            finish_current();
            return GpuPaintPersistentHierarchyJournalStatus::Applied;
        };
        const auto decode_lane = [&](size_t lane) {
            reports[lane] = report;
            statuses[lane] = decode_range(cuts[lane], cuts[lane + 1u], ends[lane], reports[lane]);
        };
        if (ordered.size() >= kParallelJournalThreshold) {
            tbb::task_arena arena(static_cast<int>(lanes));
            arena.execute([&] {
                tbb::parallel_for(size_t(0), lanes, decode_lane);
            });
            report.parallel_key_ranges = lanes;
        } else {
            for (size_t lane = 0; lane < lanes; ++lane) decode_lane(lane);
        }
        size_t write = 0u;
        for (size_t lane = 0; lane < lanes; ++lane) {
            if (statuses[lane] != GpuPaintPersistentHierarchyJournalStatus::Applied)
                return fail(statuses[lane], reports[lane], out_report);
            // Stable in-place compaction preserves the original key ordering
            // and removes net-no-change records, including erase/repaint chains.
            for (size_t i = cuts[lane]; i < ends[lane]; ++i, ++write)
                if (write != i) candidate.deltas[write] = std::move(candidate.deltas[i]);
        }
        candidate.deltas.resize(write);
        if (!surface_paint_hierarchy_journal_v2_is_canonical(candidate)) {
            report.canonicalization_result =
                SurfacePaintHierarchyJournalV2Result::NonCanonical;
            return fail(
                GpuPaintPersistentHierarchyJournalStatus::CanonicalizationRejected,
                report, out_report);
        }
        report.canonicalization_result = candidate.deltas.empty() ?
            SurfacePaintHierarchyJournalV2Result::NoChange :
            SurfacePaintHierarchyJournalV2Result::Applied;
    } else {
        SurfacePaintHostVector<SurfacePaintHierarchyJournalV2Mutation, SurfacePaintHostMemoryKind::Journal> mutations;
        mutations.reserve(readback.records.size());
        for (const GpuPaintPersistentHierarchyJournalGpuRecord& record :
             readback.records) {
            if (record.level > kSurfacePaintMaxLevel ||
                record.append_ordinal == std::numeric_limits<uint32_t>::max())
                return fail(
                    GpuPaintPersistentHierarchyJournalStatus::InvalidRecord,
                    report, out_report);
            SurfacePaintHierarchyJournalV2Mutation mutation;
            mutation.revision = expected_revision;
            mutation.sequence = uint64_t(record.append_ordinal) + 1u;
            mutation.key = journal_record_key(record);
            if (!surface_paint_cell_key_is_valid(mutation.key) ||
                !build_logical_value(mutation.key, record.before_kind,
                                     record.before_state, record.before_slot,
                                     record.before_generation, mutation.before) ||
                !build_logical_value(mutation.key, record.after_kind,
                                     record.after_state, record.after_slot,
                                     record.after_generation, mutation.after) ||
                !build_physical_proof(record, mutation.key,
                                      mutation.physical))
                return fail(
                    GpuPaintPersistentHierarchyJournalStatus::InvalidRecord,
                    report, out_report);
            mutations.emplace_back(std::move(mutation));
        }
        report.canonicalization_result =
            surface_paint_canonicalize_hierarchy_journal_v2(
                expected_revision, facet_count, raw_capacity, mutations,
                candidate);
    }
    if (report.canonicalization_result != SurfacePaintHierarchyJournalV2Result::Applied &&
        report.canonicalization_result != SurfacePaintHierarchyJournalV2Result::NoChange)
        return fail(GpuPaintPersistentHierarchyJournalStatus::CanonicalizationRejected,
                    report, out_report);
    report.canonical_delta_count = candidate.deltas.size();
    const SurfacePaintHierarchyJournalV2Result hash_status =
        surface_paint_hierarchy_journal_v2_identity_hash(
            candidate, report.journal_identity_hash);
    if (hash_status != SurfacePaintHierarchyJournalV2Result::Applied) {
        report.canonicalization_result = hash_status;
        return fail(GpuPaintPersistentHierarchyJournalStatus::CanonicalizationRejected,
                    report, out_report);
    }
    const bool no_change = candidate.deltas.empty();
    out_journal = std::move(candidate);
    report.status = no_change ? GpuPaintPersistentHierarchyJournalStatus::NoChange :
                                GpuPaintPersistentHierarchyJournalStatus::Applied;
    out_report = std::move(report);
    return out_report.status;
}

GpuPaintPersistentHierarchyJournalStatus
gpu_paint_apply_persistent_hierarchy_journal_snapshot(
    const SurfacePaintHierarchySnapshot& baseline_snapshot,
    const SurfacePaintHierarchyJournalV2& journal,
    const SurfacePaintRevision& expected_revision,
    size_t node_budget,
    SurfacePaintHierarchySnapshot& out_snapshot,
    GpuPaintPersistentHierarchyJournalReport& out_report)
{
    GpuPaintPersistentHierarchyJournalReport report;
    report.canonical_delta_count = journal.deltas.size();
    report.canonicalization_result = surface_paint_hierarchy_journal_v2_is_canonical(journal) ?
        SurfacePaintHierarchyJournalV2Result::Applied :
        SurfacePaintHierarchyJournalV2Result::NonCanonical;
    if (node_budget == 0u || report.canonicalization_result !=
                              SurfacePaintHierarchyJournalV2Result::Applied)
        return fail(GpuPaintPersistentHierarchyJournalStatus::InvalidInput,
                    report, out_report);
    if (journal.revision != expected_revision)
        return fail(GpuPaintPersistentHierarchyJournalStatus::RevisionMismatch,
                    report, out_report);

    const auto validation_start = std::chrono::steady_clock::now();
    if (!surface_paint_hierarchy_snapshot_is_valid(baseline_snapshot) ||
        !explicit_facets_in_range(baseline_snapshot, journal.facet_count))
        return fail(GpuPaintPersistentHierarchyJournalStatus::InvalidInput,
                    report, out_report);
    report.before_validation_us = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - validation_start).count());

    SurfacePaintHierarchySnapshot candidate_snapshot;
    std::vector<SurfacePaintCellKey> touched_roots;
    const auto materialize_start = std::chrono::steady_clock::now();
    const SnapshotMaterializeStatus materialize_status =
        materialize_authoritative_snapshot_linear(
            baseline_snapshot, journal, node_budget, candidate_snapshot,
            touched_roots, report);
    report.snapshot_materialization_us = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - materialize_start).count());
    if (materialize_status == SnapshotMaterializeStatus::BeforeMismatch)
        return fail(GpuPaintPersistentHierarchyJournalStatus::BeforeMismatch,
                    report, out_report);
    if (materialize_status == SnapshotMaterializeStatus::NodeBudgetExceeded)
        return fail(GpuPaintPersistentHierarchyJournalStatus::NodeBudgetExceeded,
                    report, out_report);
    if (materialize_status != SnapshotMaterializeStatus::Success)
        return fail(GpuPaintPersistentHierarchyJournalStatus::ApplyRejected,
                    report, out_report);
    report.materialized_node_count = candidate_snapshot.nodes.size();
    if (!surface_paint_sparse_structural_identity(
            candidate_snapshot, report.actual_identity))
        return fail(GpuPaintPersistentHierarchyJournalStatus::InvalidInput,
                    report, out_report);
    if (report.actual_identity.explicit_node_count > uint64_t(node_budget))
        return fail(GpuPaintPersistentHierarchyJournalStatus::NodeBudgetExceeded,
                    report, out_report);

    if (surface_paint_hierarchy_journal_v2_identity_hash(
            journal, report.journal_identity_hash) !=
        SurfacePaintHierarchyJournalV2Result::Applied)
        return fail(GpuPaintPersistentHierarchyJournalStatus::InvalidInput,
                    report, out_report);
    out_snapshot = std::move(candidate_snapshot);
    report.touched_roots = std::move(touched_roots);
    report.status = journal.deltas.empty() ?
        GpuPaintPersistentHierarchyJournalStatus::NoChange :
        GpuPaintPersistentHierarchyJournalStatus::Applied;
    out_report = std::move(report);
    return out_report.status;
}

GpuPaintPersistentHierarchyJournalStatus
gpu_paint_apply_persistent_hierarchy_journal(
    const SurfacePaintHierarchySnapshot& baseline_snapshot,
    const SurfacePaintHierarchyJournalV2& journal,
    const SurfacePaintRevision& expected_revision,
    size_t node_budget,
    SurfacePaintSparseHierarchy& out_candidate,
    SurfacePaintHierarchySnapshot& out_snapshot,
    GpuPaintPersistentHierarchyJournalReport& out_report)
{
    SurfacePaintHierarchySnapshot candidate_snapshot;
    GpuPaintPersistentHierarchyJournalReport report;
    const GpuPaintPersistentHierarchyJournalStatus snapshot_status =
        gpu_paint_apply_persistent_hierarchy_journal_snapshot(
            baseline_snapshot, journal, expected_revision, node_budget,
            candidate_snapshot, report);
    if (snapshot_status != GpuPaintPersistentHierarchyJournalStatus::Applied &&
        snapshot_status != GpuPaintPersistentHierarchyJournalStatus::NoChange) {
        out_report = std::move(report);
        return snapshot_status;
    }

    // Keep the historical public apply failure-atomic: the canonical snapshot
    // advances first, then exactly one private hierarchy is bulk-built and only
    // after both operations succeed are caller outputs replaced. Stage-4 uses
    // the snapshot-only primitive above for intermediate checkpoint blocks and
    // therefore pays this construction once, after the final tail.
    SurfacePaintSparseHierarchy canonical_candidate;
    const auto bulk_build_start = std::chrono::steady_clock::now();
    if (!surface_paint_hierarchy_from_canonical_snapshot(
            candidate_snapshot, canonical_candidate))
        return fail(GpuPaintPersistentHierarchyJournalStatus::ApplyRejected,
                    report, out_report);
    report.hierarchy_bulk_build_us = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - bulk_build_start).count());
    out_candidate = std::move(canonical_candidate);
    out_snapshot = std::move(candidate_snapshot);
    out_report = std::move(report);
    return out_report.status;
}



} // namespace Slic3r::GUI
