#ifndef slic3r_SurfacePaintWorkingState_hpp_
#define slic3r_SurfacePaintWorkingState_hpp_

#include "SurfacePaintCoverage.hpp"
#include "SurfacePaintHierarchy.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace Slic3r {

// One classifier/coverage terminal ready to update a sparse working tree. The
// key is logical and allocation independent; estimate is the conservative
// categorical decision produced for that exact key. This value owns no mesh,
// GPU page, GL object, or pointer and may therefore cross CPU worker threads as
// long as the containing vector is itself synchronized by its owner.
struct SurfacePaintHierarchyTerminalUpdate
{
    SurfacePaintCellKey    key;
    PaintCoverageEstimate estimate;

    bool operator==(const SurfacePaintHierarchyTerminalUpdate& other) const
    {
        return key == other.key && estimate == other.estimate;
    }
    bool operator!=(const SurfacePaintHierarchyTerminalUpdate& other) const
    {
        return !(*this == other);
    }
};

// Atomic batch status. Values are intentionally stable telemetry codes for the
// hierarchy-authority rollout. A failed batch never changes the caller's tree.
enum class SurfacePaintWorkingStateStatus : uint8_t
{
    Success = 0,
    InvalidPrecisionContract,
    InvalidTargetState,
    InvalidNodeBudget,
    InvalidTerminal,
    DuplicateTerminal,
    OverlappingTerminal,
    ApplyFailed,
    NodeBudgetExceeded
};

const char* surface_paint_working_state_status_name(SurfacePaintWorkingStateStatus status);

// Deterministic evidence returned for every batch. before/after hashes describe
// canonical logical state rather than physical allocation order. touched_roots
// is sorted and unique and is safe to use as the input to a later structural
// transaction diff; it never contains a GPU slot or generation. Counts describe
// the validated input even when the candidate is rejected by the node budget.
struct SurfacePaintWorkingStateReport
{
    SurfacePaintWorkingStateStatus status = SurfacePaintWorkingStateStatus::Success;
    uint64_t input_terminal_count = 0;
    uint64_t outside_terminal_count = 0;
    uint64_t inside_terminal_count = 0;
    uint64_t boundary_terminal_count = 0;
    uint64_t accepted_terminal_count = 0;
    // Number of canonical uniform writes after recursively replacing four
    // accepted same-state siblings with their parent. This is never greater
    // than accepted_terminal_count and exposes pre-write compaction efficacy.
    uint64_t applied_uniform_write_count = 0;
    size_t   explicit_nodes_before = 0;
    size_t   explicit_nodes_after = 0;
    size_t   explicit_nodes_peak = 0;
    uint64_t logical_hash_before = 0;
    uint64_t logical_hash_after = 0;
    bool     changed = false;
    std::vector<SurfacePaintCellKey> touched_roots;
};

// Canonically reduces a non-overlapping set of equal-state uniform writes.
// Four complete siblings become their parent and the reduction repeats toward
// the root. Input order is irrelevant; invalid, duplicate, or overlapping keys
// reject atomically. The helper owns no hierarchy and is shared by stroke
// application and exact explicit-domain seed import.
bool surface_paint_coalesce_uniform_keys(
    const std::vector<SurfacePaintCellKey>& keys,
    std::vector<SurfacePaintCellKey>& out_keys);

// Applies one non-overlapping terminal set to hierarchy as an atomic candidate
// transaction. Outside terminals are no-ops. Inside terminals replace their
// complete logical subtree with target_state. Boundary terminals do the same
// only when the conservative coverage lower bound satisfies precision_contract.
// Sibling subtrees are collapsed after all writes so repeated equal strokes are
// idempotent and the published tree remains canonical.
//
// The function copies hierarchy before mutation and publishes by move only after
// every update and the final explicit-node budget check succeed. node_budget is
// a logical reference limit (also capped by precision_contract.max_cells), not
// a GPU byte budget; the GPU allocator must independently reserve pages before
// publishing a matching command stream. Terminals may arrive in any order but
// duplicate keys or ancestor/descendant overlap are rejected because they would
// make a supposedly parallel classifier batch order-dependent.
bool surface_paint_apply_working_state_batch(
    SurfacePaintSparseHierarchy& hierarchy,
    const std::vector<SurfacePaintHierarchyTerminalUpdate>& terminals,
    SurfacePaintState target_state,
    const PaintPrecisionContract& precision_contract,
    size_t node_budget,
    SurfacePaintWorkingStateReport& out_report);

// Applies the same logical contract directly to an isolated caller-owned
// candidate. It avoids the atomic wrapper's full hierarchy copy and accepts the
// already proven canonical baseline hash. Failure may leave candidate partially
// mutated, so this entry point is valid only when the caller will discard that
// private candidate on failure; committed/shared hierarchies must use the
// failure-atomic wrapper above.
bool surface_paint_apply_working_state_batch_to_private_candidate(
    SurfacePaintSparseHierarchy& candidate,
    const std::vector<SurfacePaintHierarchyTerminalUpdate>& terminals,
    SurfacePaintState target_state,
    const PaintPrecisionContract& precision_contract,
    size_t node_budget,
    uint64_t canonical_hash_before,
    SurfacePaintHierarchySnapshot* out_canonical_snapshot_after,
    SurfacePaintWorkingStateReport& out_report);

// Applies an already accepted equal-state write set after canonical sibling
// coalescing. The function revalidates and normalizes the keys before mutation,
// then uses the same private-candidate budget/hash publication contract as the
// terminal entry point. It exists so bounded runtime admission can be evaluated
// against canonical writes without relabelling a coalesced parent as a geometric
// Inside classifier result. The candidate remains private and discard-on-failure.
bool surface_paint_apply_uniform_write_keys_to_private_candidate(
    SurfacePaintSparseHierarchy& candidate,
    const std::vector<SurfacePaintCellKey>& uniform_write_keys,
    SurfacePaintState target_state,
    const PaintPrecisionContract& precision_contract,
    size_t node_budget,
    uint64_t canonical_hash_before,
    SurfacePaintHierarchySnapshot* out_canonical_snapshot_after,
    SurfacePaintWorkingStateReport& out_report);

} // namespace Slic3r

#endif // slic3r_SurfacePaintWorkingState_hpp_
