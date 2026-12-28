#ifndef slic3r_GUI_CanonicalPageTraversal_hpp_
#define slic3r_GUI_CanonicalPageTraversal_hpp_

#include "libslic3r/SurfacePaint/SurfacePaintHierarchy.hpp"
#include <array>
#include <limits>

namespace Slic3r::GUI {

// Visit ONE facet in canonical (level, child_path) order. Mixed-page ordinals
// remain identical to assigning a page to each Mixed node in snapshot order.
// Path digits are least-significant first, so each next level has four sorted
// child groups. Four forward parent cursors replace a global node hash/map.
// O(nodes + max depth) work and O(max depth) scratch, including block-backed
// snapshots. The callback receives (node, own page or invalid, parent page or
// invalid, child ordinal). Every parent relation and active-child count is checked.
template<class Iterator, class Emit>
bool gpu_paint_visit_canonical_facet_pages(Iterator begin, Iterator end,
    uint32_t first_page, uint32_t& next_page, Emit&& emit)
{
    constexpr uint32_t invalid = std::numeric_limits<uint32_t>::max();
    if (begin == end) return false;
    const uint32_t facet = begin->key.facet_id;
    if (begin->kind == SurfacePaintHierarchyNodeKind::Uniform) {
        auto second = begin; ++second;
        if (second != end || !surface_paint_cell_key_is_valid(begin->key) ||
            begin->key != surface_paint_root_cell_key(facet) ||
            begin->subdivision != SurfacePaintSubdivision::Red || !surface_paint_hierarchy_state_is_valid(begin->state) ||
            !emit(*begin, invalid, invalid, uint8_t{0})) return false;
        next_page = first_page;
        return true;
    }
    std::array<Iterator, kSurfacePaintMaxLevel + 1u> starts{}, ends{};
    std::array<uint32_t, kSurfacePaintMaxLevel + 1u> bases{};
    std::array<uint64_t, kSurfacePaintMaxLevel + 1u> expected_children{};
    auto cursor = begin;
    uint64_t total = first_page;
    SurfacePaintCellKey previous;
    bool have_previous = false;
    for (uint16_t level = 0; level <= kSurfacePaintMaxLevel; ++level) {
        starts[level] = cursor;
        bases[level] = static_cast<uint32_t>(total);
        while (cursor != end && cursor->key.level == level) {
            const auto& node = *cursor;
            if (node.key.facet_id != facet || !surface_paint_cell_key_is_valid(node.key) ||
                (have_previous && !(previous < node.key))) return false;
            if (node.kind == SurfacePaintHierarchyNodeKind::Mixed) {
                if (node.state != SurfacePaintState::Invalid || level == kSurfacePaintMaxLevel ||
                    total == invalid || !surface_paint_subdivision_is_valid(node.subdivision)) return false;
                ++total; expected_children[level] += surface_paint_subdivision_child_count(node.subdivision);
            } else if (node.kind != SurfacePaintHierarchyNodeKind::Uniform ||
                node.subdivision != SurfacePaintSubdivision::Red || !surface_paint_hierarchy_state_is_valid(node.state)) return false;
            previous = node.key; have_previous = true;
            ++cursor;
        }
        ends[level] = cursor;
        if (level != 0 && uint64_t(ends[level] - starts[level]) != expected_children[level - 1u])
            return false;
    }
    if (cursor != end || ends[0] - starts[0] != 1 ||
        begin->key != surface_paint_root_cell_key(facet)) return false;

    for (uint16_t level = 0; level <= kSurfacePaintMaxLevel; ++level) {
        std::array<Iterator, 4> parents{};
        std::array<uint32_t, 4> parent_pages{};
        if (level != 0) {
            parents.fill(starts[level - 1u]);
            parent_pages.fill(bases[level - 1u]);
        }
        uint32_t own_page = bases[level];
        for (auto node = starts[level]; node != ends[level]; ++node) {
            uint32_t parent_page = invalid;
            uint8_t ordinal = 0;
            if (level != 0) {
                SurfacePaintChild child = SurfacePaintChild::Invalid;
                if (!surface_paint_cell_child_at_depth(node->key, level, child)) return false;
                ordinal = static_cast<uint8_t>(child);
                if (ordinal >= 4u) return false;
                auto& parent = parents[ordinal];
                while (parent != ends[level - 1u]) {
                    if (parent->kind == SurfacePaintHierarchyNodeKind::Mixed) {
                        if (ordinal < surface_paint_subdivision_child_count(parent->subdivision)) break;
                        ++parent_pages[ordinal];
                    }
                    ++parent;
                }
                SurfacePaintCellKey expected;
                if (parent == ends[level - 1u] ||
                    !surface_paint_child_cell_key(parent->key, child, expected) || expected != node->key)
                    return false;
                parent_page = parent_pages[ordinal]++;
                ++parent;
            }
            const uint32_t page = node->kind == SurfacePaintHierarchyNodeKind::Mixed ? own_page++ : invalid;
            if (!emit(*node, page, parent_page, ordinal)) return false;
        }
    }
    next_page = static_cast<uint32_t>(total);
    return true;
}

} // namespace Slic3r::GUI
#endif
