#include "SurfacePaintHierarchyTransaction.hpp"

#include <algorithm>
#include <limits>
#include <set>
#include <utility>

namespace Slic3r {
namespace {

bool revision_transition_is_valid(const SurfacePaintRevision& before,
                                  const SurfacePaintRevision& after)
{
    return before.mesh_revision == after.mesh_revision &&
           before.domain_revision == after.domain_revision &&
           before.commit_revision != std::numeric_limits<uint64_t>::max() &&
           after.commit_revision == before.commit_revision + 1u &&
           after.stroke_id >= before.stroke_id;
}

SurfacePaintHierarchyNodes root_nodes(
    const SurfacePaintHierarchySnapshot& snapshot,
    const SurfacePaintCellKey& root)
{
    const auto first = std::lower_bound(
        snapshot.nodes.begin(), snapshot.nodes.end(), root.facet_id,
        [](const SurfacePaintHierarchyNodeSnapshot& node, uint32_t facet_id) {
            return node.key.facet_id < facet_id;
        });
    const auto last = std::upper_bound(
        first, snapshot.nodes.end(), root.facet_id,
        [](uint32_t facet_id, const SurfacePaintHierarchyNodeSnapshot& node) {
            return facet_id < node.key.facet_id;
        });
    return {first, last};
}

bool differences_are_confined_to_roots(
    const SurfacePaintHierarchySnapshot& before,
    const SurfacePaintHierarchySnapshot& after,
    const std::set<uint32_t>& touched_facets)
{
    // Stable-key order groups every source-facet subtree contiguously. Skip a
    // touched group as a whole and compare all remaining nodes in one pass;
    // this proves transaction completeness without rebuilding either mutable
    // hierarchy or repeatedly sorting a reconstructed full snapshot.
    size_t before_index = 0u;
    size_t after_index = 0u;
    const auto skip_touched = [&](const auto& nodes, size_t& index) {
        while (index < nodes.size() &&
               touched_facets.count(nodes[index].key.facet_id) != 0u) {
            const uint32_t facet_id = nodes[index].key.facet_id;
            while (index < nodes.size() &&
                   nodes[index].key.facet_id == facet_id)
                ++index;
        }
    };
    for (;;) {
        skip_touched(before.nodes, before_index);
        skip_touched(after.nodes, after_index);
        if (before_index == before.nodes.size() ||
            after_index == after.nodes.size())
            return before_index == before.nodes.size() &&
                   after_index == after.nodes.size();
        if (before.nodes[before_index] != after.nodes[after_index])
            return false;
        ++before_index;
        ++after_index;
    }
}

bool replacement_nodes_are_scoped(
    const SurfacePaintCellKey& root,
    const SurfacePaintHierarchyNodes& nodes)
{
    if (!surface_paint_cell_key_is_valid(root) || root.level != 0u)
        return false;
    if (!nodes.empty() && nodes.front().key != root)
        return false;
    for (size_t idx = 0u; idx < nodes.size(); ++idx) {
        if (!surface_paint_cell_is_ancestor(root, nodes[idx].key) ||
            (idx > 0u && !(nodes[idx - 1u].key < nodes[idx].key)))
            return false;
    }
    return true;
}

SurfacePaintHierarchyTransactionStatus apply_root_replacements_linear(
    SurfacePaintHierarchySnapshot& snapshot,
    const SurfacePaintHierarchyTransaction& transaction,
    bool forward,
    size_t node_budget)
{
    SurfacePaintHierarchyNodes merged;
    merged.reserve(std::min(node_budget, snapshot.nodes.size()));
    size_t source_index = 0u;

    const auto append_range = [&](auto first, auto last) {
        const size_t count = static_cast<size_t>(last - first);
        if (count > node_budget - merged.size())
            return false;
        merged.insert(merged.end(), first, last);
        return true;
    };

    for (const SurfacePaintHierarchyRootReplacement& replacement :
         transaction.replacements) {
        const auto& source_nodes =
            forward ? replacement.before_nodes : replacement.after_nodes;
        const auto& target_nodes =
            forward ? replacement.after_nodes : replacement.before_nodes;
        const uint32_t facet_id = replacement.root.facet_id;

        const size_t untouched_begin = source_index;
        while (source_index < snapshot.nodes.size() &&
               snapshot.nodes[source_index].key.facet_id < facet_id)
            ++source_index;
        if (!append_range(snapshot.nodes.begin() + untouched_begin,
                          snapshot.nodes.begin() + source_index))
            return SurfacePaintHierarchyTransactionStatus::NodeBudgetExceeded;

        const size_t group_begin = source_index;
        while (source_index < snapshot.nodes.size() &&
               snapshot.nodes[source_index].key.facet_id == facet_id)
            ++source_index;
        const size_t group_size = source_index - group_begin;
        if (group_size != source_nodes.size() ||
            !std::equal(snapshot.nodes.begin() + group_begin,
                        snapshot.nodes.begin() + source_index,
                        source_nodes.begin()))
            return SurfacePaintHierarchyTransactionStatus::InvalidSnapshot;
        if (!append_range(target_nodes.begin(), target_nodes.end()))
            return SurfacePaintHierarchyTransactionStatus::NodeBudgetExceeded;
    }

    if (!append_range(snapshot.nodes.begin() + source_index,
                      snapshot.nodes.end()))
        return SurfacePaintHierarchyTransactionStatus::NodeBudgetExceeded;
    snapshot.nodes = std::move(merged);
    return SurfacePaintHierarchyTransactionStatus::Success;
}

bool transaction_is_well_formed(const SurfacePaintHierarchyTransaction& transaction)
{
    if (transaction.transaction_version != kSurfacePaintHierarchyTransactionVersion ||
        !surface_paint_hierarchy_state_is_valid(transaction.default_state) ||
        !revision_transition_is_valid(transaction.before_revision, transaction.after_revision))
        return false;
    for (size_t idx = 0u; idx < transaction.replacements.size(); ++idx) {
        const SurfacePaintHierarchyRootReplacement& replacement =
            transaction.replacements[idx];
        if (!replacement_nodes_are_scoped(replacement.root, replacement.before_nodes) ||
            !replacement_nodes_are_scoped(replacement.root, replacement.after_nodes) ||
            replacement.before_nodes == replacement.after_nodes ||
            (idx > 0u && !(transaction.replacements[idx - 1u].root < replacement.root)))
            return false;
    }
    return true;
}

} // namespace

bool SurfacePaintHierarchyRootReplacement::operator==(
    const SurfacePaintHierarchyRootReplacement& other) const
{
    return root == other.root && before_nodes == other.before_nodes &&
           after_nodes == other.after_nodes;
}

const char* surface_paint_hierarchy_transaction_status_name(
    SurfacePaintHierarchyTransactionStatus status)
{
    switch (status) {
    case SurfacePaintHierarchyTransactionStatus::Success: return "success";
    case SurfacePaintHierarchyTransactionStatus::NoChange: return "no_change";
    case SurfacePaintHierarchyTransactionStatus::InvalidInput: return "invalid_input";
    case SurfacePaintHierarchyTransactionStatus::InvalidSnapshot: return "invalid_snapshot";
    case SurfacePaintHierarchyTransactionStatus::IncompleteTouchedRoots: return "incomplete_touched_roots";
    case SurfacePaintHierarchyTransactionStatus::RevisionMismatch: return "revision_mismatch";
    case SurfacePaintHierarchyTransactionStatus::LogicalHashMismatch: return "logical_hash_mismatch";
    case SurfacePaintHierarchyTransactionStatus::NodeBudgetExceeded: return "node_budget_exceeded";
    }
    return "unknown";
}

static SurfacePaintHierarchyTransactionStatus
surface_paint_build_hierarchy_transaction_impl(
    const SurfacePaintHierarchySnapshot& before_snapshot,
    const SurfacePaintHierarchySnapshot& after_snapshot,
    uint64_t before_hash,
    uint64_t after_hash,
    const SurfacePaintRevision& before_revision,
    const SurfacePaintRevision& after_revision,
    const std::vector<SurfacePaintCellKey>& touched_roots,
    bool assume_confined,
    SurfacePaintHierarchyTransaction& out_transaction)
{
    if (!revision_transition_is_valid(before_revision, after_revision))
        return SurfacePaintHierarchyTransactionStatus::RevisionMismatch;
    if (!surface_paint_hierarchy_snapshot_is_valid(before_snapshot) ||
        !surface_paint_hierarchy_snapshot_is_valid(after_snapshot) ||
        before_snapshot.default_state != after_snapshot.default_state)
        return SurfacePaintHierarchyTransactionStatus::InvalidSnapshot;

    std::vector<SurfacePaintCellKey> roots = touched_roots;
    std::sort(roots.begin(), roots.end());
    if (std::adjacent_find(roots.begin(), roots.end()) != roots.end() ||
        std::any_of(roots.begin(), roots.end(), [](const SurfacePaintCellKey& root) {
            return !surface_paint_cell_key_is_valid(root) || root.level != 0u;
        }))
        return SurfacePaintHierarchyTransactionStatus::InvalidInput;

    SurfacePaintHierarchyTransaction transaction;
    transaction.before_revision = before_revision;
    transaction.after_revision = after_revision;
    transaction.default_state = before_snapshot.default_state;
    transaction.before_hash = before_hash;
    transaction.after_hash = after_hash;
    std::set<uint32_t> touched_facets;
    for (const SurfacePaintCellKey& root : roots)
        touched_facets.insert(root.facet_id);
    if (!assume_confined &&
        !differences_are_confined_to_roots(
            before_snapshot, after_snapshot, touched_facets))
        return SurfacePaintHierarchyTransactionStatus::IncompleteTouchedRoots;
    for (const SurfacePaintCellKey& root : roots) {
        SurfacePaintHierarchyRootReplacement replacement;
        replacement.root = root;
        replacement.before_nodes = root_nodes(before_snapshot, root);
        replacement.after_nodes = root_nodes(after_snapshot, root);
        if (replacement.before_nodes != replacement.after_nodes)
            transaction.replacements.push_back(std::move(replacement));
    }

    if (transaction.replacements.empty()) {
        if (!assume_confined && before_snapshot != after_snapshot)
            return SurfacePaintHierarchyTransactionStatus::IncompleteTouchedRoots;
        out_transaction = std::move(transaction);
        return SurfacePaintHierarchyTransactionStatus::NoChange;
    }

    out_transaction = std::move(transaction);
    return SurfacePaintHierarchyTransactionStatus::Success;
}

SurfacePaintHierarchyTransactionStatus surface_paint_build_hierarchy_transaction(
    const SurfacePaintHierarchySnapshot& before_snapshot,
    const SurfacePaintHierarchySnapshot& after_snapshot,
    const SurfacePaintRevision& before_revision,
    const SurfacePaintRevision& after_revision,
    const std::vector<SurfacePaintCellKey>& touched_roots,
    SurfacePaintHierarchyTransaction& out_transaction)
{
    return surface_paint_build_hierarchy_transaction_impl(
        before_snapshot, after_snapshot,
        surface_paint_hierarchy_snapshot_logical_hash(before_snapshot),
        surface_paint_hierarchy_snapshot_logical_hash(after_snapshot),
        before_revision, after_revision, touched_roots, false,
        out_transaction);
}

SurfacePaintHierarchyTransactionStatus
surface_paint_build_hierarchy_transaction_verified(
    const SurfacePaintHierarchySnapshot& before_snapshot,
    const SurfacePaintHierarchySnapshot& after_snapshot,
    uint64_t before_hash,
    uint64_t after_hash,
    const SurfacePaintRevision& before_revision,
    const SurfacePaintRevision& after_revision,
    const std::vector<SurfacePaintCellKey>& touched_roots,
    bool assume_confined,
    SurfacePaintHierarchyTransaction& out_transaction)
{
    return surface_paint_build_hierarchy_transaction_impl(
        before_snapshot, after_snapshot, before_hash, after_hash,
        before_revision, after_revision, touched_roots, assume_confined,
        out_transaction);
}

SurfacePaintHierarchyTransactionStatus surface_paint_apply_hierarchy_transaction(
    SurfacePaintSparseHierarchy& hierarchy,
    SurfacePaintRevision& revision,
    const SurfacePaintHierarchyTransaction& transaction,
    SurfacePaintHierarchyTransactionDirection direction,
    size_t node_budget)
{
    if ((direction != SurfacePaintHierarchyTransactionDirection::Forward &&
         direction != SurfacePaintHierarchyTransactionDirection::Reverse) ||
        !transaction_is_well_formed(transaction) || node_budget == 0u)
        return SurfacePaintHierarchyTransactionStatus::InvalidInput;
    const bool forward = direction == SurfacePaintHierarchyTransactionDirection::Forward;
    const SurfacePaintRevision& expected_revision =
        forward ? transaction.before_revision : transaction.after_revision;
    const SurfacePaintRevision& target_revision =
        forward ? transaction.after_revision : transaction.before_revision;
    const uint64_t expected_hash =
        forward ? transaction.before_hash : transaction.after_hash;
    const uint64_t target_hash =
        forward ? transaction.after_hash : transaction.before_hash;
    if (revision != expected_revision)
        return SurfacePaintHierarchyTransactionStatus::RevisionMismatch;

    SurfacePaintHierarchySnapshot candidate_snapshot =
        hierarchy.snapshot_assuming_canonical();
    if (candidate_snapshot.default_state != transaction.default_state ||
        surface_paint_hierarchy_snapshot_logical_hash(candidate_snapshot) !=
            expected_hash)
        return SurfacePaintHierarchyTransactionStatus::LogicalHashMismatch;

    // The snapshot and replacements are both sorted by stable cell key. Merge
    // every touched root in one pass, while proving each directional source
    // subtree exactly. This keeps history replay O(nodes + replacement data)
    // instead of scanning and sorting the whole hierarchy once per root.
    const SurfacePaintHierarchyTransactionStatus merge_status =
        apply_root_replacements_linear(candidate_snapshot, transaction,
                                       forward, node_budget);
    if (merge_status != SurfacePaintHierarchyTransactionStatus::Success)
        return merge_status;
    if (!surface_paint_hierarchy_snapshot_is_valid(candidate_snapshot))
        return SurfacePaintHierarchyTransactionStatus::InvalidSnapshot;
    if (surface_paint_hierarchy_snapshot_logical_hash(candidate_snapshot) !=
            target_hash)
        return SurfacePaintHierarchyTransactionStatus::LogicalHashMismatch;

    SurfacePaintSparseHierarchy candidate;
    if (!surface_paint_hierarchy_from_canonical_snapshot(candidate_snapshot,
                                                         candidate))
        return SurfacePaintHierarchyTransactionStatus::InvalidSnapshot;

    hierarchy = std::move(candidate);
    revision = target_revision;
    return SurfacePaintHierarchyTransactionStatus::Success;
}

} // namespace Slic3r
