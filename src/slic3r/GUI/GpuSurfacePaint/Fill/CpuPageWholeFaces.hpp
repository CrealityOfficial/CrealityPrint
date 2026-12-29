#pragma once

#include "CpuSparseCore.hpp"
#include "CpuPageContour.hpp"

namespace Slic3r::GUI::PageFill::cpu_sparse::direct {

// One worker owns this index for exactly one immutable Page/mesh/topology cohort.
// A completed index can outlive the hover lease, but never its source session.
// Uniform components stop at physical splits. Only the split faces and their
// immediate neighbors need the exact child/edge resolver. One angle is cached.
class WholeFaceIndex {
    SurfacePaintHostVector<uint32_t> m_labels;
    SurfacePaintHostVector<uint8_t> m_boundary;
    SurfacePaintHostVector<uint32_t> m_splits;
    static constexpr uint8_t split_color = 255;
    static constexpr uint8_t touches_split = 1u << 3; // On the component representative only.
    float m_angle = -1.f;

public:
    static constexpr uint64_t cache_limit = 32ull << 20;
    static constexpr uint32_t probe_size = 8192;
    // Bound the exact subproblem (at most three additional neighbors per
    // split). Heavily subdivided meshes retain the seed-local sparse query.
    static constexpr uint32_t split_limit = 8192;
    static constexpr uint32_t group_limit = 262144;

    static bool fits(uint32_t count) noexcept {
        return count > probe_size && uint64_t(count) * (sizeof(uint32_t) + sizeof(uint8_t)) <= cache_limit;
    }
    uint64_t bytes() const noexcept {
        return (m_labels.capacity() + m_splits.capacity()) * sizeof(uint32_t) + m_boundary.capacity();
    }
    bool matches(uint32_t count, float angle) const noexcept {
        return count && m_labels.size() == count && m_angle == angle;
    }
    void clear() { *this = WholeFaceIndex{}; }
    uint32_t label(uint32_t facet) const { return m_labels.at(facet); }
    bool needs_patch(uint32_t seed) const { return (m_boundary[label(seed)] & touches_split) != 0; }
    const SurfacePaintHostVector<uint32_t>& splits() const { return m_splits; }

    // Only promote after a sizeable connected prefix. Small selections continue
    // using sparse traversal, even when the mesh itself is very large.
    template<class Input, class Check>
    bool build(Input& input, uint32_t count, float angle, Check check) {
        if (!fits(count)) return false;
        clear();
        check();
        SurfacePaintHostVector<uint8_t> colors(count);
        SurfacePaintHostVector<uint32_t> splits;
        uint64_t group_count = 0;
        for (uint32_t i = 0; i < count; ++i) {
            if ((i & 4095u) == 0) check();
            const auto info = input.describe(i);
            if (info.groups) {
                group_count += info.groups;
                if (splits.size() >= split_limit || group_count > group_limit) return false;
                splits.push_back(i);
                colors[i] = split_color;
            } else {
                if (info.token > kSurfacePaintMaterialCount) return false;
                colors[i] = uint8_t(info.token);
            }
        }

        if ((uint64_t(count) + splits.capacity()) * sizeof(uint32_t) + count > cache_limit) return false;

        // The production neighbor adapter validates reciprocal topology and
        // turns exceptional edges into openings, just like the sparse query.
        check();
        SurfacePaintHostVector<uint32_t> labels(count);
        SurfacePaintHostVector<uint8_t> visited(count, 0), boundary(count, 0);
        for (uint32_t i = 0; i < count; ++i) {
            if ((i & 4095u) == 0) check();
            labels[i] = i;
        }
        const auto find = [&](uint32_t i) {
            while (labels[i] != i) {
                labels[i] = labels[labels[i]];
                i = labels[i];
            }
            return i;
        };
        for (uint32_t i = 0; i < count; ++i) {
            if ((i & 2047u) == 0) check();
            for (uint32_t e = 0; e < 3; ++e) {
                if (visited[i] & (1u << e)) continue;
                const auto link = input.neighbor(i, e);
                const uint32_t j = link.root;
                if (j == UINT32_MAX) continue;
                detail::require(j > i && j < count && link.edge < 3, "whole-face topology range");
                visited[j] |= uint8_t(1u << link.edge);
                const uint32_t a = find(i), b = find(j);
                if (a == b) continue;
                if (colors[i] != split_color && colors[i] == colors[j] && (angle < 0 || input.cross(i, j))) {
                    labels[std::max(a, b)] = std::min(a, b);
                } else {
                    boundary[i] |= uint8_t(1u << e);
                    boundary[j] |= uint8_t(1u << link.edge);
                }
            }
        }
        for (uint32_t i = 0; i < count; ++i) {
            if ((i & 4095u) == 0) check();
            labels[i] = find(i);
        }
        // A blocked angle may still be reachable by another route. Only the
        // final components determine which contacts actually form a boundary.
        for (uint32_t i = 0; i < count; ++i) {
            if ((i & 4095u) == 0) check();
            if (colors[i] == split_color) boundary[i] |= touches_split;
            if (!boundary[i]) continue;
            for (uint32_t e = 0; e < 3; ++e) {
                if (!(boundary[i] & (1u << e))) continue;
                const uint32_t j = input.neighbor(i, e).root;
                if (labels.at(j) == labels[i]) boundary[i] &= uint8_t(~(1u << e));
                if (colors[j] == split_color) boundary[labels[i]] |= touches_split;
            }
        }
        check();
        m_labels.swap(labels);
        m_boundary.swap(boundary);
        m_splits.swap(splits);
        m_angle = angle;
        return true;
    }

