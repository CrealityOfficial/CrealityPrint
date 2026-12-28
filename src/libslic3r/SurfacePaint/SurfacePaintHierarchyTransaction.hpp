#ifndef slic3r_SurfacePaintHierarchyTransaction_hpp_
#define slic3r_SurfacePaintHierarchyTransaction_hpp_

#include "SurfacePaintHierarchy.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace Slic3r {

inline constexpr uint32_t kSurfacePaintHierarchyTransactionVersion = 2u;

// One source-facet-root replacement in a canonical logical transaction. An
// empty node vector represents the implicit default root. Every non-empty
// vector starts with root and contains only descendants of that root. Physical
// GPU handles and hidden rollback pages are deliberately excluded.
struct SurfacePaintHierarchyRootReplacement
{
    SurfacePaintCellKey root;
    SurfacePaintHierarchyNodes before_nodes;
    SurfacePaintHierarchyNodes after_nodes;

    bool operator==(const SurfacePaintHierarchyRootReplacement& other) const;
};

// Stroke-granular logical before/after transaction. Revisions are owned by the
// caller/Store boundary; the hierarchy module merely verifies that one forward
// application advances the same mesh/domain by exactly one commit revision.
// Hashes identify canonical visible+structural state and never include GPU page
// identity. replacements are strictly sorted by root facet and contain no no-op.
struct SurfacePaintHierarchyTransaction
{
    uint32_t transaction_version = kSurfacePaintHierarchyTransactionVersion;
    SurfacePaintRevision before_revision;
    SurfacePaintRevision after_revision;
    SurfacePaintState default_state = SurfacePaintState::Unpainted;
    uint64_t before_hash = 0u;
    uint64_t after_hash = 0u;
    SurfacePaintHostVector<SurfacePaintHierarchyRootReplacement, SurfacePaintHostMemoryKind::Directory> replacements;
};

enum class SurfacePaintHierarchyTransactionDirection : uint8_t
{
    Forward = 0,
    Reverse = 1
};

enum class SurfacePaintHierarchyTransactionStatus : uint8_t
{
    Success = 0,
    NoChange,
    InvalidInput,
    InvalidSnapshot,
    IncompleteTouchedRoots,
    RevisionMismatch,
    LogicalHashMismatch,
    NodeBudgetExceeded
};

const char* surface_paint_hierarchy_transaction_status_name(
    SurfacePaintHierarchyTransactionStatus status);

// Builds the minimal set of root replacements selected by touched_roots. Both
// snapshots must be canonical and differ only below those roots. The builder
// proves completeness by applying the replacement set to before_snapshot and
// requiring exact equality with after_snapshot; it never trusts a hash alone.
SurfacePaintHierarchyTransactionStatus surface_paint_build_hierarchy_transaction(
    const SurfacePaintHierarchySnapshot& before_snapshot,
    const SurfacePaintHierarchySnapshot& after_snapshot,
    const SurfacePaintRevision& before_revision,
    const SurfacePaintRevision& after_revision,
    const std::vector<SurfacePaintCellKey>& touched_roots,
    SurfacePaintHierarchyTransaction& out_transaction);

// Same contract as surface_paint_build_hierarchy_transaction but consumes
// precomputed logical hashes and may skip the whole-snapshot confinement scan
// when assume_confined is true (caller already proved the touched root set).
SurfacePaintHierarchyTransactionStatus
surface_paint_build_hierarchy_transaction_verified(
    const SurfacePaintHierarchySnapshot& before_snapshot,
    const SurfacePaintHierarchySnapshot& after_snapshot,
    uint64_t before_hash,
    uint64_t after_hash,
    const SurfacePaintRevision& before_revision,
    const SurfacePaintRevision& after_revision,
    const std::vector<SurfacePaintCellKey>& touched_roots,
    bool assume_confined,
    SurfacePaintHierarchyTransaction& out_transaction);

// Applies forward or reverse on a private candidate, validates the full target
// snapshot, enforces node_budget, then publishes hierarchy and revision together
// at this CPU boundary. Any failure leaves both caller-owned outputs unchanged.
// This is the logical authority reference; a GPU implementation must separately
// roll back physical node tuples/pages before it may report the same outcome.
SurfacePaintHierarchyTransactionStatus surface_paint_apply_hierarchy_transaction(
    SurfacePaintSparseHierarchy& hierarchy,
    SurfacePaintRevision& revision,
    const SurfacePaintHierarchyTransaction& transaction,
    SurfacePaintHierarchyTransactionDirection direction,
    size_t node_budget);

} // namespace Slic3r

#endif // slic3r_SurfacePaintHierarchyTransaction_hpp_
