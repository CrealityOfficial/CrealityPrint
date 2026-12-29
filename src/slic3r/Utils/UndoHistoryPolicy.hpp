#pragma once

#include "UndoRedo.hpp"

#include <algorithm>
#include <vector>

namespace Slic3r {
namespace UndoRedo {

struct GizmoHistoryRange {
    size_t first;
    bool valid;
};

// Validate before deleting anything. A previously closed group is immutable
// when Undo reopens its painter and a new edit replaces the old redo branch.
inline GizmoHistoryRange gizmo_history_range(const std::vector<Snapshot>& snapshots,
                                             size_t leaving, bool painting)
{
    for (size_t i = leaving; i > 0;) {
        const auto& item = snapshots[--i];
        const auto& data = item.snapshot_data;
        if (item.model_id == 0) return {i, false};
        if (data.snapshot_type == SnapshotType::EnteringGizmo ||
            (painting && (data.flags & SnapshotData::CLOSED_PAINT)))
            return {i + 1, true};
        if (data.snapshot_type != SnapshotType::GizmoAction && data.snapshot_type != SnapshotType::Selection &&
            !(painting && data.snapshot_type == SnapshotType::Action))
            return {i, false};
    }
    return {snapshots.size(), false};
}

// Visit backwards so the caller can erase the tail of each half-open run.
// A protected conversion snapshot starts a run and must never be erased.
template<class Visit>
void visit_gizmo_runs(const std::vector<Snapshot>& snapshots, size_t first, size_t end,
                      const std::vector<size_t>& preserved, Visit visit)
{
    const auto protected_at = [&](size_t index) {
        return std::find(preserved.begin(), preserved.end(), snapshots[index].timestamp) != preserved.end();
    };
    while (end > first) {
        size_t begin = end - 1;
        if (snapshots[begin].snapshot_data.snapshot_type == SnapshotType::GizmoAction) {
            while (begin > first && !protected_at(begin) &&
                   snapshots[begin - 1].snapshot_data.snapshot_type == SnapshotType::GizmoAction)
                --begin;
            visit(begin, end);
        }
        end = begin;
    }
}

inline std::vector<Snapshot>::const_iterator previous_undo_snapshot(
    const std::vector<Snapshot>& snapshots, size_t active_time)
{
    const auto end = snapshots.end();
    auto current = std::lower_bound(snapshots.begin(), end, Snapshot(active_time));
    if (current == end || current->timestamp != active_time || current == snapshots.begin())
        return end;
    do {
        --current;
    } while (current != snapshots.begin() && !snapshot_modifies_project(*current));
    return current == snapshots.begin() ? end : current;
}

inline std::vector<Snapshot>::const_iterator next_redo_snapshot(
    const std::vector<Snapshot>& snapshots, size_t active_time)
{
    const auto end = snapshots.end();
    auto current = std::lower_bound(snapshots.begin(), end, Snapshot(active_time));
    if (current == end || current->timestamp != active_time)
        return end;

    // An action snapshot stores its predecessor. The final snapshot cannot
    // contribute an action, but its captured state remains a valid target.
    const auto last = end - 1;
    while (current != last && !snapshot_modifies_project(*current))
        ++current;
    if (current == last)
        return end;
    ++current;
    while (current != last && !snapshot_modifies_project(*current))
        ++current;
    if (current == last && current->model_id == 0u)
        return end;
    return current->timestamp > active_time ? current : end;
}

} // namespace UndoRedo
} // namespace Slic3r
