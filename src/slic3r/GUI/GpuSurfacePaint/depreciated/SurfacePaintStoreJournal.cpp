#include "SurfacePaintStore.hpp"

#include <limits>
#include <set>
#include <utility>

namespace Slic3r {

SurfacePaintStoreResult SurfacePaintStore::apply_journal(
    const SurfacePaintStoreRevision&            expected_revision,
    SurfacePaintVolumeId                         volume_id,
    uint64_t                                     stroke_seq,
    const std::vector<SurfacePaintJournalDelta>& deltas,
    uint64_t                                     expected_logical_hash,
    uint64_t&                                    out_logical_hash,
    bool                                         advance_revision_on_no_change)
{
    if (expected_revision != m_revision)
        return SurfacePaintStoreResult::RevisionMismatch;
    if (volume_id == kSurfacePaintInvalidVolumeId)
        return SurfacePaintStoreResult::InvalidInput;

    const VolumeMap::const_iterator current_volume = m_volumes.find(volume_id);
    if (current_volume == m_volumes.end())
        return SurfacePaintStoreResult::VolumeNotFound;

    // Validate the complete wire transaction before allocating or mutating a
    // candidate. Strict logical-key order rejects duplicate keys, while the
    // ancestor checks reject ambiguous mixed-LOD writes independent of GPU
    // append order or physical residency.
    std::set<SurfacePaintCellKey> accepted_keys;
    SurfacePaintCellKey          previous_key;
    bool                         has_previous = false;
    for (const SurfacePaintJournalDelta& delta : deltas) {
        if (delta.kind != SurfacePaintJournalDeltaKind::Label ||
            !surface_paint_cell_key_is_valid(delta.key) ||
            !surface_paint_state_is_valid(delta.old_state) ||
            !surface_paint_state_is_valid(delta.new_state) ||
            delta.stroke_seq != stroke_seq ||
            delta.domain_revision != expected_revision.domain_revision ||
            delta.old_header != delta.new_header ||
            delta.old_child_version != delta.new_child_version)
            return SurfacePaintStoreResult::InvalidInput;
        if (delta.key.facet_id >= current_volume->second.facet_count)
            return SurfacePaintStoreResult::FacetOutOfRange;
        if (has_previous && !(previous_key < delta.key))
            return SurfacePaintStoreResult::JournalOrderRejected;

        SurfacePaintCellKey ancestor = delta.key;
        while (ancestor.level > 0u) {
            SurfacePaintCellKey parent;
            if (!surface_paint_parent_cell_key(ancestor, parent))
                return SurfacePaintStoreResult::InvalidInput;
            if (accepted_keys.count(parent) != 0u)
                return SurfacePaintStoreResult::JournalOrderRejected;
            ancestor = parent;
        }
        accepted_keys.insert(delta.key);
        previous_key = delta.key;
        has_previous = true;
    }

    SurfacePaintStore candidate = *this;
    VolumeRecord&     volume    = candidate.m_volumes.find(volume_id)->second;
    bool              changed   = false;
    for (const SurfacePaintJournalDelta& delta : deltas) {
        SurfacePaintState old_state = SurfacePaintState::Invalid;
        if (!volume.hierarchy.resolve_visible_state(delta.key, old_state) || old_state != delta.old_state)
            return SurfacePaintStoreResult::JournalOldValueMismatch;
        if (delta.old_state == delta.new_state)
            continue;
        if (!volume.hierarchy.write_leaf(delta.key, delta.new_state))
            return SurfacePaintStoreResult::HierarchyRejected;
        changed = true;
    }

    if (changed || advance_revision_on_no_change) {
        if (candidate.m_revision.commit_revision == std::numeric_limits<uint64_t>::max())
            return SurfacePaintStoreResult::InvalidInput;
        ++candidate.m_revision.commit_revision;
    }
    if (!candidate.within_budget(candidate.memory_usage()))
        return SurfacePaintStoreResult::BudgetExceeded;

    const SurfacePaintStoreSnapshot candidate_snapshot = candidate.snapshot();
    if (candidate_snapshot.logical_hash != surface_paint_store_logical_hash(candidate_snapshot) ||
        candidate_snapshot.logical_hash != expected_logical_hash)
        return SurfacePaintStoreResult::LogicalHashMismatch;

    out_logical_hash = candidate_snapshot.logical_hash;
    if (!changed && !advance_revision_on_no_change)
        return SurfacePaintStoreResult::NoChange;
    *this = std::move(candidate);
    return SurfacePaintStoreResult::Applied;
}

} // namespace Slic3r
