#include "slic3r/Utils/UndoHistoryRetention.hpp"

#include <stdexcept>
#include <vector>

namespace undo_history_retention_test {
using namespace Slic3r::UndoRedo;

struct SnapshotView {
    size_t timestamp;
    struct {
        SnapshotType snapshot_type;
        std::shared_ptr<PaintHistorySlot> paint_history;
        unsigned int flags = 0;
    } snapshot_data;
    bool topmost = false;

    bool is_topmost() const noexcept { return topmost; }
};

static SnapshotView snapshot(size_t time, SnapshotType type, bool topmost = false)
{
    return {time, {type, {}}, topmost};
}

static void check(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

static void expect_candidate(const std::vector<SnapshotView>& snapshots,
    size_t active_time, const std::vector<size_t>& preferred,
    size_t candidate_index, const char* message)
{
    const size_t selected = oldest_gizmo_history_retention_candidate(
        snapshots, active_time, preferred);
    check(selected == candidate_index, message);
    if (selected != snapshots.size())
        check(selected != 0u && selected + 1u < snapshots.size() &&
            !snapshots[selected].is_topmost() &&
            snapshots[selected].timestamp < active_time &&
            snapshots[selected].snapshot_data.snapshot_type == SnapshotType::GizmoAction,
            "selected GC target must retain its neighbors, active state and Topmost");
}

static void run()
{
    const std::vector<SnapshotView> first {
        snapshot(1u, SnapshotType::EnteringGizmo),
        snapshot(2u, SnapshotType::GizmoAction),
        snapshot(3u, SnapshotType::GizmoAction, true)};
    expect_candidate(first, 3u, {}, 1u, "first stroke may be evicted when over budget");
    expect_candidate(first, 3u, {2u}, 1u,
        "a preferred first stroke cannot override the memory budget");

    auto gpu_run = first;
    gpu_run.insert(gpu_run.end() - 1, snapshot(3u, SnapshotType::GizmoAction));
    gpu_run.back().timestamp = 4u;
    for (size_t i : {1u, 2u})
        gpu_run[i].snapshot_data.paint_history = std::make_shared<PaintHistorySlot>();
    expect_candidate(gpu_run, 4u, {}, 2u,
        "promotion of an interior stroke would lose the only pre-run Page value");
    gpu_run[1].snapshot_data.flags |= SnapshotData::CLOSED_PAINT;
    expect_candidate(gpu_run, 4u, {}, 1u, "closed group must be eligible for eviction");
    for (auto type : {SnapshotType::Action, SnapshotType::Selection}) {
        std::vector<SnapshotView> mixed {
            snapshot(1u, SnapshotType::EnteringGizmo), snapshot(2u, type),
            snapshot(3u, SnapshotType::GizmoAction), snapshot(4u, SnapshotType::GizmoAction),
            snapshot(5u, SnapshotType::GizmoAction, true)};
        for (size_t i : {1u, 2u, 3u})
            mixed[i].snapshot_data.paint_history = std::make_shared<PaintHistorySlot>();
        expect_candidate(mixed, 5u, {}, 3u,
            "a paint option must not pin subsequent interior strokes or expose a new run head");
        expect_candidate(mixed, 4u, {}, mixed.size(),
            "GC must keep the head even when its interior is the active state");
    }
    auto options = first;
    options[1].snapshot_data.snapshot_type = SnapshotType::Action;
    options[1].snapshot_data.paint_history = std::make_shared<PaintHistorySlot>();
    expect_candidate(options, 3u, {}, options.size(), "an active option must not be evicted as a stroke");
    options[1].snapshot_data.paint_history->sealed = true;
    check(oldest_gizmo_history_retention_candidate(options, 3u, {}) == 1u,
        "a closed option must not pin the entire paint session above the stack budget");

    std::vector<SnapshotView> ninth {
        snapshot(1u, SnapshotType::EnteringGizmo)};
    for (size_t time = 2u; time != 11u; ++time)
        ninth.push_back(snapshot(time, SnapshotType::GizmoAction));
    ninth.push_back(snapshot(11u, SnapshotType::GizmoAction, true));
    expect_candidate(ninth, 11u, {3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u}, 1u,
        "the ninth stroke must evict the oldest state outside the eight-target horizon");
    expect_candidate(ninth, 11u, {2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u}, 9u,
        "more than eight supplied preferences must not create an unbounded pin set");

    const std::vector<SnapshotView> middle {
        snapshot(1u, SnapshotType::EnteringGizmo),
        snapshot(2u, SnapshotType::GizmoAction),
        snapshot(3u, SnapshotType::GizmoAction),
        snapshot(4u, SnapshotType::GizmoAction),
        snapshot(5u, SnapshotType::GizmoAction, true)};
    expect_candidate(middle, 5u, {2u, 4u}, 2u,
        "GC must choose an unpreferred interior action while preserving both neighbors");
    auto trimmed = middle;
    const size_t removed = oldest_gizmo_history_retention_candidate(trimmed, 5u, {2u, 4u});
    const size_t previous_time = trimmed[removed - 1u].timestamp;
    const size_t next_time = trimmed[removed + 1u].timestamp;
    trimmed.erase(trimmed.begin() + removed);
    check(trimmed[removed - 1u].timestamp == previous_time &&
        trimmed[removed].timestamp == next_time && trimmed.back().is_topmost(),
        "interior removal must leave the interval endpoints and current placeholder intact");
    expect_candidate(middle, 5u, {2u, 3u, 4u}, 1u,
        "when all actions are preferred GC must fall back to the oldest action");
    expect_candidate(middle, 3u, {2u}, 1u,
        "GC may remove an older preferred action but must retain active and Redo states");
    expect_candidate(middle, 2u, {}, middle.size(),
        "active first action must block deletion of the active state and its Redo branch");
    expect_candidate(middle, 1u, {}, middle.size(),
        "the entering boundary cannot be deleted while active");
    expect_candidate(middle, 6u, {}, middle.size(),
        "an absent active timestamp must fail closed");

    expect_candidate({}, 0u, {}, 0u, "empty history has no removable action");
    expect_candidate({snapshot(1u, SnapshotType::EnteringGizmo),
        snapshot(2u, SnapshotType::GizmoAction, true)}, 2u, {}, 2u,
        "a boundary and Topmost alone have no removable action");
    expect_candidate({snapshot(1u, SnapshotType::Action),
        snapshot(2u, SnapshotType::GizmoAction),
        snapshot(3u, SnapshotType::GizmoAction, true)}, 3u, {}, 3u,
        "non-gizmo history must retain its existing GC policy");

    for (const SnapshotType boundary : {SnapshotType::Selection, SnapshotType::Action,
             SnapshotType::EnteringGizmo, SnapshotType::LeavingGizmoNoAction,
             SnapshotType::LeavingGizmoWithAction, SnapshotType::ProjectSeparator}) {
        const std::vector<SnapshotView> bounded {
            snapshot(1u, SnapshotType::EnteringGizmo),
            snapshot(2u, SnapshotType::GizmoAction),
            snapshot(3u, boundary),
            snapshot(4u, SnapshotType::GizmoAction),
            snapshot(5u, SnapshotType::GizmoAction, true)};
        expect_candidate(bounded, 5u, {2u}, 1u,
            "an unpreferred action beyond a boundary must not be chosen");
        expect_candidate({snapshot(1u, SnapshotType::EnteringGizmo),
            snapshot(2u, boundary), snapshot(3u, SnapshotType::GizmoAction),
            snapshot(4u, SnapshotType::GizmoAction, true)}, 4u, {}, 4u,
            "a boundary at the start must stop the contiguous gizmo-action search");
    }
    expect_candidate({snapshot(1u, SnapshotType::EnteringGizmo),
        snapshot(2u, SnapshotType::GizmoAction, true),
        snapshot(3u, SnapshotType::GizmoAction),
        snapshot(4u, SnapshotType::GizmoAction, true)}, 4u, {}, 4u,
        "an interior Topmost marker must not be deleted or crossed");
    expect_candidate({snapshot(1u, SnapshotType::EnteringGizmo),
        snapshot(2u, SnapshotType::GizmoAction),
        snapshot(2u, SnapshotType::GizmoAction, true)}, 2u, {}, 3u,
        "duplicate timestamps must fail closed");
    expect_candidate({snapshot(1u, SnapshotType::EnteringGizmo),
        snapshot(2u, SnapshotType::GizmoAction),
        snapshot(3u, SnapshotType::GizmoAction)}, 3u, {}, 3u,
        "a missing Topmost must fail closed");
    expect_candidate(middle, 5u, {4u, 2u, 2u}, 2u,
        "preference order and duplicate timestamps must not change candidate selection");
}

} // namespace undo_history_retention_test
