#ifndef slic3r_SurfacePaintStrokeCoverage_hpp_
#define slic3r_SurfacePaintStrokeCoverage_hpp_

#include "SurfacePaintWorkingState.hpp"

#include <cstdint>
#include <map>
#include <vector>

namespace Slic3r {

inline constexpr uint32_t kSurfacePaintStrokeCoverageContractVersion = 1u;

// Frozen categorical sampling contract for one stroke. sample_mask bit N is
// the deterministic barycentric sample N within a logical boundary cell. The
// mask represents the union of continuous brush footprints; it is not a GPU
// subgroup ballot and therefore remains stable across workgroup partitioning.
struct SurfacePaintStrokeCoverageContract
{
    uint32_t contract_version = kSurfacePaintStrokeCoverageContractVersion;
    uint32_t pattern_version = 1u;
    uint8_t  sample_count = 16u;
    uint16_t error_bound_u16 = 0u;
    PaintPrecisionContract precision;
};

bool surface_paint_stroke_coverage_contract_is_valid(
    const SurfacePaintStrokeCoverageContract& contract);

struct SurfacePaintStrokeCoverageMaskUpdate
{
    SurfacePaintCellKey key;
    PaintFootprintRelation relation = PaintFootprintRelation::Invalid;
    uint32_t sample_mask = 0u;
};

enum class SurfacePaintStrokeCoverageStatus : uint8_t
{
    Success = 0,
    InvalidContract,
    InvalidUpdate,
    DuplicateUpdate,
    OverlappingUpdate,
    CrossSegmentLodConflict
};

const char* surface_paint_stroke_coverage_status_name(
    SurfacePaintStrokeCoverageStatus status);

struct SurfacePaintStrokeCoverageReport
{
    SurfacePaintStrokeCoverageStatus status = SurfacePaintStrokeCoverageStatus::Success;
    uint64_t accepted_segment_count = 0u;
    uint64_t input_update_count = 0u;
    uint64_t outside_update_count = 0u;
    uint64_t inside_update_count = 0u;
    uint64_t boundary_update_count = 0u;
    uint64_t full_entry_count = 0u;
    uint64_t boundary_entry_count = 0u;
    uint64_t logical_hash = 0u;
};

// CPU reference for full-stroke categorical coverage union. The owner appends
// one complete, non-overlapping terminal partition per continuous brush segment.
// Inside marks a complete logical region, Outside contributes nothing, and
// Boundary ORs its deterministic sample bits. A full ancestor dominates every
// descendant; boundary ancestor/descendant conflicts are rejected because one
// sample lattice cannot be reinterpreted at another LOD without resampling.
//
// append_segment is failure-atomic. finalize emits a canonical non-overlapping
// terminal set suitable for surface_paint_apply_working_state_batch(). Repeated
// equal segments are idempotent, segment order cannot alter the result, and no
// mesh pointer, GPU page, GL name, or committed state is retained.
class SurfacePaintStrokeCoverageAccumulator
{
public:
    explicit SurfacePaintStrokeCoverageAccumulator(
        SurfacePaintStrokeCoverageContract contract);

    const SurfacePaintStrokeCoverageContract& contract() const { return m_contract; }
    const SurfacePaintStrokeCoverageReport& report() const { return m_report; }

    bool append_segment(
        const std::vector<SurfacePaintStrokeCoverageMaskUpdate>& updates);

    bool finalize(
        std::vector<SurfacePaintHierarchyTerminalUpdate>& out_terminals,
        SurfacePaintStrokeCoverageReport& out_report) const;

private:
    enum class EntryKind : uint8_t { Full = 0, BoundaryMask = 1 };
    struct Entry
    {
        EntryKind kind = EntryKind::BoundaryMask;
        uint32_t sample_mask = 0u;
    };

    bool apply_update(
        std::map<SurfacePaintCellKey, Entry>& entries,
        const SurfacePaintStrokeCoverageMaskUpdate& update,
        SurfacePaintStrokeCoverageStatus& status) const;

    SurfacePaintStrokeCoverageContract m_contract;
    SurfacePaintStrokeCoverageReport m_report;
    std::map<SurfacePaintCellKey, Entry> m_entries;
};

} // namespace Slic3r

#endif // slic3r_SurfacePaintStrokeCoverage_hpp_
