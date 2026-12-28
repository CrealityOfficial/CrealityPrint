// Implements context-free domain geometry and deterministic seed lookup.
// Inputs and outputs remain in source-facet barycentric or mesh-local space;
// this file must not allocate GL resources or mutate runtime/committed state.
#include "Domain.hpp"

#include "libslic3r/TriangleMesh.hpp"

#include <algorithm>
#include <cmath>


namespace Slic3r::GUI {

namespace {

constexpr float kDomainBarycentricEpsilon = 1.0e-5f;

Vec3f domain_uv_to_barycentric(float u, float v)
{
    return gpu_paint_normalize_seed_barycentric(Vec3f(1.0f - u - v, u, v));
}
} // namespace

GpuPaintDomainCellTriangle gpu_paint_domain_cell_triangle(
    const GpuPaintDomainFacetDesc& facet_desc,
    const GpuPaintDomainCellDesc&  cell_desc)
{
    const std::array<uint16_t, 2> local_coord = gpu_paint_unpack_local_coord(cell_desc.local_coord_packed);
    const float subdivision = static_cast<float>(gpu_paint_domain_subdivision_level(facet_desc));
    const float inv_subdivision = subdivision > 0.0f ? 1.0f / subdivision : 1.0f;

    const float u = static_cast<float>(local_coord[0]) * inv_subdivision;
    const float v = static_cast<float>(local_coord[1]) * inv_subdivision;

    GpuPaintDomainCellTriangle triangle;
    if (gpu_paint_domain_cell_is_flipped(cell_desc)) {
        triangle.barycentric[0] = domain_uv_to_barycentric(u + inv_subdivision, v);
        triangle.barycentric[1] = domain_uv_to_barycentric(u + inv_subdivision, v + inv_subdivision);
        triangle.barycentric[2] = domain_uv_to_barycentric(u, v + inv_subdivision);
    } else {
        triangle.barycentric[0] = domain_uv_to_barycentric(u, v);
        triangle.barycentric[1] = domain_uv_to_barycentric(u + inv_subdivision, v);
        triangle.barycentric[2] = domain_uv_to_barycentric(u, v + inv_subdivision);
    }

    return triangle;
}

bool gpu_paint_compute_facet_barycentric(
    const TriangleMesh& mesh,
    size_t              facet_idx,
    const Vec3f&        hit,
    Vec3f&              out_barycentric)
{
    if (facet_idx >= mesh.facets_count())
        return false;

    const Vec3i32& face = mesh.its.indices[facet_idx];
    const Vec3f& v0 = mesh.its.vertices[face[0]];
    const Vec3f& v1 = mesh.its.vertices[face[1]];
    const Vec3f& v2 = mesh.its.vertices[face[2]];

    const Vec3f e0 = v1 - v0;
    const Vec3f e1 = v2 - v0;
    const Vec3f delta = hit - v0;

    const float d00 = e0.dot(e0);
    const float d01 = e0.dot(e1);
    const float d11 = e1.dot(e1);
    const float d20 = delta.dot(e0);
    const float d21 = delta.dot(e1);
    const float denom = d00 * d11 - d01 * d01;
    if (std::abs(denom) <= kDomainBarycentricEpsilon)
        return false;

    const float bary_v = (d11 * d20 - d01 * d21) / denom;
    const float bary_w = (d00 * d21 - d01 * d20) / denom;
    const float bary_u = 1.0f - bary_v - bary_w;
    out_barycentric = gpu_paint_normalize_seed_barycentric(Vec3f(bary_u, bary_v, bary_w));
    return true;
}


float gpu_paint_facet_average_edge_length_ws(const TriangleMesh& mesh, size_t facet_idx)
{
    if (facet_idx >= mesh.facets_count())
        return 0.0f;

    const Vec3i32& face = mesh.its.indices[facet_idx];
    const Vec3f& v0 = mesh.its.vertices[face[0]];
    const Vec3f& v1 = mesh.its.vertices[face[1]];
    const Vec3f& v2 = mesh.its.vertices[face[2]];
    return ((v1 - v0).norm() + (v2 - v1).norm() + (v0 - v2).norm()) / 3.0f;
}

float gpu_paint_facet_max_edge_length_ws(const TriangleMesh& mesh, size_t facet_idx)
{
    if (facet_idx >= mesh.facets_count())
        return 0.0f;

    const Vec3i32& face = mesh.its.indices[facet_idx];
    const Vec3f& v0 = mesh.its.vertices[face[0]];
    const Vec3f& v1 = mesh.its.vertices[face[1]];
    const Vec3f& v2 = mesh.its.vertices[face[2]];
    return std::max({ (v1 - v0).norm(), (v2 - v1).norm(), (v0 - v2).norm() });
}

float gpu_paint_mesh_average_edge_length_ws(const TriangleMesh& mesh)
{
    if (mesh.facets_count() == 0)
        return 0.0f;

    double total = 0.0;
    for (size_t facet_idx = 0; facet_idx < mesh.facets_count(); ++facet_idx)
        total += static_cast<double>(gpu_paint_facet_average_edge_length_ws(mesh, facet_idx));
    return static_cast<float>(total / static_cast<double>(mesh.facets_count()));
}

float gpu_paint_coarse_mesh_refine_scale(const TriangleMesh& mesh)
{
    const size_t facet_count = std::max<size_t>(mesh.facets_count(), 1u);
    if (facet_count <= 32u)
        return kGpuPaintLowFacetMeshRefineMaxScale;
    if (facet_count <= 128u)
        return 6.0f;
    if (facet_count <= 512u)
        return 4.0f;
    if (facet_count <= 4096u)
        return 2.0f;

    const float threshold = static_cast<float>(kGpuPaintLowFacetMeshRefineThreshold);
    const float scale = std::sqrt(threshold / static_cast<float>(facet_count));
    return std::clamp(scale, 1.0f, 2.0f);
}

float gpu_paint_mesh_micro_cell_target_size_ws(const TriangleMesh& mesh)
{
    const float mesh_extent = mesh.size().cast<float>().norm();
    const float average_edge = gpu_paint_mesh_average_edge_length_ws(mesh);
    const float mesh_scale_target = mesh_extent > 0.0f ? mesh_extent / kGpuPaintMicroCellMeshSizeDivisor : 0.0f;
    const float density_target = average_edge > 0.0f ? average_edge / kGpuPaintMicroCellAverageEdgeDivisor : 0.0f;
    const float base_target = std::max({ kGpuPaintMinMicroCellTargetSizeWs, mesh_scale_target, density_target });
    return std::max(kGpuPaintMinMicroCellTargetSizeWs, base_target / gpu_paint_coarse_mesh_refine_scale(mesh));
}

uint32_t gpu_paint_round_up_to_power_of_two(uint32_t value)
{
    if (value <= 1u)
        return 1u;
    --value;
    value |= value >> 1u;
    value |= value >> 2u;
    value |= value >> 4u;
    value |= value >> 8u;
    value |= value >> 16u;
    return value + 1u;
}

uint32_t gpu_paint_facet_micro_cell_subdivision_level(const TriangleMesh& mesh, size_t facet_idx, float target_cell_size_ws)
{
    if (target_cell_size_ws <= 0.0f)
        return 1u;
    const float max_edge = gpu_paint_facet_max_edge_length_ws(mesh, facet_idx);
    if (max_edge <= target_cell_size_ws)
        return 1u;
    const uint32_t raw_subdivision = static_cast<uint32_t>(std::ceil(max_edge / target_cell_size_ws));
    const uint32_t clamped = std::clamp<uint32_t>(raw_subdivision, 1u, kGpuPaintMaxMicroCellSubdivisionLevel);
    return std::min<uint32_t>(gpu_paint_round_up_to_power_of_two(clamped), kGpuPaintMaxMicroCellSubdivisionLevel);
}

} // namespace Slic3r::GUI
