// Implements CPU construction of the current explicit paint-domain records.
// Temporary adjacency maps are local to a build; only GpuPaintDomainBuildResult
// escapes. No result is uploaded or made authoritative by this module.
#include "DomainBuilder.hpp"

#include "libslic3r/TriangleMesh.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <unordered_map>
#include <vector>

namespace Slic3r::GUI {

namespace {
struct FacetGeometry {
    Vec3f v0 = Vec3f::Zero();
    Vec3f v1 = Vec3f::Zero();
    Vec3f v2 = Vec3f::Zero();
};

struct GridVertex {
    uint16_t u = 0;
    uint16_t v = 0;
};

struct LocalCellBuildDesc {
    std::array<GridVertex, 3> vertices {};
    uint16_t                  local_u = 0;
    uint16_t                  local_v = 0;
    uint16_t                  local_flags = GpuPaintDomainCellFlag_None;
    uint32_t                  cell_idx = 0;
};

struct FacetEdgeOwner {
    uint32_t   cell_idx = 0;
    GridVertex a {};
    GridVertex b {};
};

struct BoundaryEdgeRecord {
    uint32_t cell_idx = 0;
    uint32_t facet_idx = 0;
    Vec3f    midpoint = Vec3f::Zero();
};

uint64_t pack_sorted_u32_pair(uint32_t lhs, uint32_t rhs)
{
    const uint32_t lo = std::min(lhs, rhs);
    const uint32_t hi = std::max(lhs, rhs);
    return (static_cast<uint64_t>(lo) << 32) | static_cast<uint64_t>(hi);
}

uint32_t pack_grid_vertex(const GridVertex& vertex)
{
    return (static_cast<uint32_t>(vertex.u) << 16) | static_cast<uint32_t>(vertex.v);
}

uint64_t pack_local_edge(const GridVertex& lhs, const GridVertex& rhs)
{
    const uint32_t a = pack_grid_vertex(lhs);
    const uint32_t b = pack_grid_vertex(rhs);
    return pack_sorted_u32_pair(a, b);
}

FacetGeometry facet_geometry(const TriangleMesh& mesh, size_t facet_idx)
{
    FacetGeometry out;
    if (facet_idx >= mesh.facets_count())
        return out;

    const Vec3i32& face = mesh.its.indices[facet_idx];
    out.v0 = mesh.its.vertices[face[0]];
    out.v1 = mesh.its.vertices[face[1]];
    out.v2 = mesh.its.vertices[face[2]];
    return out;
}

void set_page_bbox(GpuPaintDomainPageDesc& page_desc, const TriangleMesh& mesh, size_t facet_idx)
{
    const FacetGeometry geom = facet_geometry(mesh, facet_idx);
    page_desc.bbox_min[0] = std::min({ geom.v0.x(), geom.v1.x(), geom.v2.x() });
    page_desc.bbox_min[1] = std::min({ geom.v0.y(), geom.v1.y(), geom.v2.y() });
    page_desc.bbox_min[2] = std::min({ geom.v0.z(), geom.v1.z(), geom.v2.z() });
    page_desc.bbox_max[0] = std::max({ geom.v0.x(), geom.v1.x(), geom.v2.x() });
    page_desc.bbox_max[1] = std::max({ geom.v0.y(), geom.v1.y(), geom.v2.y() });
    page_desc.bbox_max[2] = std::max({ geom.v0.z(), geom.v1.z(), geom.v2.z() });
}

Vec3f grid_vertex_position(
    const FacetGeometry& geometry,
    const GridVertex&    vertex,
    uint32_t             subdivision_level)
{
    const float inv_subdivision = subdivision_level > 0 ? 1.0f / static_cast<float>(subdivision_level) : 1.0f;
    const float bary_v = static_cast<float>(vertex.u) * inv_subdivision;
    const float bary_w = static_cast<float>(vertex.v) * inv_subdivision;
    const float bary_u = 1.0f - bary_v - bary_w;
    return geometry.v0 * bary_u + geometry.v1 * bary_v + geometry.v2 * bary_w;
}

int classify_facet_boundary_edge(const GridVertex& lhs, const GridVertex& rhs, uint32_t subdivision_level)
{
    if (lhs.v == 0u && rhs.v == 0u)
        return 0;
    if (lhs.u + lhs.v == subdivision_level && rhs.u + rhs.v == subdivision_level)
        return 1;
    if (lhs.u == 0u && rhs.u == 0u)
        return 2;
    return -1;
}

std::array<uint32_t, 2> facet_boundary_vertices(const Vec3i32& face, int boundary_edge_id)
{
    switch (boundary_edge_id) {
    case 0: return { static_cast<uint32_t>(face[0]), static_cast<uint32_t>(face[1]) };
    case 1: return { static_cast<uint32_t>(face[1]), static_cast<uint32_t>(face[2]) };
    case 2: return { static_cast<uint32_t>(face[0]), static_cast<uint32_t>(face[2]) };
    default: return { 0u, 0u };
    }
}

void append_neighbor(
    std::vector<std::vector<GpuPaintDomainNeighbor>>& adjacency,
    uint32_t                                          src_cell_idx,
    uint32_t                                          dst_cell_idx,
    uint32_t                                          flags)
{
    if (src_cell_idx >= adjacency.size() || dst_cell_idx >= adjacency.size() || src_cell_idx == dst_cell_idx)
        return;

    std::vector<GpuPaintDomainNeighbor>& neighbors = adjacency[src_cell_idx];
    for (GpuPaintDomainNeighbor& neighbor : neighbors) {
        if (neighbor.neighbor_cell_id != dst_cell_idx)
            continue;

        neighbor.flags |= flags;
        return;
    }

    neighbors.emplace_back(GpuPaintDomainNeighbor { dst_cell_idx, flags });
}

void build_facet_local_micro_cells(
    const TriangleMesh&                                                    mesh,
    size_t                                                                 facet_idx,
    uint32_t                                                               subdivision_level,
    GpuPaintDomainBuildResult&                                             result,
    std::vector<std::vector<GpuPaintDomainNeighbor>>&                      adjacency,
    std::unordered_map<uint64_t, std::vector<BoundaryEdgeRecord>>&         boundary_records_by_mesh_edge)
{
    const uint32_t global_facet_idx = static_cast<uint32_t>(facet_idx);
    const uint32_t first_cell = static_cast<uint32_t>(result.cell_descs.size());
    const FacetGeometry geometry = facet_geometry(mesh, facet_idx);
    const Vec3i32& face = mesh.its.indices[facet_idx];

    GpuPaintDomainFacetDesc facet_desc;
    facet_desc.mode = static_cast<uint32_t>(GpuPaintDomainMode::MicroCells);
    facet_desc.first_logical_page = global_facet_idx;
    facet_desc.logical_page_count = 1u;
    facet_desc.first_cell = first_cell;
    facet_desc.subdivision_level = subdivision_level;
    facet_desc.target_cell_size_ws = result.target_cell_size_ws;

    GpuPaintDomainPageDesc page_desc;
    page_desc.facet_id = global_facet_idx;
    page_desc.first_cell = first_cell;
    set_page_bbox(page_desc, mesh, facet_idx);

    std::vector<LocalCellBuildDesc> local_cells;
    local_cells.reserve(static_cast<size_t>(subdivision_level) * static_cast<size_t>(subdivision_level));

    auto append_cell = [&](const std::array<GridVertex, 3>& vertices, uint16_t local_u, uint16_t local_v, uint16_t local_flags) {
        const uint32_t cell_idx = static_cast<uint32_t>(result.cell_descs.size());
        GpuPaintDomainCellDesc cell_desc;
        cell_desc.facet_id = global_facet_idx;
        cell_desc.local_flags = local_flags;
        cell_desc.local_coord_packed = gpu_paint_pack_local_coord(local_u, local_v);
        result.cell_descs.emplace_back(cell_desc);
        adjacency.emplace_back();
        local_cells.emplace_back(LocalCellBuildDesc { vertices, local_u, local_v, local_flags, cell_idx });
    };

    for (uint32_t local_v = 0; local_v < subdivision_level; ++local_v) {
        for (uint32_t local_u = 0; local_u + local_v < subdivision_level; ++local_u) {
            const uint16_t packed_v = static_cast<uint16_t>(local_v);
            const uint16_t packed_u = static_cast<uint16_t>(local_u);
            append_cell(
                { GridVertex { packed_u, packed_v }, GridVertex { static_cast<uint16_t>(local_u + 1u), packed_v }, GridVertex { packed_u, static_cast<uint16_t>(local_v + 1u) } },
                packed_u,
                packed_v,
                GpuPaintDomainCellFlag_None);

            if (local_u + local_v + 1u < subdivision_level) {
                append_cell(
                    { GridVertex { static_cast<uint16_t>(local_u + 1u), packed_v }, GridVertex { static_cast<uint16_t>(local_u + 1u), static_cast<uint16_t>(local_v + 1u) }, GridVertex { packed_u, static_cast<uint16_t>(local_v + 1u) } },
                    packed_u,
                    packed_v,
                    GpuPaintDomainCellFlag_Flipped);
            }
        }
    }

    std::unordered_map<uint64_t, std::vector<FacetEdgeOwner>> facet_edge_map;
    facet_edge_map.reserve(local_cells.size() * 2);

    for (const LocalCellBuildDesc& cell : local_cells) {
        for (size_t edge_idx = 0; edge_idx < cell.vertices.size(); ++edge_idx) {
            const GridVertex& a = cell.vertices[edge_idx];
            const GridVertex& b = cell.vertices[(edge_idx + 1u) % cell.vertices.size()];
            facet_edge_map[pack_local_edge(a, b)].push_back(FacetEdgeOwner { cell.cell_idx, a, b });
        }
    }

    for (const auto& edge_entry : facet_edge_map) {
        const std::vector<FacetEdgeOwner>& owners = edge_entry.second;
        if (owners.size() >= 2u) {
            const uint32_t a = owners[0].cell_idx;
            const uint32_t b = owners[1].cell_idx;
            append_neighbor(adjacency, a, b, GpuPaintDomainNeighborFlag_None);
            append_neighbor(adjacency, b, a, GpuPaintDomainNeighborFlag_None);
            continue;
        }

        if (owners.empty())
            continue;

        const FacetEdgeOwner& owner = owners.front();
        const int boundary_edge_id = classify_facet_boundary_edge(owner.a, owner.b, subdivision_level);
        if (boundary_edge_id < 0)
            continue;

        result.cell_descs[owner.cell_idx].local_flags = static_cast<uint16_t>(
            result.cell_descs[owner.cell_idx].local_flags | GpuPaintDomainCellFlag_Boundary);

        const std::array<uint32_t, 2> mesh_edge_vertices = facet_boundary_vertices(face, boundary_edge_id);
        const uint64_t mesh_edge_key = pack_sorted_u32_pair(mesh_edge_vertices[0], mesh_edge_vertices[1]);
        const Vec3f midpoint = (grid_vertex_position(geometry, owner.a, subdivision_level) +
                                grid_vertex_position(geometry, owner.b, subdivision_level)) * 0.5f;
        boundary_records_by_mesh_edge[mesh_edge_key].push_back(
            BoundaryEdgeRecord { owner.cell_idx, global_facet_idx, midpoint });
    }

    facet_desc.cell_count = static_cast<uint32_t>(result.cell_descs.size()) - first_cell;
    page_desc.cell_count = facet_desc.cell_count;
    result.facet_descs.emplace_back(facet_desc);
    result.page_descs.emplace_back(page_desc);
}

void connect_cross_facet_micro_cell_neighbors(
    std::vector<std::vector<GpuPaintDomainNeighbor>>&              adjacency,
    const std::unordered_map<uint64_t, std::vector<BoundaryEdgeRecord>>& boundary_records_by_mesh_edge)
{
    for (const auto& boundary_entry : boundary_records_by_mesh_edge) {
        const std::vector<BoundaryEdgeRecord>& records = boundary_entry.second;
        if (records.size() < 2u)
            continue;

        for (size_t record_idx = 0; record_idx < records.size(); ++record_idx) {
            const BoundaryEdgeRecord& source = records[record_idx];
            float best_distance_sq = std::numeric_limits<float>::max();
            int best_record_idx = -1;
            for (size_t candidate_idx = 0; candidate_idx < records.size(); ++candidate_idx) {
                if (candidate_idx == record_idx)
                    continue;

                const BoundaryEdgeRecord& candidate = records[candidate_idx];
                if (candidate.facet_idx == source.facet_idx)
                    continue;

                const float distance_sq = (candidate.midpoint - source.midpoint).squaredNorm();
                if (distance_sq < best_distance_sq) {
                    best_distance_sq = distance_sq;
                    best_record_idx = static_cast<int>(candidate_idx);
                }
            }

            if (best_record_idx < 0)
                continue;

            append_neighbor(
                adjacency,
                source.cell_idx,
                records[static_cast<size_t>(best_record_idx)].cell_idx,
                GpuPaintDomainNeighborFlag_CrossFacet);
        }
    }
}

void finalize_neighbor_ranges(
    GpuPaintDomainBuildResult&                        result,
    const std::vector<std::vector<GpuPaintDomainNeighbor>>& adjacency)
{
    result.neighbors.clear();
    result.neighbors.reserve(adjacency.size() * 3u);

    uint32_t neighbor_offset = 0;
    for (size_t cell_idx = 0; cell_idx < result.cell_descs.size(); ++cell_idx) {
        GpuPaintDomainCellDesc& cell_desc = result.cell_descs[cell_idx];
        cell_desc.first_neighbor = neighbor_offset;
        cell_desc.neighbor_count = static_cast<uint16_t>(std::min<size_t>(adjacency[cell_idx].size(), std::numeric_limits<uint16_t>::max()));
        for (size_t neighbor_idx = 0; neighbor_idx < cell_desc.neighbor_count; ++neighbor_idx)
            result.neighbors.emplace_back(adjacency[cell_idx][neighbor_idx]);
        neighbor_offset += cell_desc.neighbor_count;
    }

    for (GpuPaintDomainPageDesc& page_desc : result.page_descs) {
        if (page_desc.cell_count == 0u || page_desc.first_cell >= result.cell_descs.size()) {
            page_desc.first_neighbor = 0u;
            continue;
        }

        page_desc.first_neighbor = result.cell_descs[page_desc.first_cell].first_neighbor;
    }
}

} // namespace

GpuPaintDomainBuildResult build_facet_compat_domain(const TriangleMesh& mesh)
{
    GpuPaintDomainBuildResult result;
    result.mode = GpuPaintDomainMode::FacetCompat;

    const size_t facet_count = mesh.facets_count();
    const std::vector<Vec3i32> face_neighbors = its_face_neighbors(mesh.its);

    result.facet_descs.reserve(facet_count);
    result.page_descs.reserve(facet_count);
    result.cell_descs.reserve(facet_count);

    uint32_t neighbor_offset = 0;
    for (size_t facet_idx = 0; facet_idx < facet_count; ++facet_idx) {
        const uint32_t facet_id = static_cast<uint32_t>(facet_idx);
        const Vec3i32 neighbors = facet_idx < face_neighbors.size() ? face_neighbors[facet_idx] : Vec3i32(-1, -1, -1);

        GpuPaintDomainFacetDesc facet_desc;
        facet_desc.mode = static_cast<uint32_t>(GpuPaintDomainMode::FacetCompat);
        facet_desc.first_logical_page = facet_id;
        facet_desc.logical_page_count = 1;
        facet_desc.first_cell = facet_id;
        facet_desc.cell_count = 1;
        facet_desc.subdivision_level = 1;
        facet_desc.target_cell_size_ws = gpu_paint_facet_average_edge_length_ws(mesh, facet_idx);

        GpuPaintDomainPageDesc page_desc;
        page_desc.facet_id = facet_id;
        page_desc.first_cell = facet_id;
        page_desc.cell_count = 1;
        page_desc.first_neighbor = neighbor_offset;
        set_page_bbox(page_desc, mesh, facet_idx);

        GpuPaintDomainCellDesc cell_desc;
        cell_desc.facet_id = facet_id;
        cell_desc.first_neighbor = neighbor_offset;
        cell_desc.local_coord_packed = gpu_paint_pack_local_coord(0u, 0u);

        uint16_t neighbor_count = 0;
        bool boundary = false;
        for (int edge_idx = 0; edge_idx < 3; ++edge_idx) {
            const int neighbor_facet_idx = neighbors[edge_idx];
            if (neighbor_facet_idx < 0) {
                boundary = true;
                continue;
            }

            result.neighbors.emplace_back(GpuPaintDomainNeighbor {
                static_cast<uint32_t>(neighbor_facet_idx),
                GpuPaintDomainNeighborFlag_CrossFacet
            });
            ++neighbor_count;
            ++neighbor_offset;
        }

        cell_desc.neighbor_count = neighbor_count;
        if (boundary)
            cell_desc.local_flags = static_cast<uint16_t>(cell_desc.local_flags | GpuPaintDomainCellFlag_Boundary);

        result.facet_descs.emplace_back(facet_desc);
        result.page_descs.emplace_back(page_desc);
        result.cell_descs.emplace_back(cell_desc);
    }

    if (!result.facet_descs.empty())
        result.target_cell_size_ws = result.facet_descs.front().target_cell_size_ws;

    return result;
}

GpuPaintDomainBuildResult build_micro_cell_domain(const TriangleMesh& mesh)
{
    GpuPaintDomainBuildResult result;
    result.mode = GpuPaintDomainMode::MicroCells;
    result.target_cell_size_ws = gpu_paint_mesh_micro_cell_target_size_ws(mesh);

    const size_t facet_count = mesh.facets_count();
    result.facet_descs.reserve(facet_count);
    result.page_descs.reserve(facet_count);

    std::vector<std::vector<GpuPaintDomainNeighbor>> adjacency;
    std::unordered_map<uint64_t, std::vector<BoundaryEdgeRecord>> boundary_records_by_mesh_edge;

    for (size_t facet_idx = 0; facet_idx < facet_count; ++facet_idx) {
        const uint32_t subdivision_level = gpu_paint_facet_micro_cell_subdivision_level(mesh, facet_idx, result.target_cell_size_ws);
        build_facet_local_micro_cells(
            mesh,
            facet_idx,
            subdivision_level,
            result,
            adjacency,
            boundary_records_by_mesh_edge);
    }

    connect_cross_facet_micro_cell_neighbors(adjacency, boundary_records_by_mesh_edge);
    finalize_neighbor_ranges(result, adjacency);
    return result;
}

GpuPaintDomainBuildResult build_domain_from_mesh(const TriangleMesh& mesh, GpuPaintDomainMode requested_mode)
{
    switch (requested_mode) {
    case GpuPaintDomainMode::FacetCompat:
        return build_facet_compat_domain(mesh);
    case GpuPaintDomainMode::MicroCells:
        return build_micro_cell_domain(mesh);
    case GpuPaintDomainMode::Disabled:
    default:
        return {};
    }
}

} // namespace Slic3r::GUI
