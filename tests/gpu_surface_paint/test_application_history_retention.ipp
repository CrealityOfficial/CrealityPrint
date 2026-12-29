#include "slic3r/GUI/GpuSurfacePaint/Integration/ApplicationHistoryRetention.hpp"

#include <stdexcept>

namespace application_history_retention_test {
using namespace Slic3r;
using namespace Slic3r::GUI;

static void check(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

static UndoRedo::Snapshot snapshot(size_t time, UndoRedo::SnapshotType type,
    bool final = false)
{
    UndoRedo::SnapshotData data;
    data.snapshot_type = type;
    return UndoRedo::Snapshot(final ? "@@@ Topmost @@@" : "Paint", time, 1u, data);
}

static std::vector<UndoRedo::Snapshot> linear()
{
    return {snapshot(0u, UndoRedo::SnapshotType::EnteringGizmo),
        snapshot(1u, UndoRedo::SnapshotType::GizmoAction),
        snapshot(2u, UndoRedo::SnapshotType::GizmoAction),
        snapshot(3u, UndoRedo::SnapshotType::GizmoAction),
        snapshot(4u, UndoRedo::SnapshotType::Selection, true)};
}

static void run()
{
    // Use actual pre-action timestamps. Removing the first state of a run
    // would undo to the middle of the user's drawing.
    using Type = UndoRedo::SnapshotType;
    auto edits = std::vector<UndoRedo::Snapshot>{
        snapshot(1, Type::EnteringGizmo), snapshot(2, Type::GizmoAction), snapshot(3, Type::GizmoAction),
        snapshot(4, Type::Action), snapshot(5, Type::GizmoAction), snapshot(6, Type::GizmoAction),
        snapshot(7, Type::Selection), snapshot(8, Type::GizmoAction), snapshot(9, Type::GizmoAction),
        snapshot(10, Type::LeavingGizmoWithAction)};
    const auto reduced = [&](bool painter, const std::vector<size_t>& preserved = {}) {
        auto result = edits;
        const auto range = UndoRedo::gizmo_history_range(result, result.size() - 1, painter);
        if (range.valid)
            UndoRedo::visit_gizmo_runs(result, range.first, result.size() - 1, preserved,
                [&](size_t begin, size_t end) {
                    result.erase(result.begin() + begin + 1, result.begin() + end);
                });
        std::vector<size_t> times;
        for (const auto& edit : result) times.push_back(edit.timestamp);
        return times;
    };
    check(reduced(true) == std::vector<size_t>{1,2,4,5,7,8,10},
        "a setting and a selection must separate three independent paint groups");
    check(reduced(false).size() == edits.size(), "other gizmos must still reject unrelated actions");
    check(reduced(true, {2,3}) == std::vector<size_t>{1,2,3,4,5,7,8,10},
        "legacy conversion endpoints must survive grouping");
    edits[3].snapshot_data.snapshot_type = Type::ProjectSeparator;
    check(reduced(true).size() == edits.size(), "invalid session must not be partially reduced");
    edits[3].snapshot_data.snapshot_type = Type::GizmoAction;
    edits[2].snapshot_data.flags |= UndoRedo::SnapshotData::CLOSED_PAINT;
    check(reduced(true) == std::vector<size_t>{1,2,3,4,7,8,10},
        "editing after a scene undo must preserve the closed prefix");
    const std::vector<UndoRedo::Snapshot> application_history{
        snapshot(0u, UndoRedo::SnapshotType::ProjectSeparator),
        snapshot(1u, UndoRedo::SnapshotType::Action),
        snapshot(2u, UndoRedo::SnapshotType::EnteringGizmo),
        snapshot(3u, UndoRedo::SnapshotType::GizmoAction),
        snapshot(4u, UndoRedo::SnapshotType::Selection, true)};
    check(gpu_paint_history_crosses_application_boundary(application_history, 4u, 1u) &&
        gpu_paint_history_crosses_application_boundary(application_history, 4u, 2u) &&
        gpu_paint_history_crosses_application_boundary(application_history, 1u, 4u) &&
        !gpu_paint_history_crosses_application_boundary(application_history, 4u, 3u),
        "only an explicit application or gizmo boundary may bypass Page step validation");
    auto closed_group = application_history;
    closed_group[3].snapshot_data.flags |= UndoRedo::SnapshotData::CLOSED_PAINT;
    check(gpu_paint_history_crosses_application_boundary(closed_group, 4u, 3u),
        "a closed model-only segment must never be treated as a local Page stroke");
    auto missing_boundary = application_history;
    missing_boundary.erase(missing_boundary.begin() + 2);
    check(!gpu_paint_history_crosses_application_boundary(missing_boundary, 4u, 1u),
        "a deleted tool boundary must not turn a history gap into CPU recovery");
    const auto frozen_boundary = gpu_paint_capture_application_history_navigation(
        application_history, 4u, 1u);
    missing_boundary.pop_back();
    check(!gpu_paint_history_target_available(missing_boundary, 4u, 1u) &&
        gpu_paint_history_crosses_application_boundary(missing_boundary, 4u, 1u, frozen_boundary) &&
        !gpu_paint_history_crosses_application_boundary(missing_boundary, 3u, 1u, frozen_boundary),
        "a matching pre-load boundary proof must survive GC without authorizing another source");
    const auto frozen_page = gpu_paint_capture_application_history_navigation(
        application_history, 4u, 3u);
    auto rewritten_boundary = application_history;
    rewritten_boundary[3].snapshot_data.snapshot_type = UndoRedo::SnapshotType::EnteringGizmo;
    check(!gpu_paint_history_crosses_application_boundary(rewritten_boundary, 4u, 3u, frozen_page),
        "a matching pre-load Page route must not be reclassified after GC");
    check(!gpu_paint_capture_application_history_navigation(missing_boundary, 4u, 1u).valid,
        "an already missing source cannot create a pre-load navigation proof");
    auto synthetic_boundary = linear();
    synthetic_boundary.back().snapshot_data.snapshot_type = UndoRedo::SnapshotType::EnteringGizmo;
    check(!gpu_paint_history_crosses_application_boundary(synthetic_boundary, 4u, 3u),
        "the synthetic topmost type must never contribute a boundary");
    auto support = linear();
    auto& option = support[2].snapshot_data;
    option.snapshot_type = UndoRedo::SnapshotType::Action;
    option.paint_history = std::make_shared<UndoRedo::PaintHistorySlot>();
    check(!gpu_paint_history_crosses_application_boundary(support, 3u, 2u),
        "an active support option edit must not bypass the live Page history");
    option.paint_history->sealed = true;
    check(gpu_paint_history_crosses_application_boundary(support, 3u, 2u) &&
        gpu_paint_history_crosses_application_boundary(support, 2u, 3u),
        "closed support actions must restore the checkpoint in both directions");
    support.back().snapshot_data.paint_history = option.paint_history;
    check(!gpu_paint_history_crosses_application_boundary(support, 4u, 3u),
        "the synthetic topmost entry must not inherit a support boundary");
    auto uncaptured_boundary_target = application_history;
    uncaptured_boundary_target.back().model_id = 0u;
    check(!gpu_paint_history_target_available(uncaptured_boundary_target, 3u, 4u) &&
        !gpu_paint_history_target_available(uncaptured_boundary_target, 1u, 4u) &&
        !gpu_paint_history_target_available(application_history, 4u, 5u) &&
        !gpu_paint_history_target_available(application_history, 4u, 4u) &&
        !gpu_paint_history_target_available(application_history, 5u, 3u) &&
        gpu_paint_history_target_available(application_history, 3u, 4u) &&
        gpu_paint_history_target_available(application_history, 4u, 3u) &&
        !gpu_paint_history_crosses_application_boundary(uncaptured_boundary_target, 1u, 4u) &&
        !gpu_paint_history_crosses_application_boundary(application_history, 4u, 5u),
        "boundary recovery requires an existing captured destination");
    for (const auto type : {UndoRedo::SnapshotType::LeavingGizmoNoAction,
            UndoRedo::SnapshotType::LeavingGizmoWithAction, UndoRedo::SnapshotType::ProjectSeparator}) {
        auto boundary = application_history;
        boundary[2].snapshot_data.snapshot_type = type;
        check(gpu_paint_history_crosses_application_boundary(boundary, 4u, 1u),
            "each explicit gizmo or project boundary must allow application restoration");
    }
    const std::map<size_t, uint64_t> transitions{{2u, 10u}, {3u, 10u}, {4u, 10u}};
    const std::vector<GpuPaintApplicationHistoryPosition> positions{{10u, 3u, 3u, 8u}};
    const auto original = gpu_paint_plan_application_history_retention(
        linear(), 4u, 4u, true, transitions, positions, {});
    check(original.aligned && original.targets == std::vector<size_t>{3u, 2u, 1u},
        "retention must preserve the complete proven Undo suffix");
    check(gpu_paint_history_target_is_exact(original.proofs, transitions, positions, 4u, 3u) &&
        !gpu_paint_history_target_is_exact(original.proofs, transitions, positions, 4u, 2u),
        "the load guard must reject a multi-stroke jump");
    check(gpu_paint_history_transition_is_exact(original.proofs, transitions, 4u, 3u) &&
        gpu_paint_history_transition_is_exact(original.proofs, transitions, 3u, 4u) &&
        !gpu_paint_history_transition_is_exact(original.proofs, transitions, 4u, 2u) &&
        !gpu_paint_history_transition_is_exact(original.proofs, transitions, 2u, 4u),
        "the post-load Page gate must retain the original directed predecessor");
    auto missing_page_source = linear();
    missing_page_source.pop_back();
    check(!gpu_paint_history_target_available(missing_page_source, 4u, 3u) &&
        !gpu_paint_history_crosses_application_boundary(missing_page_source, 4u, 3u, frozen_page) &&
        gpu_paint_history_transition_is_exact(original.proofs, transitions, 4u, 3u),
        "post-load GC may remove a source without changing its frozen route or exact Page edge");
    auto hole = linear();
    hole.erase(hole.begin() + 2);
    const auto after_gc = gpu_paint_plan_application_history_retention(
        hole, 4u, 4u, true, transitions, positions, original.proofs);
    check(after_gc.targets == std::vector<size_t>{3u} &&
        after_gc.proofs.at(3u).predecessor == 2u &&
        !gpu_paint_history_target_is_exact(after_gc.proofs, transitions, positions, 3u, 1u),
        "GC holes must stop retention without rebasing the original edge");
    const auto unproved_hole = gpu_paint_plan_application_history_retention(
        hole, 3u, 3u, true, transitions, positions, {});
    check(unproved_hole.targets.empty(), "an unproved timestamp gap must not become Page history");
    const auto undo_pending = gpu_paint_plan_application_history_retention(
        linear(), 3u, 4u, true, transitions, positions, original.proofs);
    check(undo_pending.aligned && undo_pending.targets == std::vector<size_t>{4u, 2u, 1u},
        "Undo before owner reconciliation must deduct exactly one virtual Page step");
    const std::vector<GpuPaintApplicationHistoryPosition> undone{{10u, 2u, 3u, 8u}};
    check(gpu_paint_history_target_is_exact(undo_pending.proofs, transitions, undone, 3u, 4u) &&
        gpu_paint_history_target_is_exact(undo_pending.proofs, transitions, undone, 3u, 2u),
        "both directed neighbors must remain valid after a real owner Undo");
    const auto redo_pending = gpu_paint_plan_application_history_retention(
        linear(), 4u, 3u, true, transitions, undone, undo_pending.proofs);
    check(redo_pending.aligned && redo_pending.targets == std::vector<size_t>{3u, 2u, 1u},
        "Redo before owner reconciliation must add only the proven Page step");
    const std::map<size_t, uint64_t> two_volumes{{2u, 10u}, {3u, 20u}, {4u, 10u}};
    const auto mixed = gpu_paint_plan_application_history_retention(linear(), 4u, 4u, true,
        two_volumes, {{10u, 2u, 2u, 8u}, {20u, 1u, 1u, 8u}}, {});
    check(mixed.targets == std::vector<size_t>{3u, 2u, 1u},
        "interleaved strokes must charge their own volume cursor");
    const auto exhausted = gpu_paint_plan_application_history_retention(linear(), 4u, 4u, true,
        two_volumes, {{10u, 2u, 2u, 8u}, {20u, 0u, 1u, 8u}}, {});
    check(exhausted.targets == std::vector<size_t>{3u},
        "one exhausted volume must stop the global suffix rather than skip a stroke");
    const auto paired = gpu_paint_plan_application_history_retention(linear(), 4u, 3u, true,
        two_volumes, {{10u, 2u, 2u, 8u}, {20u, 2u, 2u, 8u}}, mixed.proofs, 10u, false, {20u});
    check(paired.aligned && paired.targets == std::vector<size_t>{3u, 2u, 1u} &&
        paired.proofs.at(4u).companions == std::vector<uint64_t>{20u},
        "one height action must retain two independent Page positions");
    check(!gpu_paint_history_target_is_exact(paired.proofs, two_volumes,
        {{10u, 2u, 2u, 8u}, {20u, 0u, 2u, 8u}}, 4u, 3u) &&
        !gpu_paint_history_target_is_exact(paired.proofs, two_volumes,
        {{10u, 1u, 2u, 8u}}, 3u, 4u),
        "an exhausted or missing companion must prevent partial history navigation");
    const auto limited = gpu_paint_plan_application_history_retention(linear(), 4u, 4u, true,
        two_volumes, {{10u, 2u, 2u, 8u}, {20u, 1u, 2u, 8u}}, paired.proofs);
    check(limited.targets == std::vector<size_t>{3u}, "each grouped edge must charge both histories");
    const std::vector<UndoRedo::Snapshot> branch{
        snapshot(0u, UndoRedo::SnapshotType::EnteringGizmo),
        snapshot(1u, UndoRedo::SnapshotType::GizmoAction),
        snapshot(2u, UndoRedo::SnapshotType::GizmoAction),
        snapshot(5u, UndoRedo::SnapshotType::GizmoAction),
        snapshot(6u, UndoRedo::SnapshotType::Selection, true)};
    const auto branched = gpu_paint_plan_application_history_retention(branch, 6u, 3u, true,
        two_volumes, {{10u, 2u, 2u, 8u}, {20u, 1u, 1u, 8u}}, mixed.proofs, 10u);
    check(branched.aligned && branched.targets == std::vector<size_t>{5u, 2u, 1u} &&
        branched.proofs.at(5u).predecessor == 2u && branched.proofs.at(5u).volume_id == 20u &&
        branched.proofs.count(4u) == 0u && branched.proofs.count(3u) == 0u,
        "a fresh branch must migrate the original incoming edge and retire old Redo proofs");
    const auto missing_branch_proof = gpu_paint_plan_application_history_retention(branch, 6u, 3u,
        true, two_volumes, {{10u, 2u, 2u, 8u}, {20u, 1u, 1u, 8u}}, {}, 10u);
    check(missing_branch_proof.targets == std::vector<size_t>{5u},
        "a fresh branch without its old incoming proof may retain only the new Undo");
    const auto first = gpu_paint_plan_application_history_retention(
        {snapshot(0u, UndoRedo::SnapshotType::EnteringGizmo),
         snapshot(1u, UndoRedo::SnapshotType::GizmoAction),
         snapshot(2u, UndoRedo::SnapshotType::Selection, true)},
        2u, 0u, false, {}, {{10u, 1u, 1u, 8u}}, {}, 10u);
    check(first.aligned && first.targets == std::vector<size_t>{1u},
        "the first publication must retain Undo before its transition map is installed");
    auto selection_gap = linear();
    selection_gap[2].snapshot_data.snapshot_type = UndoRedo::SnapshotType::Selection;
    const auto selection = gpu_paint_plan_application_history_retention(selection_gap, 4u, 4u,
        true, transitions, positions, original.proofs);
    check(selection.targets == std::vector<size_t>{3u},
        "selection gaps must not be treated as Page transitions");
    check(!gpu_paint_history_target_is_exact({}, transitions, positions, 4u, 1u) &&
        !gpu_paint_history_target_is_exact({}, {}, positions, 4u, 3u) &&
        gpu_paint_history_target_is_exact({}, transitions, positions, 4u, 3u),
        "only an existing transition with an adjacent timestamp may infer a missing proof");
    const auto switched = gpu_paint_plan_application_history_retention(
        linear(), 3u, 4u, true, transitions, undone, original.proofs, 0u, true);
    check(switched.targets == undo_pending.targets,
        "a committed owner transition must not be deducted again during a GC retry");
    auto uncaptured_top = linear();
    uncaptured_top.back().model_id = 0u;
    const auto uncaptured = gpu_paint_plan_application_history_retention(uncaptured_top, 3u,
        3u, true, transitions, undone, original.proofs);
    check(uncaptured.targets == std::vector<size_t>{2u, 1u},
        "an uncaptured synthetic topmost must not become a Redo target");
    const auto captured = gpu_paint_plan_application_history_retention(linear(), 3u,
        3u, true, transitions, undone, original.proofs);
    check(captured.targets == std::vector<size_t>{4u, 2u, 1u},
        "a captured topmost must remain a valid Redo state");
    const auto mixed_undo_pending = gpu_paint_plan_application_history_retention(linear(),
        3u, 4u, true, two_volumes, {{10u, 2u, 2u, 8u}, {20u, 1u, 1u, 8u}}, mixed.proofs);
    check(mixed_undo_pending.targets == std::vector<size_t>{4u, 2u, 1u},
        "pending Undo must decrement only its volume and retain the sibling history");
    std::vector<UndoRedo::Snapshot> long_history{
        snapshot(0u, UndoRedo::SnapshotType::EnteringGizmo)};
    std::map<size_t, uint64_t> long_transitions;
    for (size_t time = 1u; time <= 14u; ++time) {
        long_history.push_back(snapshot(time, UndoRedo::SnapshotType::GizmoAction));
        long_transitions.emplace(time + 1u, 10u);
    }
    long_history.push_back(snapshot(15u, UndoRedo::SnapshotType::Selection, true));
    const std::vector<GpuPaintApplicationHistoryPosition> long_positions{{10u, 14u, 14u, 256u}};
    const auto long_plan = gpu_paint_plan_application_history_retention(long_history, 15u, 15u,
        true, long_transitions, long_positions, {});
    check(long_plan.targets.size() == 8u && long_plan.proofs.size() == 14u &&
        gpu_paint_history_target_is_exact(long_plan.proofs, long_transitions,
            {{10u, 5u, 14u, 256u}}, 6u, 5u) && long_positions[0].horizon == 256u,
        "eight soft preferences must not shorten the actual Page Undo horizon");
    std::vector<UndoRedo::Snapshot> early_branch(long_history.begin(), long_history.begin() + 6);
    early_branch.push_back(snapshot(16u, UndoRedo::SnapshotType::GizmoAction));
    early_branch.push_back(snapshot(17u, UndoRedo::SnapshotType::Selection, true));
    const auto early = gpu_paint_plan_application_history_retention(early_branch, 17u, 6u,
        true, long_transitions, {{10u, 6u, 6u, 256u}}, long_plan.proofs, 10u);
    check(early.targets == std::vector<size_t>{16u, 5u, 4u, 3u, 2u, 1u} &&
        early.proofs.at(16u).predecessor == 5u && early.proofs.count(15u) == 0u,
        "an earlier branch must retain its original incoming edge beyond nine old strokes");
}

} // namespace application_history_retention_test
