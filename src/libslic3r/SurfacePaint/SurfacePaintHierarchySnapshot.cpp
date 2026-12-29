#include "SurfacePaintHierarchy.hpp"

#include <algorithm>
#include <array>
#include <utility>

namespace Slic3r {

uint64_t surface_paint_hierarchy_snapshot_logical_hash(
    const SurfacePaintHierarchySnapshot& snapshot)
{
    uint64_t hash = 14695981039346656037ULL;
    const auto append = [&](uint64_t value, size_t byte_count) {
        for (size_t byte = 0u; byte < byte_count; ++byte) {
            hash ^= static_cast<uint8_t>((value >> (byte * 8u)) & 0xffu);
            hash *= 1099511628211ULL;
        }
    };
    append(kSurfacePaintHierarchyHashVersion,
           sizeof(kSurfacePaintHierarchyHashVersion));
    append(snapshot.snapshot_version, sizeof(snapshot.snapshot_version));
    append(static_cast<uint8_t>(snapshot.default_state), sizeof(uint8_t));
    append(snapshot.nodes.size(), sizeof(uint64_t));
    for (const SurfacePaintHierarchyNodeSnapshot& node : snapshot.nodes) {
        append(node.key.facet_id, sizeof(node.key.facet_id));
        append(node.key.level, sizeof(node.key.level));
        append(node.key.child_path, sizeof(node.key.child_path));
        append(static_cast<uint8_t>(node.kind), sizeof(uint8_t));
        append(static_cast<uint8_t>(node.state), sizeof(uint8_t));
        append(static_cast<uint8_t>(node.subdivision), sizeof(uint8_t));
    }
    return hash;
}

bool surface_paint_hierarchy_snapshot_is_valid(
    const SurfacePaintHierarchySnapshot& snapshot)
{
    if (snapshot.snapshot_version != kSurfacePaintHierarchySnapshotVersion ||
        !surface_paint_hierarchy_state_is_valid(snapshot.default_state))
        return false;

    const SurfacePaintCellKey* previous = nullptr;
    for (const auto& node : snapshot.nodes) {
        if (!surface_paint_cell_key_is_valid(node.key) ||
            (previous != nullptr && !(*previous < node.key)))
            return false;
        previous = &node.key;
        if (node.kind == SurfacePaintHierarchyNodeKind::Uniform) {
            if (node.subdivision != SurfacePaintSubdivision::Red || !surface_paint_hierarchy_state_is_valid(node.state) ||
                (node.key.level == 0u && node.state == snapshot.default_state))
                return false;
        } else if (node.kind == SurfacePaintHierarchyNodeKind::Mixed) {
            if (!surface_paint_subdivision_is_valid(node.subdivision) || node.state != SurfacePaintState::Invalid ||
                node.key.level >= kSurfacePaintMaxLevel)
                return false;
        } else {
            return false;
        }
    }

    for (auto first = snapshot.nodes.begin(); first != snapshot.nodes.end();) {
        auto last = first + 1;
        while (last != snapshot.nodes.end() && last->key.facet_id == first->key.facet_id) ++last;
        if (!surface_paint_hierarchy_facet_grammar_is_valid(first, last)) return false;
        first = last;
    }
    return true;
}

bool surface_paint_hierarchy_facet_grammar_is_valid(SurfacePaintHierarchyNodes::const_iterator first,
                                                 SurfacePaintHierarchyNodes::const_iterator last)
{
    if (first == last || first->key != surface_paint_root_cell_key(first->key.facet_id)) return false;
    if (first->kind == SurfacePaintHierarchyNodeKind::Uniform) return last - first == 1;

    using Iterator = SurfacePaintHierarchyNodes::const_iterator;
    // Keys sort by level then path with the latest ordinal in the high bits.
    // At each level the children of ordinal i form one sorted run of exactly
    // the parents whose descriptor has that ordinal. No per-node index needed.
    Iterator begin = first, end = first + 1;
    while (begin != end) {
        std::array<size_t, kSurfacePaintChildCount> counts{};
        for (auto parent = begin; parent != end; ++parent) {
            if (parent->kind != SurfacePaintHierarchyNodeKind::Mixed) continue;
            const auto arity = surface_paint_subdivision_child_count(parent->subdivision);
            for (uint8_t i = 0; i < arity; ++i) ++counts[i];
        }
        auto next_end = end;
        std::array<Iterator, kSurfacePaintChildCount> children;
        for (uint8_t i = 0; i < kSurfacePaintChildCount; ++i) {
            children[i] = next_end;
            if (counts[i] > static_cast<size_t>(last - next_end)) return false;
            next_end += counts[i];
        }
        for (auto parent = begin; parent != end; ++parent) {
            if (parent->kind != SurfacePaintHierarchyNodeKind::Mixed) continue;
            const auto arity = surface_paint_subdivision_child_count(parent->subdivision);
            bool collapsible = true;
            SurfacePaintState first_state = SurfacePaintState::Invalid;
            for (uint8_t i = 0; i < arity; ++i) {
                const auto& child = *children[i];
                ++children[i];
                SurfacePaintCellKey expected;
                if (!surface_paint_child_cell_key(parent->key, static_cast<SurfacePaintChild>(i), expected) ||
                    child.key != expected) return false;
                if (i == 0) first_state = child.state;
                if (child.kind != SurfacePaintHierarchyNodeKind::Uniform || child.state != first_state)
                    collapsible = false;
            }
            if (collapsible) return false;
        }
        begin = end;
        end = next_end;
    }
    return end == last;
}

bool surface_paint_hierarchy_from_snapshot(
    const SurfacePaintHierarchySnapshot& snapshot,
    SurfacePaintSparseHierarchy& out_hierarchy)
{
    if (!surface_paint_hierarchy_snapshot_is_valid(snapshot))
        return false;
    SurfacePaintSparseHierarchy candidate(snapshot.default_state);
    if (!candidate.replace_from_canonical_snapshot(snapshot))
        return false;
    if (candidate.snapshot() != snapshot)
        return false;
    out_hierarchy = std::move(candidate);
    return true;
}

bool surface_paint_hierarchy_from_canonical_snapshot(
    const SurfacePaintHierarchySnapshot& snapshot,
    SurfacePaintSparseHierarchy& out_hierarchy)
{
    // Hot-path variant for callers that already validated the canonical
    // snapshot. Bulk-constructs without re-validating or round-tripping.
    SurfacePaintSparseHierarchy candidate(snapshot.default_state);
    if (!candidate.replace_from_canonical_snapshot(snapshot))
        return false;
    out_hierarchy = std::move(candidate);
    return true;
}

} // namespace Slic3r
