#include "SurfacePaintJournal.hpp"

#include "SurfacePaintHierarchy.hpp"

#include <algorithm>

namespace Slic3r {

bool surface_paint_journal_micro_cell_key(uint32_t             facet_id,
                                          uint32_t             subdivision,
                                          uint32_t             local_u,
                                          uint32_t             local_v,
                                          bool                 flipped,
                                          SurfacePaintCellKey& out_key)
{
    if (subdivision == 0u || (subdivision & (subdivision - 1u)) != 0u ||
        local_u >= subdivision || local_v >= subdivision ||
        local_u + local_v >= subdivision)
        return false;

    uint16_t level = 0u;
    for (uint32_t value = subdivision; value > 1u; value >>= 1u)
        ++level;
    if (level > kSurfacePaintMaxLevel)
        return false;

    // Sum the integer grid coordinates of the three vertices. Dividing these
    // sums by 3*subdivision yields an exact interior point and therefore avoids
    // all boundary-owner ambiguity in surface_paint_lookup_cell_key().
    uint64_t sum_u = 0u;
    uint64_t sum_v = 0u;
    if (flipped) {
        if (local_u + local_v + 1u >= subdivision)
            return false;
        sum_u = uint64_t(local_u + 1u) + uint64_t(local_u + 1u) + uint64_t(local_u);
        sum_v = uint64_t(local_v) + uint64_t(local_v + 1u) + uint64_t(local_v + 1u);
    } else {
        sum_u = uint64_t(local_u) + uint64_t(local_u + 1u) + uint64_t(local_u);
        sum_v = uint64_t(local_v) + uint64_t(local_v) + uint64_t(local_v + 1u);
    }
    const uint64_t denominator = 3u * uint64_t(subdivision);
    if (sum_u + sum_v >= denominator)
        return false;

    SurfacePaintRationalBarycentric centroid;
    centroid.numerator = {denominator - sum_u - sum_v, sum_u, sum_v};
    centroid.denominator = denominator;
    return surface_paint_lookup_cell_key(facet_id, level, centroid, out_key);
}

bool SurfacePaintJournalPhysicalRef::operator==(const SurfacePaintJournalPhysicalRef& other) const
{
    return slot == other.slot && generation == other.generation && present == other.present;
}

const char* surface_paint_journal_result_name(SurfacePaintJournalResult result)
{
    switch (result) {
    case SurfacePaintJournalResult::Applied:            return "Applied";
    case SurfacePaintJournalResult::Updated:            return "Updated";
    case SurfacePaintJournalResult::NoChange:           return "NoChange";
    case SurfacePaintJournalResult::RevisionMismatch:   return "RevisionMismatch";
    case SurfacePaintJournalResult::OldValueMismatch:   return "OldValueMismatch";
    case SurfacePaintJournalResult::GenerationMismatch: return "GenerationMismatch";
    case SurfacePaintJournalResult::InvalidInput:       return "InvalidInput";
    case SurfacePaintJournalResult::Overflow:           return "Overflow";
    case SurfacePaintJournalResult::Failed:             return "Failed";
    default:                                            return "Unknown";
    }
}

SurfacePaintJournalResult SurfacePaintJournal::begin(const SurfacePaintRevision& revision, uint64_t capacity)
{
    reset();
    m_revision = revision;
    m_capacity = capacity;
    m_active = true;
    return SurfacePaintJournalResult::Applied;
}

SurfacePaintJournalResult SurfacePaintJournal::record(const SurfacePaintJournalMutation& mutation)
{
    return record(m_revision, mutation);
}

SurfacePaintJournalResult SurfacePaintJournal::record(
    const SurfacePaintRevision& revision,
    const SurfacePaintJournalMutation& mutation)
{
    if (!m_active)
        return SurfacePaintJournalResult::InvalidInput;
    if (m_failed)
        return SurfacePaintJournalResult::Failed;
    if (revision != m_revision)
        return SurfacePaintJournalResult::RevisionMismatch;
    if (!mutation_is_valid(mutation))
        return SurfacePaintJournalResult::InvalidInput;

    const auto existing = m_indices.find(mutation.key);
    if (existing == m_indices.end()) {
        if (mutation.old_header == mutation.new_header &&
            mutation.old_state == mutation.new_state &&
            mutation.old_child_version == mutation.new_child_version)
            return SurfacePaintJournalResult::NoChange;

        if (m_deltas.size() >= m_capacity) {
            m_failed = true;
            return SurfacePaintJournalResult::Overflow;
        }

        SurfacePaintJournalDelta delta;
        delta.key               = mutation.key;
        delta.kind              = mutation.kind;
        delta.old_header        = mutation.old_header;
        delta.new_header        = mutation.new_header;
        delta.old_state         = mutation.old_state;
        delta.new_state         = mutation.new_state;
        delta.old_child_version = mutation.old_child_version;
        delta.new_child_version = mutation.new_child_version;
        delta.stroke_seq        = m_revision.stroke_id;
        delta.domain_revision   = m_revision.domain_revision;
        delta.physical          = mutation.physical;
        m_indices.emplace(delta.key, m_deltas.size());
        m_deltas.emplace_back(delta);
        return SurfacePaintJournalResult::Applied;
    }

    SurfacePaintJournalDelta& delta = m_deltas[existing->second];
    if (delta.kind != mutation.kind || !values_match_current(delta, mutation))
        return SurfacePaintJournalResult::OldValueMismatch;
    if (delta.physical.present && mutation.physical.present && delta.physical != mutation.physical)
        return SurfacePaintJournalResult::GenerationMismatch;
    if (!delta.physical.present && mutation.physical.present)
        delta.physical = mutation.physical;
    if (delta.new_header == mutation.new_header &&
        delta.new_state == mutation.new_state &&
        delta.new_child_version == mutation.new_child_version)
        return SurfacePaintJournalResult::NoChange;

    delta.new_header        = mutation.new_header;
    delta.new_state         = mutation.new_state;
    delta.new_child_version = mutation.new_child_version;
    return SurfacePaintJournalResult::Updated;
}

std::vector<SurfacePaintJournalDelta> SurfacePaintJournal::rollback_deltas() const
{
    std::vector<SurfacePaintJournalDelta> result;
    result.reserve(m_deltas.size());
    for (auto it = m_deltas.rbegin(); it != m_deltas.rend(); ++it) {
        SurfacePaintJournalDelta rollback = *it;
        std::swap(rollback.old_header, rollback.new_header);
        std::swap(rollback.old_state, rollback.new_state);
        std::swap(rollback.old_child_version, rollback.new_child_version);
        result.emplace_back(rollback);
    }
    return result;
}

void SurfacePaintJournal::reset()
{
    m_revision = {};
    m_capacity = 0u;
    m_active = false;
    m_failed = false;
    m_deltas.clear();
    m_indices.clear();
}

bool SurfacePaintJournal::mutation_is_valid(const SurfacePaintJournalMutation& mutation)
{
    const bool valid_kind = mutation.kind == SurfacePaintJournalDeltaKind::Label ||
                            mutation.kind == SurfacePaintJournalDeltaKind::UniformOverride ||
                            mutation.kind == SurfacePaintJournalDeltaKind::ChildLink;
    const bool valid_physical = !mutation.physical.present ||
                                mutation.physical.slot != kSurfacePaintJournalInvalidSlot;
    return valid_kind && valid_physical &&
           surface_paint_cell_key_is_valid(mutation.key) &&
           surface_paint_state_is_valid(mutation.old_state) &&
           surface_paint_state_is_valid(mutation.new_state);
}

bool SurfacePaintJournal::values_match_current(
    const SurfacePaintJournalDelta& delta,
    const SurfacePaintJournalMutation& mutation)
{
    return delta.new_header == mutation.old_header &&
           delta.new_state == mutation.old_state &&
           delta.new_child_version == mutation.old_child_version;
}

} // namespace Slic3r
