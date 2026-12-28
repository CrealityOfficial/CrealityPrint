#pragma once

#include "CpuSparseCore.hpp"
#include "libslic3r/TriangleMesh.hpp"

namespace Slic3r::GUI::PageFill::cpu_sparse {

// Borrow the source adjacency already owned by the painter. In particular,
// preserve its opposite-edge pairing on non-manifold meshes rather than
// substituting the newer topology module's different propagation policy.
inline Link gap_legacy_neighbor(const TriangleMesh& mesh, const std::vector<Vec3i32>& neighbors,
    uint32_t root, uint32_t edge)
{
    detail::require(root < mesh.its.indices.size() && neighbors.size() == mesh.its.indices.size() && edge < 3u,
        "Gap source topology range");
    const int target = neighbors[root][edge];
    if (target < 0) return {};
    detail::require(size_t(target) < mesh.its.indices.size() && uint32_t(target) != root,
        "Gap invalid source neighbor");
    const auto& from = mesh.its.indices[root];
    const auto& to = mesh.its.indices[size_t(target)];
    uint32_t peer = UINT32_MAX;
    for (uint32_t e = 0; e < 3u; ++e) {
        if (to[e] == from[(edge + 1u) % 3u] && to[(e + 1u) % 3u] == from[edge] &&
            neighbors[size_t(target)][e] == int(root)) {
            detail::require(peer == UINT32_MAX, "Gap ambiguous source pairing");
            peer = e;
        }
    }
    detail::require(peer != UINT32_MAX, "Gap nonreciprocal source pairing");
    return {uint32_t(target), uint8_t(peer), true};
}

} // namespace Slic3r::GUI::PageFill::cpu_sparse
