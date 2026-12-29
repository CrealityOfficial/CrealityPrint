#ifndef slic3r_GUI_GpuPaintDomain_hpp_
#define slic3r_GUI_GpuPaintDomain_hpp_

// Module contract:
// Defines the current CPU/GPU wire representation of the mesh-derived paint
// domain and pure coordinate/seed mapping helpers. The records are logical data,
// not OpenGL resource owners. Their field order and scalar widths are consumed by
// compute shaders; any layout change must update the shader decoder, tests, and
// paint contract version together.

#include "libslic3r/Point.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace Slic3r {
class TriangleMesh;
}

namespace Slic3r::GUI {

// Selects the physical representation used by the current runtime. Disabled is
// never a valid built domain. SourceFacetImplicit derives one cell per source
// facet without descriptor storage; the other modes use explicit records.
enum class GpuPaintDomainMode : uint32_t {
    Disabled = 0,
    FacetCompat = 1,
    MicroCells = 2,
    SourceFacetImplicit = 3,
    HybridOnDemand = 4
};

inline const char* gpu_paint_domain_mode_name(GpuPaintDomainMode mode)
{
    switch (mode) {
    case GpuPaintDomainMode::Disabled:    return "disabled";
    case GpuPaintDomainMode::FacetCompat: return "facet_compat";
    case GpuPaintDomainMode::MicroCells:  return "micro_cells";
    case GpuPaintDomainMode::SourceFacetImplicit:
        return "source_facet_implicit";
    case GpuPaintDomainMode::HybridOnDemand:
        return "hybrid_on_demand";
    default:                              return "unknown";
    }
}

inline bool gpu_paint_domain_mode_uses_implicit_source_facets(GpuPaintDomainMode mode)
{
    return mode == GpuPaintDomainMode::SourceFacetImplicit;
}

enum : uint16_t {
    GpuPaintDomainCellFlag_None     = 0u,
    GpuPaintDomainCellFlag_Boundary = 1u << 0,
    GpuPaintDomainCellFlag_Flipped  = 1u << 1
};

enum : uint32_t {
    GpuPaintDomainNeighborFlag_None       = 0u,
    GpuPaintDomainNeighborFlag_CrossFacet = 1u << 0
};

inline uint32_t gpu_paint_pack_local_coord(uint16_t u, uint16_t v)
{
    return (static_cast<uint32_t>(u) << 16) | static_cast<uint32_t>(v);
}

inline std::array<uint16_t, 2> gpu_paint_unpack_local_coord(uint32_t packed)
{
    return {
        static_cast<uint16_t>((packed >> 16) & 0xffffu),
        static_cast<uint16_t>(packed & 0xffffu)
    };
}

// CPU/GPU wire records. These types contain fixed-width scalars only so the C++
// uploader and std430 shader decoders can share a stable word layout. Indices are
// logical offsets into vectors/buffers owned by a build result or mesh resource;
// they are never persistent GPU buffer handles or physical allocation addresses.
struct GpuPaintDomainFacetDesc {
    uint32_t mode                = static_cast<uint32_t>(GpuPaintDomainMode::Disabled);
    uint32_t first_logical_page  = 0;
    uint32_t logical_page_count  = 0;
    uint32_t first_cell          = 0;
    uint32_t cell_count          = 0;
    uint32_t subdivision_level   = 1;
    uint32_t reserved0           = 0;
    uint32_t reserved1           = 0;
    float    target_cell_size_ws = 0.0f;
};

struct GpuPaintDomainPageDesc {
    uint32_t facet_id       = 0;
    uint32_t first_cell     = 0;
    uint32_t cell_count     = 0;
    uint32_t first_neighbor = 0;
    float    bbox_min[4]    = { 0.0f, 0.0f, 0.0f, 0.0f };
    float    bbox_max[4]    = { 0.0f, 0.0f, 0.0f, 0.0f };
};

struct GpuPaintDomainCellDesc {
    uint32_t facet_id           = 0;
    uint32_t first_neighbor     = 0;
    uint16_t neighbor_count     = 0;
    uint16_t local_flags        = GpuPaintDomainCellFlag_None;
    uint32_t local_coord_packed = 0;
    uint32_t reserved0          = 0;
};

struct GpuPaintDomainNeighbor {
    uint32_t neighbor_cell_id = 0;
    uint32_t flags            = GpuPaintDomainNeighborFlag_None;
};

// Owns one complete CPU-side domain build. A successful result keeps every index
// valid for the lifetime of these vectors. Callers move/copy the records into a
// mesh resource; this object neither uploads data nor owns a GL context.
struct GpuPaintDomainBuildResult {
    GpuPaintDomainMode                    mode = GpuPaintDomainMode::Disabled;
    float                                 target_cell_size_ws = 0.0f;
    std::vector<GpuPaintDomainFacetDesc>  facet_descs;
    std::vector<GpuPaintDomainPageDesc>   page_descs;
    std::vector<GpuPaintDomainCellDesc>   cell_descs;
    std::vector<GpuPaintDomainNeighbor>   neighbors;

