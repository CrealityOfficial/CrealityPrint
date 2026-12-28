#ifndef slic3r_GUI_GpuPaintSparseHierarchySeed_hpp_
#define slic3r_GUI_GpuPaintSparseHierarchySeed_hpp_

// Exact CPU adapter from the current explicit micro-cell authority into the
// logical four-way dyadic hierarchy. The adapter owns no mesh pointer, GL name,
// Store revision, or physical sparse page. It accepts only power-of-two facet
// grids whose cell descriptors and complete categorical state array are proven
// exact by their owner; arbitrary TriangleSelector hidden trees are not inferred.

#include "../Geometry/Domain.hpp"

#include "libslic3r/SurfacePaint/SurfacePaintHierarchy.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace Slic3r::GUI {

enum class GpuPaintSparseHierarchySeedStatus : uint8_t
{
    Success = 0,
    InvalidInput,
    UnsupportedSubdivision,
    InvalidDescriptor,
    InvalidState,
    DuplicateLogicalCell,
    NodeBudgetExceeded,
    BuildFailed
};

const char* gpu_paint_sparse_hierarchy_seed_status_name(
    GpuPaintSparseHierarchySeedStatus status);

struct GpuPaintSparseHierarchySeedReport
{
    GpuPaintSparseHierarchySeedStatus status =
        GpuPaintSparseHierarchySeedStatus::Success;
    uint64_t source_facet_count = 0u;
    uint64_t input_cell_count = 0u;
    uint64_t non_default_cell_count = 0u;
    uint64_t coalesced_uniform_write_count = 0u;
    uint64_t touched_root_count = 0u;
    uint64_t explicit_node_count = 0u;
    uint64_t logical_hash = 0u;
};

// Reconstructs an exact categorical baseline from a complete explicit domain.
// Each cell centroid is mapped using exact rational barycentrics to the dyadic
// level log2(subdivision); same-state siblings are coalesced before mutation.
// Failure is atomic for out_hierarchy/out_report and never substitutes a source-
// facet summary for mixed cell state.
GpuPaintSparseHierarchySeedStatus
gpu_paint_sparse_hierarchy_seed_from_explicit_domain(
    const std::vector<GpuPaintDomainFacetDesc>& facet_descs,
    const std::vector<GpuPaintDomainCellDesc>& cell_descs,
    const std::vector<uint32_t>& cell_states,
    size_t source_facet_count,
    size_t node_budget,
    SurfacePaintSparseHierarchy& out_hierarchy,
    GpuPaintSparseHierarchySeedReport& out_report);

} // namespace Slic3r::GUI

#endif // slic3r_GUI_GpuPaintSparseHierarchySeed_hpp_
