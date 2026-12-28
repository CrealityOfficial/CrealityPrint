#include "SurfacePaintWorkingState.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace Slic3r {
namespace {

bool terminal_less(const SurfacePaintHierarchyTerminalUpdate& lhs,
                   const SurfacePaintHierarchyTerminalUpdate& rhs)
{
    return lhs.key < rhs.key;
}

bool validate_terminal_set(
    const std::vector<SurfacePaintHierarchyTerminalUpdate>& terminals,
    SurfacePaintWorkingStateReport& report)
{
    std::set<SurfacePaintCellKey> keys;
    for (const SurfacePaintHierarchyTerminalUpdate& terminal : terminals) {
        if (!surface_paint_cell_key_is_valid(terminal.key) ||
            !paint_footprint_relation_is_valid(terminal.estimate.relation)) {
            report.status = SurfacePaintWorkingStateStatus::InvalidTerminal;
            return false;
        }
        if (!keys.insert(terminal.key).second) {
            report.status = SurfacePaintWorkingStateStatus::DuplicateTerminal;
            return false;
        }
    }

    // Checking each key's at-most-31 ancestors avoids an O(N^2) overlap scan
    // while remaining independent of SurfacePaintCellKey's canonical sort order.
    for (const SurfacePaintHierarchyTerminalUpdate& terminal : terminals) {
        SurfacePaintCellKey ancestor = terminal.key;
        while (ancestor.level > 0u) {
            SurfacePaintCellKey parent;
            if (!surface_paint_parent_cell_key(ancestor, parent)) {
                report.status = SurfacePaintWorkingStateStatus::InvalidTerminal;
                return false;
            }
            if (keys.find(parent) != keys.end()) {
                report.status = SurfacePaintWorkingStateStatus::OverlappingTerminal;
                return false;
            }
            ancestor = parent;
        }
    }
    return true;
}

size_t effective_node_budget(size_t requested, uint64_t contract_limit)
{
    const uint64_t size_limit = static_cast<uint64_t>(std::numeric_limits<size_t>::max());
    const size_t contract_budget = static_cast<size_t>(std::min(contract_limit, size_limit));
    return std::min(requested, contract_budget);
}

struct SurfacePaintCellKeyHasher
{
    size_t operator()(const SurfacePaintCellKey& key) const
    {
        return static_cast<size_t>(surface_paint_cell_key_hash(key));
    }
};

bool coalesce_uniform_write_keys(
    const std::vector<SurfacePaintCellKey>& input,
    std::vector<SurfacePaintCellKey>& output)
{
    using KeySet = std::unordered_set<SurfacePaintCellKey,
                                      SurfacePaintCellKeyHasher>;
    using ParentMasks = std::unordered_map<SurfacePaintCellKey, uint8_t,
                                           SurfacePaintCellKeyHasher>;
    KeySet active;
    active.reserve(input.size());
    uint16_t max_level = 0u;
    for (const SurfacePaintCellKey& key : input) {
        if (!surface_paint_cell_key_is_valid(key) ||
            !active.insert(key).second)
            return false;
        max_level = std::max(max_level, key.level);
    }

    // Reject ancestor/descendant overlap before reduction. Hash membership
    // keeps this bounded by N * max_lod rather than N * max_lod * log(N), while
    // exact key equality preserves the same validation grammar as std::set.
    for (const SurfacePaintCellKey& key : input) {
        SurfacePaintCellKey ancestor = key;
        while (ancestor.level > 0u) {
            SurfacePaintCellKey parent;
            if (!surface_paint_parent_cell_key(ancestor, parent))
                return false;
            if (active.find(parent) != active.end())
                return false;
            ancestor = parent;
        }
    }

    std::vector<std::vector<SurfacePaintCellKey>> keys_by_level(
        static_cast<size_t>(max_level) + 1u);
    for (const SurfacePaintCellKey& key : input)
        keys_by_level[key.level].push_back(key);

    // Every accepted terminal writes the same target state. Four accepted
    // sibling subtrees are therefore exactly one uniform parent write. Reduce
    // bottom-up before materializing the hierarchy so large filled regions do
    // not first allocate a complete fine frontier and then invoke expensive
    // descendant deletion during canonical collapse. Per-level hash masks
    // avoid rescanning the complete key set for every LOD; the final sort is the
    // sole ordering step and preserves canonical deterministic output.
    for (uint16_t level = max_level; level > 0u; --level) {
        ParentMasks child_masks;
        child_masks.reserve(keys_by_level[level].size());
        for (const SurfacePaintCellKey& key : keys_by_level[level]) {
            if (active.find(key) == active.end())
                continue;
            SurfacePaintCellKey parent;
            SurfacePaintChild child = SurfacePaintChild::Invalid;
            if (!surface_paint_parent_cell_key(key, parent) ||
                !surface_paint_cell_child_at_depth(key, level, child))
                return false;
            child_masks[parent] |= static_cast<uint8_t>(
                uint8_t{1u} << static_cast<uint8_t>(child));
        }
        for (const auto& item : child_masks) {
            if (item.second != 0x0fu)
                continue;
            std::array<SurfacePaintCellKey, kSurfacePaintChildCount> children;
            for (uint8_t child_index = 0u;
                 child_index < kSurfacePaintChildCount; ++child_index) {
                if (surface_paint_child_cell_key(
                        item.first,
                        static_cast<SurfacePaintChild>(child_index),
                        children[child_index]))
                    continue;
                return false;
            }
            for (const SurfacePaintCellKey& child : children)
                active.erase(child);
            if (active.insert(item.first).second)
                keys_by_level[level - 1u].push_back(item.first);
        }
    }

    std::vector<SurfacePaintCellKey> result(active.begin(), active.end());
    std::sort(result.begin(), result.end());
    output = std::move(result);
    return true;
}

} // namespace

