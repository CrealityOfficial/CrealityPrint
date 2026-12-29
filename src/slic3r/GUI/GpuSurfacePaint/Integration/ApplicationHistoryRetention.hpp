#pragma once

#include "slic3r/Utils/UndoHistoryPolicy.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintSparseStructuralStore.hpp"

#include <algorithm>
#include <cstdint>
#include <map>
#include <vector>

namespace Slic3r::GUI {

inline constexpr size_t kGpuPaintApplicationHistoryPreferredLimit = 8u;
inline constexpr size_t kGpuPaintApplicationHistoryProofLimit = kSurfacePaintDefaultHistoryHorizon + 1u;

struct GpuPaintApplicationHistoryPosition {
    uint64_t volume_id = 0u;
    size_t cursor = 0u, size = 0u, horizon = 0u;
};

struct GpuPaintApplicationHistoryProof {
    size_t predecessor = 0u;
    uint64_t volume_id = 0u;
    // A single application edge may advance several independent Page histories.
    std::vector<uint64_t> companions;
    template<class Predicate> bool all(Predicate predicate) const {
        return predicate(volume_id) && std::all_of(companions.begin(), companions.end(), predicate);
    }
};

using GpuPaintApplicationHistoryProofs =
    std::map<size_t, GpuPaintApplicationHistoryProof>;

struct GpuPaintApplicationHistoryRetentionPlan {
    std::vector<size_t> targets;
    GpuPaintApplicationHistoryProofs proofs;
    bool aligned = false;
};

struct GpuPaintApplicationHistoryNavigation {
    size_t source = 0u, target = 0u;
    bool valid = false, crosses_boundary = false;
};

inline bool gpu_paint_history_target_available(
    const std::vector<UndoRedo::Snapshot>& snapshots, size_t active, size_t target)
{
    const auto end = snapshots.end();
    const auto source = std::lower_bound(snapshots.begin(), end, UndoRedo::Snapshot(active));
    const auto destination = std::lower_bound(snapshots.begin(), end, UndoRedo::Snapshot(target));
    return source != end && destination != end && source->timestamp == active &&
        destination->timestamp == target && active != target && destination->model_id != 0u;
}

inline bool gpu_paint_history_crosses_application_boundary(
    const std::vector<UndoRedo::Snapshot>& snapshots, size_t active, size_t target)
{
    if (!gpu_paint_history_target_available(snapshots, active, target))
        return false;
    const auto end = snapshots.end();
    const auto source = std::lower_bound(snapshots.begin(), end, UndoRedo::Snapshot(active));
    const auto destination = std::lower_bound(snapshots.begin(), end, UndoRedo::Snapshot(target));
    const auto last = end - 1;
    const auto first = active < target ? source : destination;
    const auto final = active < target ? destination : source;
    // Closed groups are restored from model snapshots and any necessary
    // channel checkpoint. They no longer represent live Page directions.
    for (auto it : {source, destination})
        if (it != last && ((it->snapshot_data.flags & UndoRedo::SnapshotData::CLOSED_PAINT) ||
            (it->snapshot_data.paint_history && it->snapshot_data.paint_history->sealed)))
            return true;
    for (auto snapshot = first; snapshot <= final && snapshot != last; ++snapshot) {
        const auto type = snapshot->snapshot_data.snapshot_type;
        if (type == UndoRedo::SnapshotType::EnteringGizmo ||
            type == UndoRedo::SnapshotType::LeavingGizmoNoAction ||
            type == UndoRedo::SnapshotType::LeavingGizmoWithAction ||
            type == UndoRedo::SnapshotType::ProjectSeparator)
            return true;
    }
    return false;
}

inline GpuPaintApplicationHistoryNavigation gpu_paint_capture_application_history_navigation(
    const std::vector<UndoRedo::Snapshot>& snapshots, size_t source, size_t target)
{
    return {source, target, gpu_paint_history_target_available(snapshots, source, target),
        gpu_paint_history_crosses_application_boundary(snapshots, source, target)};
}

inline bool gpu_paint_history_crosses_application_boundary(
    const std::vector<UndoRedo::Snapshot>& snapshots, size_t source, size_t target,
    const GpuPaintApplicationHistoryNavigation& navigation)
{
    if (navigation.valid && navigation.source == source && navigation.target == target)
        return navigation.crosses_boundary;
    return gpu_paint_history_crosses_application_boundary(snapshots, source, target);
}

inline bool gpu_paint_history_transition_is_exact(
    const GpuPaintApplicationHistoryProofs& proofs,
    const std::map<size_t, uint64_t>& transitions,
    size_t active, size_t target)
{
    if (active == target) return false;
    const bool undo = target < active;
    const size_t transition = undo ? active : target;
    const auto proof = proofs.find(transition);
    const auto volume = transitions.find(transition);
    if (volume == transitions.end() || volume->second == 0u)
        return false;
    if (proof != proofs.end()) {
        if (proof->second.volume_id != volume->second ||
            proof->second.predecessor != (undo ? target : active))
            return false;
    } else if (transition - (undo ? target : active) != 1u) {
        return false;
    }
    return true;
}

inline bool gpu_paint_history_target_is_exact(
    const GpuPaintApplicationHistoryProofs& proofs,
    const std::map<size_t, uint64_t>& transitions,
    const std::vector<GpuPaintApplicationHistoryPosition>& positions,
    size_t active, size_t target)
{
    if (!gpu_paint_history_transition_is_exact(proofs, transitions, active, target))
        return false;
    const bool undo = target < active;
    const auto volume = transitions.find(undo ? active : target);
    const auto available = [&](uint64_t id) {
        const auto position = std::find_if(positions.begin(), positions.end(),
            [&](const auto& value) { return value.volume_id == id; });
        return position != positions.end() && position->cursor <= position->size &&
            position->horizon != 0u &&
            (undo ? position->cursor != 0u : position->cursor < position->size);
    };
    const auto proof = proofs.find(volume->first);
    return proof == proofs.end() ? available(volume->second) : proof->second.all(available);
}

inline GpuPaintApplicationHistoryRetentionPlan gpu_paint_plan_application_history_retention(
    const std::vector<UndoRedo::Snapshot>& snapshots, size_t active,
    size_t owner_anchor, bool owner_anchor_valid,
    const std::map<size_t, uint64_t>& transitions,
    std::vector<GpuPaintApplicationHistoryPosition> positions,
    const GpuPaintApplicationHistoryProofs& previous_proofs,
    uint64_t fresh_volume = 0u, bool owner_already_switched = false,
    const std::vector<uint64_t>& companions = {})
{
    GpuPaintApplicationHistoryRetentionPlan plan;
    const auto end = snapshots.end();
    const auto locate = [&](size_t time) {
        const auto found = std::lower_bound(snapshots.begin(), end, UndoRedo::Snapshot(time));
        return found != end && found->timestamp == time ? found : end;
    };
    const auto current = locate(active);
    if (current == end || positions.empty()) return plan;
    for (size_t index = 0u; index < positions.size(); ++index) {
        if (!positions[index].volume_id || positions[index].cursor > positions[index].size)
            return plan;
        for (size_t previous = 0u; previous < index; ++previous)
            if (positions[index].volume_id == positions[previous].volume_id) return plan;
    }
    const auto position_for = [&](uint64_t volume) {
        return std::find_if(positions.begin(), positions.end(),
            [&](const auto& position) { return position.volume_id == volume; });
    };
    const auto paint_action = [](const UndoRedo::Snapshot& snapshot) {
        return snapshot.snapshot_data.snapshot_type == UndoRedo::SnapshotType::GizmoAction &&
            UndoRedo::snapshot_modifies_project(snapshot);
    };
    plan.proofs = previous_proofs;
    size_t migrated_time = 0u;
    uint64_t migrated_volume = 0u;
    if (fresh_volume != 0u) {
        if (current + 1 != end || current == snapshots.begin() ||
            !paint_action(*(current - 1)) || (current - 1)->timestamp != active - 1u ||
            (owner_anchor_valid && active <= owner_anchor) ||
            position_for(fresh_volume) == positions.end())
            return {};
        // A branch replaces the old active entry with a freshly timestamped
        // pre-action state. Carry its original incoming edge, never an old Redo.
        const auto incoming = previous_proofs.find(owner_anchor);
        const auto old_volume = transitions.find(owner_anchor);
        if (owner_anchor_valid && incoming != previous_proofs.end() &&
            old_volume != transitions.end() && old_volume->second == incoming->second.volume_id &&
            current - 1 != snapshots.begin() &&
            (current - 2)->timestamp == incoming->second.predecessor &&
            paint_action(*(current - 2))) {
            migrated_time = (current - 1)->timestamp;
            migrated_volume = incoming->second.volume_id;
            const auto carried = incoming->second;
            plan.proofs.erase(plan.proofs.lower_bound(owner_anchor), plan.proofs.end());
            plan.proofs.insert_or_assign(migrated_time, carried);
        } else if (owner_anchor_valid) {
            plan.proofs.erase(plan.proofs.lower_bound(owner_anchor), plan.proofs.end());
        }
        plan.proofs.insert_or_assign(active,
            GpuPaintApplicationHistoryProof{(current - 1)->timestamp, fresh_volume, companions});
    } else if (!owner_anchor_valid) {
        return {};
    }
    const auto volume_for = [&](size_t time) -> uint64_t {
        if (fresh_volume != 0u && time == active) return fresh_volume;
        if (migrated_volume != 0u && time == migrated_time) return migrated_volume;
        if (fresh_volume != 0u && owner_anchor_valid && time >= owner_anchor) return 0u;
        const auto found = transitions.find(time);
        return found != transitions.end() ? found->second : 0u;
    };
    const auto ensure_proof = [&](std::vector<UndoRedo::Snapshot>::const_iterator after) {
        if (after == end || after == snapshots.begin()) return false;
        const auto before = after - 1;
        const uint64_t volume = volume_for(after->timestamp);
        if (!volume || !paint_action(*before) || position_for(volume) == positions.end())
            return false;
        const auto cached = plan.proofs.find(after->timestamp);
        if (cached != plan.proofs.end())
            return cached->second.predecessor == before->timestamp &&
                cached->second.volume_id == volume;
        // A timestamp gap may be a deleted action. Only an existing proof can
        // qualify it; observing the new adjacency must never repair that gap.
        if (before->timestamp != after->timestamp - 1u) return false;
        plan.proofs.emplace(after->timestamp,
            GpuPaintApplicationHistoryProof{before->timestamp, volume});
        return true;
    };
    // The eight preferred GC targets do not shorten the Page history horizon.
    // Keep scalar proofs for every remaining mapped transition, including old
    // branch gaps whose original predecessor must survive later collections.
    for (const auto& transition : transitions)
        (void)ensure_proof(locate(transition.first));
    if (fresh_volume == 0u && active != owner_anchor) {
        const bool undo = active < owner_anchor;
        const auto after = locate(undo ? owner_anchor : active);
        if (!ensure_proof(after)) return {};
        const auto proof = plan.proofs.find(after->timestamp);
        if (proof->second.predecessor != (undo ? active : owner_anchor)) return {};
        if (!owner_already_switched && !proof->second.all([&](uint64_t id) {
            auto position = position_for(id);
            if (position == positions.end() ||
                (undo ? position->cursor == 0u : position->cursor == position->size)) return false;
            if (undo) --position->cursor;
            else ++position->cursor;
            return true;
        })) return {};
    }
    plan.aligned = true;
    plan.targets.reserve(kGpuPaintApplicationHistoryPreferredLimit);
    std::vector<size_t> protected_edges;
    protected_edges.reserve(kGpuPaintApplicationHistoryProofLimit);
    std::vector<size_t> undo_steps(positions.size(), 0u), redo_steps(positions.size(), 0u);
    const auto retain_group = [&](const GpuPaintApplicationHistoryProof& proof, bool undo) {
        auto& steps = undo ? undo_steps : redo_steps;
        return proof.all([&](uint64_t id) {
            const auto position = position_for(id);
            if (position == positions.end()) return false;
            const size_t index = size_t(position - positions.begin());
            const size_t remaining = undo ? position->cursor : position->size - position->cursor;
            return steps[index]++ < std::min(remaining, position->horizon);
        });
    };
    auto redo_current = current;
    const auto retain_redo = [&]() {
        const auto target = UndoRedo::next_redo_snapshot(snapshots, redo_current->timestamp);
        if (target == end || target != redo_current + 1 || !ensure_proof(target)) return false;
        const auto proof = plan.proofs.find(target->timestamp);
        if (!retain_group(proof->second, false)) return false;
        plan.targets.push_back(target->timestamp);
        protected_edges.push_back(target->timestamp);
        redo_current = target;
        return true;
    };
    if (fresh_volume == 0u) (void)retain_redo();
    auto undo_current = current;
    while (plan.targets.size() < kGpuPaintApplicationHistoryPreferredLimit &&
        undo_current != snapshots.begin() && undo_current - 1 != snapshots.begin()) {
        if (!ensure_proof(undo_current)) break;
        const auto proof = plan.proofs.find(undo_current->timestamp);
        if (!retain_group(proof->second, true)) break;
        plan.targets.push_back(proof->second.predecessor);
        protected_edges.push_back(undo_current->timestamp);
        --undo_current;
    }
    while (fresh_volume == 0u && plan.targets.size() < kGpuPaintApplicationHistoryPreferredLimit &&
        retain_redo()) {}
    for (auto proof = plan.proofs.begin(); proof != plan.proofs.end();) {
        if (locate(proof->first) == end || !volume_for(proof->first))
            proof = plan.proofs.erase(proof);
        else ++proof;
    }
    while (plan.proofs.size() > kGpuPaintApplicationHistoryProofLimit) {
        const auto discard = std::find_if(plan.proofs.begin(), plan.proofs.end(),
            [&](const auto& proof) {
                return std::find(protected_edges.begin(), protected_edges.end(), proof.first) ==
                    protected_edges.end();
            });
        if (discard == plan.proofs.end()) return {};
        plan.proofs.erase(discard);
    }
    return plan;
}

} // namespace Slic3r::GUI
