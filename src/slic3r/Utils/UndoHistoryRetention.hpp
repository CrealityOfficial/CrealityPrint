#pragma once

#include "UndoRedo.hpp"

#include <algorithm>
#include <cstddef>
#include <vector>

namespace Slic3r {
namespace UndoRedo {

constexpr size_t kUndoHistoryPreferredTargetLimit = 8u;

// Called only while over budget. Preference changes eviction order, never
// permits an over-budget stack to pin all of its removable action snapshots.
// The caller releases object intervals between the candidate's neighbors and
// then uses release_snapshots() so saved-project timestamps remain correct.
template<class SnapshotContainer>
size_t oldest_gizmo_history_retention_candidate(
    const SnapshotContainer& snapshots, size_t active_time,
    const std::vector<size_t>& preferred_targets) noexcept
{
    const size_t unavailable = snapshots.size();
    if (unavailable < 3u || snapshots.front().is_topmost() ||
        snapshots.front().snapshot_data.snapshot_type != SnapshotType::EnteringGizmo ||
        snapshots.front().timestamp >= active_time || !snapshots.back().is_topmost())
        return unavailable;

    bool active_found = false;
    for (size_t index = 0u; index < unavailable; ++index) {
        const auto& snapshot = snapshots[index];
        if ((index != 0u && snapshots[index - 1u].timestamp >= snapshot.timestamp) ||
            (index + 1u != unavailable && snapshot.is_topmost()))
            return unavailable;
        active_found = active_found || snapshot.timestamp == active_time;
    }
    if (!active_found)
        return unavailable;

    const size_t preferred_count =
        (std::min)(preferred_targets.size(), kUndoHistoryPreferredTargetLimit);
    size_t fallback = unavailable;
    for (size_t index = 1u; index + 1u < unavailable; ++index) {
        const auto& snapshot = snapshots[index];
        // A closed group owns its pre-action state. Keep a live GPU
        // segment's first snapshot until its interior has been evicted.
        const auto& slot = snapshot.snapshot_data.paint_history;
        const bool closed = (snapshot.snapshot_data.flags & SnapshotData::CLOSED_PAINT) != 0;
        if (snapshot.timestamp >= active_time) break;
        const auto type = snapshot.snapshot_data.snapshot_type;
        if (type != SnapshotType::GizmoAction && !closed && !(slot && slot->sealed)) {
            // A live paint option/selection is a separator. We can still
            // trim interior strokes beyond it without deleting the separator.
            if (slot && (type == SnapshotType::Action || type == SnapshotType::Selection))
                continue;
            break;
        }
        if (slot && !closed) {
            const auto& previous = snapshots[index - 1u].snapshot_data;
            const bool start = previous.snapshot_type != SnapshotType::GizmoAction ||
                               (previous.flags & SnapshotData::CLOSED_PAINT);
            if (start && (previous.snapshot_type != SnapshotType::EnteringGizmo ||
                (index + 2u < unavailable &&
                 snapshots[index + 1u].snapshot_data.snapshot_type == SnapshotType::GizmoAction &&
                 snapshots[index + 1u].snapshot_data.paint_history)))
                continue;
        }
        if (fallback == unavailable)
            fallback = index;
        const auto preferred_end = preferred_targets.begin() + preferred_count;
        if (std::find(preferred_targets.begin(), preferred_end, snapshot.timestamp) ==
            preferred_end)
            return index;
    }
    return fallback;
}

} // namespace UndoRedo
} // namespace Slic3r