const char* surface_paint_working_state_status_name(SurfacePaintWorkingStateStatus status)
{
    switch (status) {
    case SurfacePaintWorkingStateStatus::Success: return "success";
    case SurfacePaintWorkingStateStatus::InvalidPrecisionContract: return "invalid_precision_contract";
    case SurfacePaintWorkingStateStatus::InvalidTargetState: return "invalid_target_state";
    case SurfacePaintWorkingStateStatus::InvalidNodeBudget: return "invalid_node_budget";
    case SurfacePaintWorkingStateStatus::InvalidTerminal: return "invalid_terminal";
    case SurfacePaintWorkingStateStatus::DuplicateTerminal: return "duplicate_terminal";
    case SurfacePaintWorkingStateStatus::OverlappingTerminal: return "overlapping_terminal";
    case SurfacePaintWorkingStateStatus::ApplyFailed: return "apply_failed";
    case SurfacePaintWorkingStateStatus::NodeBudgetExceeded: return "node_budget_exceeded";
    }
    return "unknown";
}

bool surface_paint_coalesce_uniform_keys(
    const std::vector<SurfacePaintCellKey>& keys,
    std::vector<SurfacePaintCellKey>& out_keys)
{
    return coalesce_uniform_write_keys(keys, out_keys);
}

bool surface_paint_apply_working_state_batch_to_private_candidate(
    SurfacePaintSparseHierarchy& candidate,
    const std::vector<SurfacePaintHierarchyTerminalUpdate>& terminals,
    SurfacePaintState target_state,
    const PaintPrecisionContract& precision_contract,
    size_t node_budget,
    uint64_t canonical_hash_before,
    SurfacePaintHierarchySnapshot* out_canonical_snapshot_after,
    SurfacePaintWorkingStateReport& out_report)
{
    SurfacePaintWorkingStateReport report;
    report.input_terminal_count = static_cast<uint64_t>(terminals.size());
    report.explicit_nodes_before = candidate.explicit_node_count();
    report.explicit_nodes_after = report.explicit_nodes_before;
    report.explicit_nodes_peak = report.explicit_nodes_before;
    report.logical_hash_before = canonical_hash_before;
    report.logical_hash_after = report.logical_hash_before;

    if (!surface_paint_precision_contract_is_valid(precision_contract)) {
        report.status = SurfacePaintWorkingStateStatus::InvalidPrecisionContract;
        out_report = std::move(report);
        return false;
    }
    if (!surface_paint_state_is_valid(target_state)) {
        report.status = SurfacePaintWorkingStateStatus::InvalidTargetState;
        out_report = std::move(report);
        return false;
    }
    const size_t budget = effective_node_budget(node_budget, precision_contract.max_cells);
    if (budget == 0u) {
        report.status = SurfacePaintWorkingStateStatus::InvalidNodeBudget;
        out_report = std::move(report);
        return false;
    }
    if (!validate_terminal_set(terminals, report)) {
        out_report = std::move(report);
        return false;
    }

    std::vector<SurfacePaintHierarchyTerminalUpdate> ordered = terminals;
    std::sort(ordered.begin(), ordered.end(), terminal_less);
    std::set<uint32_t> touched_facets;
    std::vector<SurfacePaintCellKey> accepted_keys;
    accepted_keys.reserve(ordered.size());

    for (const SurfacePaintHierarchyTerminalUpdate& terminal : ordered) {
        bool accepted = true;
        switch (terminal.estimate.relation) {
        case PaintFootprintRelation::Outside:
            ++report.outside_terminal_count;
            accepted = false;
            break;
        case PaintFootprintRelation::Inside:
            ++report.inside_terminal_count;
            break;
        case PaintFootprintRelation::Boundary:
            ++report.boundary_terminal_count;
            if (!surface_paint_coverage_meets_categorical_threshold_u16(
                    terminal.estimate.relation,
                    terminal.estimate.coverage_u16,
                    terminal.estimate.error_bound_u16,
                    surface_paint_quantize_coverage(
                        precision_contract.coverage_commit_threshold)))
                accepted = false;
            break;
        case PaintFootprintRelation::Invalid:
            report.status = SurfacePaintWorkingStateStatus::InvalidTerminal;
            out_report = std::move(report);
            return false;
        }

        if (!accepted)
            continue;
        accepted_keys.push_back(terminal.key);
        ++report.accepted_terminal_count;
        touched_facets.insert(terminal.key.facet_id);
    }

    std::vector<SurfacePaintCellKey> canonical_keys;
    if (!coalesce_uniform_write_keys(accepted_keys, canonical_keys)) {
        report.status = SurfacePaintWorkingStateStatus::InvalidTerminal;
        out_report = std::move(report);
        return false;
    }
    report.applied_uniform_write_count = canonical_keys.size();
    for (const SurfacePaintCellKey& key : canonical_keys) {
        // A uniform ancestor proves that this key has no stored descendants,
        // so a leaf write is exactly equivalent to a subtree override and
        // avoids write_uniform()'s whole-map descendant scan. Only an existing
        // Mixed key needs the slower override path. This distinction is
        // essential for first-stroke batches containing hundreds of thousands
        // of independent precision-complete boundary leaves.
        SurfacePaintState inherited_state = SurfacePaintState::Invalid;
        const bool uniform_before_write =
            candidate.resolve_visible_state(key, inherited_state);
        const bool write_succeeded = uniform_before_write ?
            candidate.write_leaf(key, target_state) :
            candidate.write_uniform(key, target_state);
        if (!write_succeeded) {
            report.status = SurfacePaintWorkingStateStatus::ApplyFailed;
            out_report = std::move(report);
            return false;
        }
        report.explicit_nodes_peak = std::max(
            report.explicit_nodes_peak, candidate.explicit_node_count());
        if (report.explicit_nodes_peak > budget) {
            report.status = SurfacePaintWorkingStateStatus::NodeBudgetExceeded;
            out_report = std::move(report);
            return false;
        }
    }

    report.touched_roots.reserve(touched_facets.size());
    for (uint32_t facet_id : touched_facets) {
        const SurfacePaintCellKey root = surface_paint_root_cell_key(facet_id);
        candidate.collapse_uniform_subtree(root);
        report.touched_roots.push_back(root);
    }

    report.explicit_nodes_after = candidate.explicit_node_count();
    if (report.explicit_nodes_after > budget) {
        report.status = SurfacePaintWorkingStateStatus::NodeBudgetExceeded;
        report.explicit_nodes_after = report.explicit_nodes_before;
        out_report = std::move(report);
        return false;
    }

    SurfacePaintHierarchySnapshot canonical_after = candidate.snapshot();
    report.logical_hash_after =
        surface_paint_hierarchy_snapshot_logical_hash(canonical_after);
    report.changed = report.logical_hash_after != report.logical_hash_before;
    if (out_canonical_snapshot_after != nullptr)
        *out_canonical_snapshot_after = std::move(canonical_after);
    report.status = SurfacePaintWorkingStateStatus::Success;
    out_report = std::move(report);
    return true;
}

