#pragma once

#include "SurfacePaintHierarchy.hpp"
#include <algorithm>

namespace Slic3r {

// Native annotations use reverse DFS; canonical snapshots use (level, path)
// within one facet. Decoders already checked that all paths fit 32 bits.
template<class Checkpoint>
bool surface_paint_order_selector_root(SurfacePaintHostVector<SurfacePaintHierarchyNodeSnapshot>& nodes,
                                      const Checkpoint& keep_running)
{
    static_assert(kSurfacePaintMaxLevel == 16, "update the selector ordering key");
    constexpr size_t small_run = 64;
    const auto by_key = [](const auto& a, const auto& b) { return a.key < b.key; };
    if (nodes.size() < 2) return true;
    if (!keep_running()) return false;
    if (nodes.size() <= small_run) {
        std::sort(nodes.begin(), nodes.end(), by_key);
        return true;
    }

    // In-place MSD radix partition. Five level bits and 32 ordinal bits bound
    // the number of visits per node. Only short, bounded runs use comparisons.
    // Sibling ranges pending along one path use at most 38 records. Their one
    // allocation, while the decoder's nodes are live, uses its private quota.
    struct Range { size_t first, end; unsigned bit; };
    constexpr unsigned highest_bit = 36;
    SurfacePaintHostVector<Range> pending;
    pending.reserve(highest_bit + 2);
    pending.push_back({0, nodes.size(), highest_bit});
    while (!pending.empty()) {
        const Range range = pending.back();
        pending.pop_back();
        if (!keep_running()) return false;
        if (range.end - range.first <= small_run) {
            std::sort(nodes.begin() + range.first, nodes.begin() + range.end, by_key);
            continue;
        }
        const uint64_t mask = uint64_t{1} << range.bit;
        size_t middle = range.first;
        for (size_t i = range.first; i < range.end; ++i) {
            if ((i & 4095u) == 0 && !keep_running()) return false;
            const auto& key = nodes[i].key;
            const uint64_t digit_key = (uint64_t(key.level) << 32) | key.child_path;
            if ((digit_key & mask) == 0) {
                if (middle != i) std::swap(nodes[middle], nodes[i]);
                ++middle;
            }
        }
        if (range.bit == 0) continue;
        if (middle - range.first > 1) pending.push_back({range.first, middle, range.bit - 1});
        if (range.end - middle > 1) pending.push_back({middle, range.end, range.bit - 1});
    }
    return true;
}

} // namespace Slic3r
