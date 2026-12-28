#ifndef slic3r_GUI_PendingPreviewCandidates_hpp_
#define slic3r_GUI_PendingPreviewCandidates_hpp_

#include "PendingPreviewBounds.hpp"
#include "PendingPreviewFormat.hpp"
#include "libslic3r/SurfacePaint/PaintBVH.hpp"
#include <cstdint>

namespace Slic3r::GUI {

// Repaint the previous tail group plus appended samples. Compare actual sample
// words (including material/clipping), not just bounds: a color snapshot may only
// stand in for an exact accepted prefix. The last rejection header may grow.
inline size_t gpu_paint_pending_repaint_begin(
    const std::vector<std::array<float, 4>>& cached,
    const std::vector<std::array<float, 4>>& current)
{
    const size_t invalid = std::numeric_limits<size_t>::max();
    if (cached.size() < 2u * kGpuPaintPendingRecordTexels || cached.size() % kGpuPaintPendingRecordTexels || current.size() % kGpuPaintPendingRecordTexels ||
        current.size() < cached.size()) return invalid;
    const size_t header = cached.size() - kGpuPaintPendingRecordTexels;
    const float count = cached[header][3];
    if (cached[header+2u][3] != 3.f || !std::isfinite(count) ||
        count < 1.f || count > 8.f || count != float(size_t(count)) ||
        size_t(count) > header/kGpuPaintPendingRecordTexels ||
        !std::equal(cached.begin(), cached.begin()+header, current.begin())) return invalid;
    if (cached == current) return current.size()/kGpuPaintPendingRecordTexels;
    return header/kGpuPaintPendingRecordTexels - size_t(count);
}

using GpuPaintPendingGroupKey = std::array<std::array<float, 4>, kGpuPaintPendingRecordTexels>;
struct GpuPaintPendingGroup {
    GpuPaintPendingGroupKey key;
    Matrix3d frame;
    Vec3d low, high;
};
struct GpuPaintPendingCandidateStats {
    size_t reused_groups = 0, queried_groups = 0, bounds_tests = 0;
    size_t coarsened_nodes = 0;
    bool cache_reset = false, reused_coarse_prefix = false;
};

// Test oriented float-packed group bounds at BVH nodes, before their enclosing
// local AABB can admit most of an oblique projected-circle mesh. At the work
// limit keep the unvisited subtree: it is a conservative superset, never a miss.
inline void gpu_paint_select_pending_group(const MeshChunkTree& tree,
    const GpuPaintPendingGroup& group, std::vector<uint8_t>& selected,
    size_t& remaining_tests, GpuPaintPendingCandidateStats& stats)
{
    const auto& nodes = tree.nodes();
    if (nodes.empty()) return;
    const auto retain = [&](const PaintBVHNode& node) {
        std::fill(selected.begin() + node.chunk_begin,
            selected.begin() + node.chunk_begin + node.chunk_count, uint8_t(1));
    };
    const auto visit = [&](const auto& self, int id) -> void {
        const auto& node = nodes[size_t(id)];
        if (!remaining_tests) { retain(node); ++stats.coarsened_nodes; return; }
        --remaining_tests; ++stats.bounds_tests;
        if (!gpu_pending_group_intersects_chunk(node.bbox_local, group.frame, group.low, group.high)) return;
        if (!node.is_leaf()) {
            self(self, node.left_child);
            self(self, node.right_child);
        } else if (node.chunk_count == 1u) {
            retain(node);
        } else {
            for (size_t chunk = node.chunk_begin; chunk < size_t(node.chunk_begin) + node.chunk_count; ++chunk) {
                if (!remaining_tests) { selected[chunk] = 1u; ++stats.coarsened_nodes; continue; }
                --remaining_tests; ++stats.bounds_tests;
                if (gpu_pending_group_intersects_chunk(tree.chunks()[chunk].bbox_local,
                        group.frame, group.low, group.high)) selected[chunk] = 1u;
            }
        }
    };
    visit(visit, 0);
}

// Cache only the unchanged prefix, leaving the last (possibly growing) group
// private to this update. A queue adoption can reuse identical geometry;
// retirement, undo, transforms or source remapping rebuild a changed prefix.
// Storage is O(groups + chunks), not O(groups * candidate chunks).
struct GpuPaintPendingCandidateCache {
    const MeshChunkTree* tree = nullptr;
    uint64_t mesh_revision = 0, source_upload = 0;
    bool coarse_prefix = false;
    std::vector<GpuPaintPendingGroupKey> prefix;
    std::vector<uint8_t> selected;

    void clear() { *this = {}; }
    void update(const MeshChunkTree& current_tree, uint64_t revision, uint64_t upload,
        const std::vector<GpuPaintPendingGroup>& groups, std::vector<uint8_t>& output,
        GpuPaintPendingCandidateStats& stats, size_t test_budget = 262144u)
    {
        stats = {};
        const size_t prefix_size = groups.empty() ? 0u : groups.size() - 1u;
        bool reusable = tree == &current_tree && mesh_revision == revision && source_upload == upload &&
            selected.size() == current_tree.chunks().size() && prefix.size() <= prefix_size;
        for (size_t i = 0; reusable && i < prefix.size(); ++i)
            reusable = prefix[i] == groups[i].key;
        if (!reusable) {
            clear();
            selected.assign(current_tree.chunks().size(), 0u);
            tree = &current_tree; mesh_revision = revision; source_upload = upload;
            stats.cache_reset = true;
        }
        stats.reused_groups = prefix.size();
        stats.reused_coarse_prefix = coarse_prefix;
        for (size_t i = prefix.size(); i < prefix_size; ++i) {
            gpu_paint_select_pending_group(current_tree, groups[i], selected, test_budget, stats);
            prefix.push_back(groups[i].key);
            ++stats.queried_groups;
        }
        coarse_prefix = coarse_prefix || stats.coarsened_nodes != 0u;
        output = selected;
        if (!groups.empty()) {
            gpu_paint_select_pending_group(current_tree, groups.back(), output, test_budget, stats);
            ++stats.queried_groups;
        }
    }
};

// The input is a sorted disjoint range union. Join the smallest gaps when the
// draw-call budget is exceeded, preserving all candidates and bounded draw count.
// Extra source triangles still pass the exact pending predicate/depth test.
inline uint64_t gpu_paint_bound_source_ranges(std::vector<std::pair<int, int>>& ranges, size_t limit)
{
    limit = std::max<size_t>(1u, limit);
    if (ranges.size() <= limit) return 0u;
    std::vector<std::pair<int, size_t>> gaps;
    gaps.reserve(ranges.size() - 1u);
    for (size_t i = 1; i < ranges.size(); ++i)
        gaps.emplace_back(ranges[i].first - ranges[i-1].second, i);
    const size_t joins = ranges.size() - limit;
    if (joins < gaps.size())
        std::nth_element(gaps.begin(), gaps.begin() + joins, gaps.end());
    std::vector<uint8_t> joined(ranges.size(), 0u);
    uint64_t extra_vertices = 0u;
    for (size_t i = 0; i < joins; ++i) {
        joined[gaps[i].second] = 1u;
        extra_vertices += uint64_t(gaps[i].first);
    }
    size_t count = 1u;
    for (size_t i = 1; i < ranges.size(); ++i) {
        if (joined[i]) ranges[count-1].second = ranges[i].second;
        else ranges[count++] = ranges[i];
    }
    ranges.resize(count);
    return extra_vertices;
}

} // namespace Slic3r::GUI
#endif
