#pragma once
#include "libslic3r/TriangleMesh.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <stdexcept>

namespace Slic3r::GUI::PageFill {
// Copy only the failing source triangle; preserve the established rejection reason.
struct InvalidSourceNormal final : std::runtime_error {
    InvalidSourceNormal(uint32_t root, const indexed_triangle_set& mesh,
                        const stl_triangle_vertex_indices& face, const Vec3f& computed_normal)
        : std::runtime_error("block invalid source normal"), source_facet(root), vertex_indices(face),
          vertices{mesh.vertices[face[0]], mesh.vertices[face[1]], mesh.vertices[face[2]]},
          normal(computed_normal), raw_cross((vertices[1] - vertices[0]).cross(vertices[2] - vertices[1])) {}

    const uint32_t source_facet;
    const stl_triangle_vertex_indices vertex_indices;
    const std::array<Vec3f, 3> vertices;
    const Vec3f normal, raw_cross;
};

inline Vec3f block_source_normal(const indexed_triangle_set& mesh,uint32_t root) {
    const auto& face=mesh.indices.at(root);
    const Vec3f normal=its_face_normal(mesh,face);
    // Legacy TriangleSelector retains finite zero normals from collinear faces.
    // Their zero dot weight must reach the ordinary angle/EPSILON comparison.
    if(!normal.allFinite())throw InvalidSourceNormal(root,mesh,face,normal);
    return normal;
}
inline float block_source_edge_weight(const Vec3f& a,const Vec3f& b) {
    if(!a.allFinite()||!b.allFinite())
        throw std::runtime_error("block invalid angle predicate");
    return std::clamp(a.dot(b),0.f,1.f);
}
}