bool surface_paint_apply_uniform_write_keys_to_private_candidate(
    SurfacePaintSparseHierarchy& candidate,
    const std::vector<SurfacePaintCellKey>& uniform_write_keys,
    SurfacePaintState target_state,
    const PaintPrecisionContract& precision_contract,
    size_t node_budget,
    uint64_t canonical_hash_before,
    SurfacePaintHierarchySnapshot* out_canonical_snapshot_after,
    SurfacePaintWorkingStateReport& out_report)
{
    SurfacePaintWorkingStateReport report;
    report.input_terminal_count = static_cast<uint64_t>(uniform_write_keys.size());
    report.accepted_terminal_count = report.input_terminal_count;
    report.explicit_nodes_before = candidate.explicit_node_count();
    report.explicit_nodes_after = report.explicit_nodes_before;
    report.explicit_nodes_peak = report.explicit_nodes_before;
    report.logical_hash_before = canonical_hash_before;
    report.logical_hash_after = report.logical_hash_before;

    if (!surface_paint_precision_contract_is_valid(precision_contract)) {
        report.status = SurfacePaintWorkingStateStatus::InvalidPrecisionContract;
        out_report = std::move(report);
        return false;
    }
    if (!surface_paint_state_is_valid(target_state)) {
        report.status = SurfacePaintWorkingStateStatus::InvalidTargetState;
        out_report = std::move(report);
        return false;
    }
    const size_t budget = effective_node_budget(node_budget, precision_contract.max_cells);
    if (budget == 0u) {
        report.status = SurfacePaintWorkingStateStatus::InvalidNodeBudget;
        out_report = std::move(report);
        return false;
    }

    std::vector<SurfacePaintCellKey> canonical_keys;
    if (!surface_paint_coalesce_uniform_keys(uniform_write_keys, canonical_keys)) {
        report.status = SurfacePaintWorkingStateStatus::InvalidTerminal;
        out_report = std::move(report);
        return false;
    }
    report.applied_uniform_write_count =
        static_cast<uint64_t>(canonical_keys.size());

    std::set<uint32_t> touched_facets;
    for (const SurfacePaintCellKey& key : canonical_keys) {
        SurfacePaintState inherited_state = SurfacePaintState::Invalid;
        const bool uniform_before_write =
            candidate.resolve_visible_state(key, inherited_state);
        const bool write_succeeded = uniform_before_write ?
            candidate.write_leaf(key, target_state) :
            candidate.write_uniform(key, target_state);
        if (!write_succeeded) {
            report.status = SurfacePaintWorkingStateStatus::ApplyFailed;
            out_report = std::move(report);
            return false;
        }
        touched_facets.insert(key.facet_id);
        report.explicit_nodes_peak = std::max(
            report.explicit_nodes_peak, candidate.explicit_node_count());
        if (report.explicit_nodes_peak > budget) {
            report.status = SurfacePaintWorkingStateStatus::NodeBudgetExceeded;
            out_report = std::move(report);
            return false;
        }
    }

    report.touched_roots.reserve(touched_facets.size());
    for (uint32_t facet_id : touched_facets) {
        const SurfacePaintCellKey root = surface_paint_root_cell_key(facet_id);
        candidate.collapse_uniform_subtree(root);
        report.touched_roots.push_back(root);
    }

    report.explicit_nodes_after = candidate.explicit_node_count();
    if (report.explicit_nodes_after > budget) {
        report.status = SurfacePaintWorkingStateStatus::NodeBudgetExceeded;
        report.explicit_nodes_after = report.explicit_nodes_before;
        out_report = std::move(report);
        return false;
    }

    SurfacePaintHierarchySnapshot canonical_after = candidate.snapshot();
    report.logical_hash_after =
        surface_paint_hierarchy_snapshot_logical_hash(canonical_after);
    report.changed = report.logical_hash_after != report.logical_hash_before;
    if (out_canonical_snapshot_after != nullptr)
        *out_canonical_snapshot_after = std::move(canonical_after);
    report.status = SurfacePaintWorkingStateStatus::Success;
    out_report = std::move(report);
    return true;
}

bool surface_paint_apply_working_state_batch(
    SurfacePaintSparseHierarchy& hierarchy,
    const std::vector<SurfacePaintHierarchyTerminalUpdate>& terminals,
    SurfacePaintState target_state,
    const PaintPrecisionContract& precision_contract,
    size_t node_budget,
    SurfacePaintWorkingStateReport& out_report)
{
    const uint64_t canonical_hash_before = hierarchy.logical_hash();
    SurfacePaintSparseHierarchy candidate = hierarchy;
    if (!surface_paint_apply_working_state_batch_to_private_candidate(
            candidate, terminals, target_state, precision_contract, node_budget,
            canonical_hash_before, nullptr, out_report))
        return false;
    hierarchy = std::move(candidate);
    return true;
}

} // namespace Slic3r
