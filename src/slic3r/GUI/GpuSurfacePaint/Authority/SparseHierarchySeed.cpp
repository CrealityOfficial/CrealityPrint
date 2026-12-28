#include "SparseHierarchySeed.hpp"

#include "libslic3r/SurfacePaint/SurfacePaintWorkingState.hpp"

#include <array>
#include <limits>
#include <set>
#include <utility>

namespace Slic3r::GUI {
namespace {

bool power_of_two_level(uint32_t subdivision, uint16_t& out_level)
{
    if (subdivision == 0u ||
        (subdivision & (subdivision - 1u)) != 0u)
        return false;
    uint16_t level = 0u;
    while (subdivision > 1u) {
        subdivision >>= 1u;
        ++level;
    }
    if (level > kSurfacePaintMaxLevel)
        return false;
    out_level = level;
    return true;
}

bool explicit_cell_key(uint32_t facet_id,
                       uint32_t subdivision,
                       uint16_t level,
                       const GpuPaintDomainCellDesc& cell,
                       SurfacePaintCellKey& out_key)
{
    const auto local = gpu_paint_unpack_local_coord(cell.local_coord_packed);
    const uint64_t u = local[0];
    const uint64_t v = local[1];
    const bool flipped = gpu_paint_domain_cell_is_flipped(cell);
    if (u >= subdivision || v >= subdivision || u + v >= subdivision ||
        (flipped && u + v + 1u >= subdivision) ||
        (cell.local_flags & ~(GpuPaintDomainCellFlag_Boundary |
                              GpuPaintDomainCellFlag_Flipped)) != 0u)
        return false;

    // The centroid denominator is 3*N. Numerators below are the exact sum of
    // the three integer grid vertices, so lookup never consumes float geometry.
    const uint64_t denominator = 3u * static_cast<uint64_t>(subdivision);
    const uint64_t w1 = 3u * u + (flipped ? 2u : 1u);
    const uint64_t w2 = 3u * v + (flipped ? 2u : 1u);
    if (w1 + w2 >= denominator)
        return false;
    SurfacePaintRationalBarycentric centroid;
    centroid.numerator = {{denominator - w1 - w2, w1, w2}};
    centroid.denominator = denominator;
    return surface_paint_lookup_cell_key(facet_id, level, centroid, out_key);
}

} // namespace

const char* gpu_paint_sparse_hierarchy_seed_status_name(
    GpuPaintSparseHierarchySeedStatus status)
{
    switch (status) {
    case GpuPaintSparseHierarchySeedStatus::Success: return "success";
    case GpuPaintSparseHierarchySeedStatus::InvalidInput: return "invalid_input";
    case GpuPaintSparseHierarchySeedStatus::UnsupportedSubdivision:
        return "unsupported_subdivision";
    case GpuPaintSparseHierarchySeedStatus::InvalidDescriptor:
        return "invalid_descriptor";
    case GpuPaintSparseHierarchySeedStatus::InvalidState: return "invalid_state";
    case GpuPaintSparseHierarchySeedStatus::DuplicateLogicalCell:
        return "duplicate_logical_cell";
    case GpuPaintSparseHierarchySeedStatus::NodeBudgetExceeded:
        return "node_budget_exceeded";
    case GpuPaintSparseHierarchySeedStatus::BuildFailed: return "build_failed";
    }
    return "unknown";
}

GpuPaintSparseHierarchySeedStatus
gpu_paint_sparse_hierarchy_seed_from_explicit_domain(
    const std::vector<GpuPaintDomainFacetDesc>& facet_descs,
    const std::vector<GpuPaintDomainCellDesc>& cell_descs,
    const std::vector<uint32_t>& cell_states,
    size_t source_facet_count,
    size_t node_budget,
    SurfacePaintSparseHierarchy& out_hierarchy,
    GpuPaintSparseHierarchySeedReport& out_report)
{
    GpuPaintSparseHierarchySeedReport report;
    report.source_facet_count = source_facet_count;
    report.input_cell_count = cell_descs.size();
    const auto fail = [&](GpuPaintSparseHierarchySeedStatus status) {
        report.status = status;
        out_report = report;
        return status;
    };
    if (source_facet_count == 0u || facet_descs.size() != source_facet_count ||
        cell_descs.empty() || cell_states.size() != cell_descs.size() ||
        node_budget == 0u)
        return fail(GpuPaintSparseHierarchySeedStatus::InvalidInput);

    std::array<std::vector<SurfacePaintCellKey>, kSurfacePaintMaterialCount + 1u> keys_by_state;
    std::set<SurfacePaintCellKey> all_non_default_keys;
    std::set<uint32_t> touched_facets;
    for (size_t facet_id = 0u; facet_id < facet_descs.size(); ++facet_id) {
        const GpuPaintDomainFacetDesc& facet = facet_descs[facet_id];
        uint16_t level = 0u;
        if (!power_of_two_level(facet.subdivision_level, level))
            return fail(GpuPaintSparseHierarchySeedStatus::UnsupportedSubdivision);
        const uint64_t expected_cells =
            static_cast<uint64_t>(facet.subdivision_level) *
            facet.subdivision_level;
        const uint64_t end = static_cast<uint64_t>(facet.first_cell) +
            facet.cell_count;
        if (facet.cell_count != expected_cells || end > cell_descs.size())
            return fail(GpuPaintSparseHierarchySeedStatus::InvalidDescriptor);

        for (uint64_t cell_index = facet.first_cell; cell_index < end;
             ++cell_index) {
            const GpuPaintDomainCellDesc& cell = cell_descs[cell_index];
            if (cell.facet_id != facet_id)
                return fail(GpuPaintSparseHierarchySeedStatus::InvalidDescriptor);
            const uint32_t raw_state = cell_states[cell_index];
            if (raw_state > static_cast<uint32_t>(kSurfacePaintMaterialCount))
                return fail(GpuPaintSparseHierarchySeedStatus::InvalidState);
            SurfacePaintCellKey key;
            if (!explicit_cell_key(static_cast<uint32_t>(facet_id),
                                   facet.subdivision_level, level, cell, key))
                return fail(GpuPaintSparseHierarchySeedStatus::InvalidDescriptor);
            if (!all_non_default_keys.insert(key).second)
                return fail(GpuPaintSparseHierarchySeedStatus::DuplicateLogicalCell);
            if (raw_state == static_cast<uint32_t>(SurfacePaintState::Unpainted))
                continue;
            keys_by_state[raw_state].push_back(key);
            ++report.non_default_cell_count;
            touched_facets.insert(static_cast<uint32_t>(facet_id));
        }
    }

    SurfacePaintSparseHierarchy candidate;
    for (uint32_t raw_state = static_cast<uint32_t>(SurfacePaintState::Material1);
         raw_state <= static_cast<uint32_t>(kSurfacePaintMaterialCount);
         ++raw_state) {
        std::vector<SurfacePaintCellKey> coalesced;
        if (!surface_paint_coalesce_uniform_keys(
                keys_by_state[raw_state], coalesced))
            return fail(GpuPaintSparseHierarchySeedStatus::DuplicateLogicalCell);
        report.coalesced_uniform_write_count += coalesced.size();
        for (const SurfacePaintCellKey& key : coalesced) {
            if (!candidate.write_leaf(
                    key, static_cast<SurfacePaintState>(raw_state)))
                return fail(GpuPaintSparseHierarchySeedStatus::BuildFailed);
            if (candidate.explicit_node_count() > node_budget)
                return fail(GpuPaintSparseHierarchySeedStatus::NodeBudgetExceeded);
        }
    }
    for (uint32_t facet_id : touched_facets)
        candidate.collapse_uniform_subtree(surface_paint_root_cell_key(facet_id));
    if (candidate.explicit_node_count() > node_budget)
        return fail(GpuPaintSparseHierarchySeedStatus::NodeBudgetExceeded);

    const SurfacePaintHierarchySnapshot snapshot = candidate.snapshot();
    if (!surface_paint_hierarchy_snapshot_is_valid(snapshot))
        return fail(GpuPaintSparseHierarchySeedStatus::BuildFailed);
    report.touched_root_count = touched_facets.size();
    report.explicit_node_count = candidate.explicit_node_count();
    report.logical_hash =
        surface_paint_hierarchy_snapshot_logical_hash(snapshot);
    report.status = GpuPaintSparseHierarchySeedStatus::Success;
    out_hierarchy = std::move(candidate);
    out_report = report;
    return report.status;
}

} // namespace Slic3r::GUI