    bool valid() const
    {
        return mode != GpuPaintDomainMode::Disabled &&
               facet_descs.size() == page_descs.size() &&
               !facet_descs.empty() &&
               !cell_descs.empty();
    }
};

// Transient geometric view of one logical cell in source-facet barycentric space.
// It is computed on demand and is not part of the GPU wire layout.
struct GpuPaintDomainCellTriangle {
    std::array<Vec3f, 3> barycentric = { Vec3f::Zero(), Vec3f::Zero(), Vec3f::Zero() };
};

// Shared sizing constants. The builder and Phase 0 preflight must consume the
// same values so budget decisions describe the domain that will actually be
// built, including the low-facet refinement policy and power-of-two cap.
inline constexpr float    kGpuPaintMinMicroCellTargetSizeWs     = 0.001f;
inline constexpr float    kGpuPaintMicroCellMeshSizeDivisor     = 64.0f;
inline constexpr float    kGpuPaintMicroCellAverageEdgeDivisor  = 8.0f;
inline constexpr size_t   kGpuPaintLowFacetMeshRefineThreshold  = 16384u;
inline constexpr float    kGpuPaintLowFacetMeshRefineMaxScale   = 8.0f;
inline constexpr uint32_t kGpuPaintMaxMicroCellSubdivisionLevel = 128u;

// Returns normalized barycentrics using the shader's non-negative clamp and
// deterministic degenerate fallback. This helper is header-only so CPU tests,
// the Gizmo bridge, and GUI runtime code share one formula without a GL link.
inline Vec3f gpu_paint_normalize_seed_barycentric(Vec3f barycentric)
{
    constexpr float kEpsilon = 1.0e-5f;
    barycentric.x() = std::max(0.0f, barycentric.x());
    barycentric.y() = std::max(0.0f, barycentric.y());
    barycentric.z() = std::max(0.0f, barycentric.z());
    const float sum = barycentric.x() + barycentric.y() + barycentric.z();
    return sum <= kEpsilon ? Vec3f(1.0f, 0.0f, 0.0f) : barycentric / sum;
}

inline uint32_t gpu_paint_domain_subdivision_level(const GpuPaintDomainFacetDesc& facet_desc)
{
    return facet_desc.subdivision_level > 0 ? facet_desc.subdivision_level : 1u;
}

inline bool gpu_paint_domain_cell_is_flipped(const GpuPaintDomainCellDesc& cell_desc)
{
    return (cell_desc.local_flags & GpuPaintDomainCellFlag_Flipped) != 0u;
}

// Reconstructs a cell triangle from one matching facet/cell descriptor pair.
// The caller must provide records from the same build result.
GpuPaintDomainCellTriangle gpu_paint_domain_cell_triangle(
    const GpuPaintDomainFacetDesc& facet_desc,
    const GpuPaintDomainCellDesc&  cell_desc);

// Converts a mesh-local hit point to normalized source-facet barycentrics.
// Returns false for an invalid facet index or degenerate triangle and leaves the
// output unsuitable for seed lookup.
bool gpu_paint_compute_facet_barycentric(
    const TriangleMesh& mesh,
    size_t              facet_idx,
    const Vec3f&        hit,
    Vec3f&              out_barycentric);

// Maps normalized barycentrics to the deterministic logical cell containing the
// hit. Returns -1 when descriptors, facet index, or cell range are invalid. This
// pure CPU reference must remain equivalent to the shader-side seed convention.
inline int gpu_paint_map_seed_cell_id(
    const std::vector<GpuPaintDomainFacetDesc>& facet_descs,
    const std::vector<GpuPaintDomainCellDesc>&  cell_descs,
    size_t                                      facet_idx,
    const Vec3f&                                barycentric)
{
    constexpr float kLookupEpsilon = 1.0e-5f;
    if (facet_idx >= facet_descs.size())
        return -1;

    const GpuPaintDomainFacetDesc& facet_desc = facet_descs[facet_idx];
    const uint32_t subdivision = gpu_paint_domain_subdivision_level(facet_desc);
    if (facet_desc.cell_count == 0 || facet_desc.first_cell >= cell_descs.size())
        return -1;

    const size_t available_cells = cell_descs.size() - facet_desc.first_cell;
    const uint64_t expected_cell_count = static_cast<uint64_t>(subdivision) * static_cast<uint64_t>(subdivision);
    if (expected_cell_count != facet_desc.cell_count || expected_cell_count > available_cells)
        return -1;
    const uint32_t cell_count = facet_desc.cell_count;

    // Cell ordering is row-major over barycentric (u=weight of v1, v=weight
    // of v2). Each row has 2*N-row cells: every grid quad contributes a normal
    // then flipped triangle except the final triangle in that row. The strict
    // `> 1` tie-break is the shader contract for points on the diagonal.
    const Vec3f normalized = gpu_paint_normalize_seed_barycentric(barycentric);
    const float scaled_u = std::clamp(
        normalized.y() * static_cast<float>(subdivision),
        0.0f,
        static_cast<float>(subdivision) - kLookupEpsilon);
    const float scaled_v = std::clamp(
        normalized.z() * static_cast<float>(subdivision),
        0.0f,
        static_cast<float>(subdivision) - kLookupEpsilon);
    const uint32_t row = std::min<uint32_t>(
        static_cast<uint32_t>(std::floor(scaled_v)), subdivision - 1u);
    const uint32_t col_limit = std::max<uint32_t>(subdivision - row, 1u);
    const uint32_t col = std::min<uint32_t>(
        static_cast<uint32_t>(std::floor(scaled_u)), col_limit - 1u);
    const float frac_u = scaled_u - static_cast<float>(col);
    const float frac_v = scaled_v - static_cast<float>(row);
    const uint32_t row_start = row * (2u * subdivision - row);
    uint32_t local_offset = 2u * col;
    if (col + row + 1u < subdivision && (frac_u + frac_v) > 1.0f)
        ++local_offset;

    const uint32_t local_cell = std::min(row_start + local_offset, cell_count - 1u);
    return static_cast<int>(facet_desc.first_cell + local_cell);
}

// Shared builder/preflight sizing contract. Definitions live in
// GpuPaintDomain.cpp because they inspect TriangleMesh geometry; callers borrow
// the mesh only for the duration of each pure calculation and receive no GL or
// committed-state ownership.
float gpu_paint_facet_average_edge_length_ws(const TriangleMesh& mesh, size_t facet_idx);
float gpu_paint_facet_max_edge_length_ws(const TriangleMesh& mesh, size_t facet_idx);
float gpu_paint_mesh_average_edge_length_ws(const TriangleMesh& mesh);
float gpu_paint_coarse_mesh_refine_scale(const TriangleMesh& mesh);
float gpu_paint_mesh_micro_cell_target_size_ws(const TriangleMesh& mesh);
uint32_t gpu_paint_round_up_to_power_of_two(uint32_t value);
uint32_t gpu_paint_facet_micro_cell_subdivision_level(
    const TriangleMesh& mesh,
    size_t              facet_idx,
    float               target_cell_size_ws);

} // namespace Slic3r::GUI

#endif // slic3r_GUI_GpuPaintDomain_hpp_