    // Merge the exact patch into source order. Its selected uniform neighbors
    // already own their (possibly fractional) contours. All remaining edges
    // are whole and may become internal through a path across the patch.
    template<class Input, class Check>
    Selection select(uint32_t seed, bool members_only, Input& input, Check check,
                     const SurfacePaintHostVector<uint8_t>& active = {}, Selection patch = {}) const {
        const auto component = label(seed);
        const bool hybrid = !active.empty();
        Selection result;
        result.ancestors = std::move(patch.ancestors);
        result.adaptive_geometry = patch.adaptive_geometry;
        const auto append = [&](const DrawEdge& edge) {
            detail::require(result.contours.size() < ContourLimits::data_bytes / ContourLimits::edge_bytes,
                            "whole-face contour capacity");
            result.contours.push_back(edge);
        };
        size_t member = 0, edge = 0;
        for (uint32_t i = 0; i < m_labels.size(); ++i) {
            if ((i & 4095u) == 0) check();
            if (hybrid && member < patch.members.size() && patch.members[member][0] == i) {
                do {
                    if ((member & 4095u) == 0) check();
                    result.members.push_back(patch.members[member++]);
                } while (member < patch.members.size() && patch.members[member][0] == i);
                while (edge < patch.contours.size() && patch.contours[edge][0] == i) {
                    if ((edge & 4095u) == 0) check();
                    append(patch.contours[edge++]);
                }
                continue;
            }
            if (hybrid ? !active[m_labels[i]] : m_labels[i] != component) continue;
            result.members.push_back({i, 0, 0, 0});
            if (members_only || !m_boundary[i]) continue;
            // Same line order as Query::contour: vertical, horizontal, diagonal.
            for (const uint32_t e : {2u, 0u, 1u}) {
                if (!(m_boundary[i] & (1u << e))) continue;
                if (hybrid && active[label(input.neighbor(i, e).root)]) continue;
                append(detail::draw_edge(i, detail::Root[e], detail::Root[(e + 1) % 3]));
            }
        }
        detail::require(member == patch.members.size() && edge == patch.contours.size(),
                        "incomplete Page patch expansion");
        check();
        return result;
    }
};

struct WholeFaceQuery {
    WholeFaceIndex* index = nullptr;
    uint32_t count = 0;
    float angle = -1.f;
};

} // namespace Slic3r::GUI::PageFill::cpu_sparse::direct
