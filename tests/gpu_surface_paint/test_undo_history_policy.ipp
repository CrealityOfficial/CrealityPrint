#include "slic3r/Utils/UndoHistoryPolicy.hpp"

#include <stdexcept>
#include <string>
#include <vector>

namespace undo_history_policy_test {
using namespace Slic3r::UndoRedo;

static void check(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

static Snapshot snapshot(size_t time, SnapshotType type,
    const std::string& name = "Action", size_t model_id = 1u)
{
    SnapshotData data;
    data.snapshot_type = type;
    return Snapshot(name, time, model_id, data);
}

static Snapshot topmost(size_t time, SnapshotType type, bool captured)
{
    return snapshot(time, type, "@@@ Topmost @@@", captured ? 1u : 0u);
}

static void expect_target(const std::vector<Snapshot>& snapshots,
    size_t active_time, size_t expected_time, const char* message)
{
    const auto target = next_redo_snapshot(snapshots, active_time);
    check(target != snapshots.end() && target->timestamp == expected_time &&
        target->timestamp > active_time, message);
}

static void expect_unavailable(const std::vector<Snapshot>& snapshots,
    size_t active_time, const char* message)
{
    check(next_redo_snapshot(snapshots, active_time) == snapshots.end(), message);
}

static void run()
{
    const std::vector<Snapshot> undo_history{
        snapshot(1u, SnapshotType::ProjectSeparator),
        snapshot(2u, SnapshotType::GizmoAction),
        snapshot(3u, SnapshotType::Selection),
        topmost(4u, SnapshotType::Selection, true)};
    const auto undo_target = previous_undo_snapshot(undo_history, 4u);
    check(undo_target != undo_history.end() && undo_target->timestamp == 2u,
        "Undo button and execution must skip selection to the same action");
    check(previous_undo_snapshot(undo_history, 2u) == undo_history.end() &&
        previous_undo_snapshot(undo_history, 1u) == undo_history.end() &&
        previous_undo_snapshot(undo_history, 0u) == undo_history.end(),
        "initial boundary, active boundary, or missing state must not enable Undo");
    const std::vector<Snapshot> empty_undo;
    check(previous_undo_snapshot(empty_undo, 0u) == empty_undo.end(),
        "empty application history must not decrement an invalid iterator");
    expect_unavailable({topmost(19u, SnapshotType::GizmoAction, false)}, 19u,
        "current unrecorded topmost must not enable Redo");
    expect_target({snapshot(18u, SnapshotType::GizmoAction),
        topmost(19u, SnapshotType::Selection, true)}, 18u, 19u,
        "Redo after Undo must retain a captured topmost without an action type");
    expect_unavailable({snapshot(18u, SnapshotType::GizmoAction),
        topmost(19u, SnapshotType::GizmoAction, false)}, 18u,
        "future unrecorded topmost has no captured Redo state");
    expect_target({snapshot(1u, SnapshotType::Action),
        snapshot(2u, SnapshotType::Selection),
        snapshot(3u, SnapshotType::EnteringGizmo),
        snapshot(4u, SnapshotType::GizmoAction),
        topmost(5u, SnapshotType::GizmoAction, true)}, 1u, 4u,
        "Redo must skip selection and gizmo boundaries to the next action state");
    expect_target({snapshot(1u, SnapshotType::Selection),
        snapshot(2u, SnapshotType::EnteringGizmo),
        snapshot(3u, SnapshotType::GizmoAction),
        snapshot(4u, SnapshotType::Selection),
        topmost(5u, SnapshotType::Selection, true)}, 1u, 5u,
        "Redo from selection must find an action and its final captured state");
    expect_unavailable({snapshot(1u, SnapshotType::Selection),
        topmost(2u, SnapshotType::GizmoAction, true)}, 1u,
        "an action-typed final placeholder alone has no later action result");
    expect_target({snapshot(1u, SnapshotType::Action),
        snapshot(2u, SnapshotType::Action, "Selection!"),
        snapshot(3u, SnapshotType::LeavingGizmoNoAction),
        snapshot(4u, SnapshotType::LeavingGizmoWithAction),
        snapshot(5u, SnapshotType::Action),
        topmost(6u, SnapshotType::Action, true)}, 1u, 5u,
        "nonmodifying names and leaving-gizmo boundaries must be skipped");
    expect_unavailable({snapshot(18u, SnapshotType::GizmoAction),
        topmost(19u, SnapshotType::GizmoAction, true)}, 19u,
        "current captured topmost must not enable Redo");
    expect_unavailable({}, 0u, "empty history has no Redo target");
    expect_unavailable({snapshot(1u, SnapshotType::Action),
        topmost(3u, SnapshotType::Action, true)}, 2u,
        "a missing active snapshot must not select an unrelated later state");
    expect_target({snapshot(1u, SnapshotType::ProjectSeparator),
        snapshot(2u, SnapshotType::Selection),
        topmost(3u, SnapshotType::Selection, true)}, 1u, 3u,
        "project separator actions must retain their captured Redo result");
}

} // namespace undo_history_policy_test
