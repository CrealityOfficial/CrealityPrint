#include "SurfacePaintStrokeCoverage.hpp"
#include "SurfacePaintCoverage.hpp"

#include <algorithm>
#include <limits>
#include <set>
#include <utility>

namespace Slic3r {
namespace {

uint32_t valid_sample_mask(uint8_t sample_count)
{
    return sample_count == 32u ? std::numeric_limits<uint32_t>::max() :
        ((uint32_t{1u} << sample_count) - 1u);
}

uint32_t popcount_u32(uint32_t value)
{
    uint32_t count = 0u;
    while (value != 0u) {
        value &= value - 1u;
        ++count;
    }
    return count;
}

} // namespace

bool surface_paint_stroke_coverage_contract_is_valid(
    const SurfacePaintStrokeCoverageContract& contract)
{
    return contract.contract_version == kSurfacePaintStrokeCoverageContractVersion &&
           contract.pattern_version != 0u && contract.sample_count > 0u &&
           contract.sample_count <= 32u &&
           surface_paint_precision_contract_is_valid(contract.precision);
}

const char* surface_paint_stroke_coverage_status_name(
    SurfacePaintStrokeCoverageStatus status)
{
    switch (status) {
    case SurfacePaintStrokeCoverageStatus::Success: return "success";
    case SurfacePaintStrokeCoverageStatus::InvalidContract: return "invalid_contract";
    case SurfacePaintStrokeCoverageStatus::InvalidUpdate: return "invalid_update";
    case SurfacePaintStrokeCoverageStatus::DuplicateUpdate: return "duplicate_update";
    case SurfacePaintStrokeCoverageStatus::OverlappingUpdate: return "overlapping_update";
    case SurfacePaintStrokeCoverageStatus::CrossSegmentLodConflict: return "cross_segment_lod_conflict";
    }
    return "unknown";
}

SurfacePaintStrokeCoverageAccumulator::SurfacePaintStrokeCoverageAccumulator(
    SurfacePaintStrokeCoverageContract contract)
    : m_contract(std::move(contract))
{
    if (!surface_paint_stroke_coverage_contract_is_valid(m_contract))
        m_report.status = SurfacePaintStrokeCoverageStatus::InvalidContract;
}

bool SurfacePaintStrokeCoverageAccumulator::apply_update(
    std::map<SurfacePaintCellKey, Entry>& entries,
    const SurfacePaintStrokeCoverageMaskUpdate& update,
    SurfacePaintStrokeCoverageStatus& status) const
{
    if (!surface_paint_cell_key_is_valid(update.key) ||
        !paint_footprint_relation_is_valid(update.relation) ||
        (update.sample_mask & ~valid_sample_mask(m_contract.sample_count)) != 0u ||
        (update.relation == PaintFootprintRelation::Outside && update.sample_mask != 0u)) {
        status = SurfacePaintStrokeCoverageStatus::InvalidUpdate;
        return false;
    }
    if (update.relation == PaintFootprintRelation::Outside)
        return true;

    auto exact = entries.find(update.key);
    for (auto item = entries.begin(); item != entries.end(); ++item) {
        if (item->first == update.key)
            continue;
        if (surface_paint_cell_is_ancestor(item->first, update.key)) {
            if (item->second.kind == EntryKind::Full)
                return true;
            status = SurfacePaintStrokeCoverageStatus::CrossSegmentLodConflict;
            return false;
        }
        if (surface_paint_cell_is_ancestor(update.key, item->first) &&
            update.relation == PaintFootprintRelation::Boundary) {
            status = SurfacePaintStrokeCoverageStatus::CrossSegmentLodConflict;
            return false;
        }
    }

    if (update.relation == PaintFootprintRelation::Inside) {
        if (exact != entries.end()) {
            exact->second.kind = EntryKind::Full;
            exact->second.sample_mask = valid_sample_mask(m_contract.sample_count);
        } else {
            entries.emplace(update.key,
                Entry{EntryKind::Full, valid_sample_mask(m_contract.sample_count)});
        }
        for (auto item = entries.begin(); item != entries.end();) {
            if (item->first != update.key &&
                surface_paint_cell_is_ancestor(update.key, item->first))
                item = entries.erase(item);
            else
                ++item;
        }
        return true;
    }

    if (exact != entries.end()) {
        if (exact->second.kind == EntryKind::BoundaryMask)
            exact->second.sample_mask |= update.sample_mask;
        return true;
    }
    entries.emplace(update.key, Entry{EntryKind::BoundaryMask, update.sample_mask});
    return true;
}

bool SurfacePaintStrokeCoverageAccumulator::append_segment(
    const std::vector<SurfacePaintStrokeCoverageMaskUpdate>& updates)
{
    if (!surface_paint_stroke_coverage_contract_is_valid(m_contract)) {
        m_report.status = SurfacePaintStrokeCoverageStatus::InvalidContract;
        return false;
    }

    std::set<SurfacePaintCellKey> keys;
    for (const SurfacePaintStrokeCoverageMaskUpdate& update : updates) {
        if (!surface_paint_cell_key_is_valid(update.key) ||
            !paint_footprint_relation_is_valid(update.relation)) {
            m_report.status = SurfacePaintStrokeCoverageStatus::InvalidUpdate;
            return false;
        }
        if (!keys.insert(update.key).second) {
            m_report.status = SurfacePaintStrokeCoverageStatus::DuplicateUpdate;
            return false;
        }
    }
    for (const SurfacePaintStrokeCoverageMaskUpdate& update : updates) {
        SurfacePaintCellKey ancestor = update.key;
        while (ancestor.level > 0u) {
            SurfacePaintCellKey parent;
            if (!surface_paint_parent_cell_key(ancestor, parent)) {
                m_report.status = SurfacePaintStrokeCoverageStatus::InvalidUpdate;
                return false;
            }
            if (keys.find(parent) != keys.end()) {
                m_report.status = SurfacePaintStrokeCoverageStatus::OverlappingUpdate;
                return false;
            }
            ancestor = parent;
        }
    }

    std::map<SurfacePaintCellKey, Entry> candidate = m_entries;
    SurfacePaintStrokeCoverageStatus status = SurfacePaintStrokeCoverageStatus::Success;
    if (candidate.empty()) {
        // A complete common-partition oracle already emits unique,
        // non-overlapping updates. Populate its first union in O(U log U)
        // instead of re-scanning every previously inserted entry, while the
        // validation above still proves the same grammar and atomicity.
        for (const SurfacePaintStrokeCoverageMaskUpdate& update : updates) {
            if ((update.sample_mask & ~valid_sample_mask(m_contract.sample_count)) != 0u ||
                (update.relation == PaintFootprintRelation::Outside &&
                 update.sample_mask != 0u)) {
                m_report.status = SurfacePaintStrokeCoverageStatus::InvalidUpdate;
                return false;
            }
            if (update.relation == PaintFootprintRelation::Outside)
                continue;
            const EntryKind kind = update.relation == PaintFootprintRelation::Inside ?
                EntryKind::Full : EntryKind::BoundaryMask;
            const uint32_t mask = kind == EntryKind::Full ?
                valid_sample_mask(m_contract.sample_count) : update.sample_mask;
            candidate.emplace(update.key, Entry{kind, mask});
        }
    } else {
        for (const SurfacePaintStrokeCoverageMaskUpdate& update : updates) {
            if (!apply_update(candidate, update, status)) {
                m_report.status = status;
                return false;
            }
        }
    }

    m_entries = std::move(candidate);
    ++m_report.accepted_segment_count;
    m_report.input_update_count += updates.size();
    for (const SurfacePaintStrokeCoverageMaskUpdate& update : updates) {
        if (update.relation == PaintFootprintRelation::Outside)
            ++m_report.outside_update_count;
        else if (update.relation == PaintFootprintRelation::Inside)
            ++m_report.inside_update_count;
        else
            ++m_report.boundary_update_count;
    }
    m_report.status = SurfacePaintStrokeCoverageStatus::Success;
    return true;
}

bool SurfacePaintStrokeCoverageAccumulator::finalize(
    std::vector<SurfacePaintHierarchyTerminalUpdate>& out_terminals,
    SurfacePaintStrokeCoverageReport& out_report) const
{
    if (!surface_paint_stroke_coverage_contract_is_valid(m_contract)) {
        out_report = m_report;
        out_report.status = SurfacePaintStrokeCoverageStatus::InvalidContract;
        return false;
    }
    std::vector<SurfacePaintHierarchyTerminalUpdate> terminals;
    terminals.reserve(m_entries.size());
    SurfacePaintStrokeCoverageReport report = m_report;
    report.full_entry_count = 0u;
    report.boundary_entry_count = 0u;
    for (const auto& item : m_entries) {
        SurfacePaintHierarchyTerminalUpdate terminal;
        terminal.key = item.first;
        if (item.second.kind == EntryKind::Full) {
            terminal.estimate.relation = PaintFootprintRelation::Inside;
            terminal.estimate.coverage_u16 = std::numeric_limits<uint16_t>::max();
            ++report.full_entry_count;
        } else {
            const uint32_t inside_count = popcount_u32(item.second.sample_mask);
            terminal.estimate.relation = PaintFootprintRelation::Boundary;
            terminal.estimate.coverage_u16 = static_cast<uint16_t>(
                (inside_count * std::numeric_limits<uint16_t>::max() +
                 m_contract.sample_count / 2u) / m_contract.sample_count);
            terminal.estimate.error_bound_u16 = m_contract.error_bound_u16;
            ++report.boundary_entry_count;
        }
        terminals.push_back(terminal);
    }
    uint64_t hash = 14695981039346656037ULL;
    const auto append = [&](uint64_t value, size_t bytes) {
        for (size_t byte_idx = 0u; byte_idx < bytes; ++byte_idx) {
            hash ^= static_cast<uint8_t>((value >> (8u * byte_idx)) & 0xffu);
            hash *= 1099511628211ULL;
        }
    };
    // The same bit mask can produce a different categorical write when its
    // sampling/error/threshold contract changes. Bind the complete frozen
    // decision contract into the logical evidence instead of hashing masks
    // alone.
    append(m_contract.contract_version, sizeof(m_contract.contract_version));
    append(m_contract.pattern_version, sizeof(m_contract.pattern_version));
    append(m_contract.sample_count, sizeof(m_contract.sample_count));
    append(m_contract.error_bound_u16, sizeof(m_contract.error_bound_u16));
    append(m_contract.precision.contract_version,
           sizeof(m_contract.precision.contract_version));
    append(m_contract.precision.max_lod, sizeof(m_contract.precision.max_lod));
    append(m_contract.precision.max_cells, sizeof(m_contract.precision.max_cells));
    append(surface_paint_quantize_coverage(
               m_contract.precision.coverage_commit_threshold),
           sizeof(uint16_t));
    append(static_cast<uint64_t>(m_entries.size()), sizeof(uint64_t));
    for (const auto& item : m_entries) {
        append(item.first.facet_id, sizeof(item.first.facet_id));
        append(item.first.level, sizeof(item.first.level));
        append(item.first.child_path, sizeof(item.first.child_path));
        append(static_cast<uint8_t>(item.second.kind), sizeof(uint8_t));
        append(item.second.sample_mask, sizeof(item.second.sample_mask));
    }
    report.logical_hash = hash;
    report.status = SurfacePaintStrokeCoverageStatus::Success;
    out_terminals = std::move(terminals);
    out_report = std::move(report);
    return true;
}

} // namespace Slic3r
