#ifndef slic3r_GUI_GpuPaintCommitCoordinator_hpp_
#define slic3r_GUI_GpuPaintCommitCoordinator_hpp_

#include "RootOverlay.hpp"

#include "libslic3r/SurfacePaint/SurfacePaintSparseStructuralStore.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintStore.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <vector>

namespace Slic3r::GUI {

// CPU-only boundary between a validated GPU journal and the unique
// committed SurfacePaintStore snapshot for one runtime mesh. It owns Store
// values, stroke-granular undo/redo journals, and atomic immutable snapshot
// publishers, but no GL names, selector, ModelVolume, persistence data, or
// application snapshot. The GUI owner serializes mutation; immutable published
// snapshots may be loaded by other threads through the snapshot publisher.

enum class GpuPaintStoreCommitError : uint8_t {
    None = 0,
    InvalidInput,
    RevisionMismatch,
    DomainLayoutMismatch,
    BaselineBuildFailed,
    ExpectedStateBuildFailed,
    StoreApplyFailed,
    PublishConflict
};

// Logical projection for one runtime mesh and revision. In the legacy mode,
// keys/states form the complete partition. In implicit-root mode they form the
// sorted non-default seed used only to establish a new projection epoch; later
// commits carry metadata plus a sparse journal. No key may be a physical slot.
// volume_id is scoped to this per-mesh Store until the persistence adapter
// supplies durable model identity. Values are borrowed for the call only.
struct GpuPaintStoreDomainState {
    SurfacePaintStoreRevision        revision;
    SurfacePaintVolumeId             volume_id = kSurfacePaintInvalidVolumeId;
    uint32_t                         facet_count = 0u;
    // HierarchyAuthority uses one logical L0 cell per source facet. In this
    // mode keys/states are the sparse non-default seed needed only when the
    // coordinator has no matching live Store; an established Store advances
    // from its immutable sparse value plus journal deltas without rebuilding a
    // facet-count-sized partition.
    bool                             implicit_root_projection = false;
    std::vector<SurfacePaintCellKey> keys;
    std::vector<SurfacePaintState>   states;
};

// One fully read-back stroke transaction. In legacy mode, baseline/resulting
// are complete states. In implicit-root mode, baseline is an optional sparse
// seed and resulting is metadata-only; the coordinator independently derives
// the expected post-stroke hash from its live Store plus the canonical journal.
// stroke_seq is an ordering identity, not a GPU fence value.
struct GpuPaintStoreCommitRequest {
    int                                   mesh_idx = -1;
    uint64_t                              stroke_seq = 0u;
    GpuPaintStoreDomainState              baseline;
    GpuPaintStoreDomainState              resulting;
    std::vector<SurfacePaintJournalDelta> journal;
    // Structural hierarchy commits may change below the explicit compatibility
    // partition while every legacy cell remains numerically unchanged. In that
    // case this marker advances the projection Store revision and history with
    // an empty/no-op delta so both authorities stay on one monotonic timeline.
    bool force_revision_advance_on_no_change = false;
};

struct GpuPaintStoreCommitResult {
    bool                         published = false;
    bool                         no_change = false;
    GpuPaintStoreCommitError     error = GpuPaintStoreCommitError::None;
    SurfacePaintStoreResult      store_result = SurfacePaintStoreResult::Applied;
    size_t                       first_failed_item = size_t(-1);
    uint64_t                     logical_hash = 0u;
    SurfacePaintStoreRevision    published_revision;
    // HierarchyAuthority commits expose these counters so profiling can prove
    // that the hot mouse-up path used immutable root-page COW rather than a
    // full SurfacePaintStore/snapshot clone. They remain zero/false for the
    // untouched legacy path.
    bool                         persistent_root_overlay_used = false;
    bool                         constant_time_publication = false;
    uint64_t                     root_overlay_active_root_count = 0u;
    size_t                       root_overlay_allocated_page_count = 0u;
    size_t                       root_overlay_touched_page_count = 0u;
    size_t                       root_overlay_shared_page_count = 0u;
    size_t                       root_overlay_cloned_page_count = 0u;
    uint64_t                     root_overlay_hash_scan_root_count = 0u;
    uint64_t                     root_overlay_prepare_us = 0u;
    uint64_t                     root_overlay_publish_us = 0u;
};

enum class GpuPaintStoreHistoryError : uint8_t {
    None = 0,
    UnknownMesh,
    NoTransaction,
    RevisionMismatch,
    DomainLayoutMismatch,
    TargetStateMismatch,
    StoreApplyFailed,
    PublishConflict
};

// Result of one Store history transition. applied means one stroke journal was
// published in reverse (undo) or forward (redo); already_current means an
// external Model snapshot already describes the live Store. Both outcomes are
// successful and expose the exact immutable revision/hash to use when syncing
// the GPU display. No selector or GPU state is changed by this CPU-only value.
struct GpuPaintStoreHistoryResult {
    bool                         applied = false;
    bool                         already_current = false;
    // HierarchyAuthority may prove the loaded annotation against the canonical
    // structural Store while the legacy projection Store still contains an
    // older, lossy partition of the same revision. In that case the projection
    // is atomically rebuilt and its incompatible projection-only history is
    // retired; the structural Store continues to own the complete history.
    bool                         projection_rebased = false;
    GpuPaintStoreHistoryError    error = GpuPaintStoreHistoryError::None;
    SurfacePaintStoreResult      store_result = SurfacePaintStoreResult::Applied;
    uint64_t                     stroke_seq = 0u;
    uint64_t                     logical_hash = 0u;
    SurfacePaintStoreRevision    published_revision;
    size_t                       undo_depth = 0u;
    size_t                       redo_depth = 0u;
};

class GpuPaintCommitCoordinator
{
public:
    explicit GpuPaintCommitCoordinator(
        size_t history_horizon = kSurfacePaintDefaultHistoryHorizon) :
        m_history_horizon(history_horizon)
    {}

    // The coordinator and sparse structural Store use the same finite default
    // contract. A custom value is fixed for this coordinator's lifetime so no
    // live mesh can retain a different number of undo units.
    size_t history_horizon() const { return m_history_horizon; }

    // Drops every runtime Store, publisher, and history journal. Already loaded
    // immutable snapshots remain alive through shared ownership. This is the
    // explicit invalidation boundary for object deletion or wholesale rebuild.
    void reset();

    // Invalidates one mesh after its ModelVolume identity or geometry changes.
    // Stale transactions are destroyed rather than migrated across topology.
    void invalidate_mesh(int mesh_idx);

    // The legacy path validates/rebuilds a frozen Store baseline and publishes
    // its complete snapshot with one pointer CAS. The hierarchy path applies
    // the canonical root journal to immutable COW pages and publishes one
    // VersionPtr; it never constructs a full SurfacePaintStore candidate.
    // Every pre-publish failure preserves the prior Store/snapshot. A successful
    // return is the point after which the caller must never replay this stroke;
    // selector/source summaries are post-publish derived data. Caller-owned
    // serialization is required; this method performs no GL work.
    GpuPaintStoreCommitResult commit(const GpuPaintStoreCommitRequest& request);

    // Applies exactly one committed stroke journal in reverse/forward order.
    // Each successful call publishes one immutable Store snapshot and advances
    // commit_revision once. Failures preserve Store and both history stacks.
    GpuPaintStoreHistoryResult undo(int mesh_idx);
    GpuPaintStoreHistoryResult redo(int mesh_idx);

    // Reconciles a selector-derived complete domain after the application's
    // model Undo/Redo snapshot has loaded. The target must be either the live
    // state or exactly one adjacent stroke state; arbitrary model edits are
    // rejected so callers can invalidate/rebuild explicitly. This method owns
    // no GL work and never mutates target.
    GpuPaintStoreHistoryResult reconcile(int mesh_idx, const GpuPaintStoreDomainState& target);

    // Applies an explicitly selected adjacent history direction after a higher
    // fidelity structural/compatibility preflight resolved ambiguity that the
    // legacy projection hash cannot distinguish. direction must be -1 (undo),
    // 0 (already current), or +1 (redo); target still validates mesh/domain and
    // complete projected state before publication.
    GpuPaintStoreHistoryResult reconcile_direction(
        int mesh_idx, const GpuPaintStoreDomainState& target, int direction);

    // Rebuilds only the legacy projection Store after HierarchyAuthority has
    // independently proven that target is the exact loaded compatibility value
    // of canonical_revision. This is intentionally separate from reconcile():
    // adaptive hierarchy materialization may change explicit cell values without
    // changing the canonical revision, making projection hashes incomparable.
    // navigation_direction is -1/0/+1 and is used only to preserve the history
    // result semantics expected by the atomic structural publication caller.
    GpuPaintStoreHistoryResult rebase_authority_projection(
        int mesh_idx,
        const GpuPaintStoreDomainState& target,
        const SurfacePaintRevision& canonical_revision,
        int navigation_direction);

    bool has_mesh(int mesh_idx) const;

    // True when the next implicit-root request must carry a sparse baseline
    // seed (new mesh or changed mesh/domain identity). Matching live revisions
    // need only metadata and the stroke journal.
    bool requires_baseline_seed(
        int mesh_idx, const SurfacePaintStoreRevision& revision) const;

    // O(1) revision query used by interactive history admission. Unlike
    // committed_snapshot(), this never materializes a compatibility snapshot
    // from the persistent hierarchy root overlay.
    bool committed_revision(
        int mesh_idx, SurfacePaintStoreRevision& out_revision) const;

    // Acquires the currently committed immutable snapshot for diagnostics or a
    // compatibility adapter. Hierarchy mode materializes this complete value
    // on demand; interactive revision checks must use committed_revision().
    // Returns null for an unknown mesh and never changes committed state.
    std::shared_ptr<const SurfacePaintStoreSnapshot> committed_snapshot(int mesh_idx) const;

private:
    struct HistoryTransaction {
        uint64_t                              stroke_seq = 0u;
        SurfacePaintVolumeId                  volume_id = kSurfacePaintInvalidVolumeId;
        uint64_t                              mesh_revision = 0u;
        uint64_t                              domain_revision = 0u;
        uint64_t                              before_hash = 0u;
        uint64_t                              after_hash = 0u;
        std::vector<SurfacePaintJournalDelta> deltas;
        // Populated only by the hierarchy root-overlay path. The logical hash
        // immediately above is inseparable from its matching immutable
        // ContentPtr and is the trusted O(1) rebind proof for Undo/Redo.
        GpuPaintRootOverlayContentPtr          before_root_overlay;
        GpuPaintRootOverlayContentPtr          after_root_overlay;
        bool                                  force_revision_advance = false;
    };

    struct MeshEntry {
        // The mutable Store is preconstructed behind a unique owner so the
        // post-snapshot-CAS publication swaps only noexcept pointers. The Store
        // type itself does not promise noexcept swap/move assignment.
        std::unique_ptr<SurfacePaintStore> store;
        std::unique_ptr<SurfacePaintStoreSnapshotPublisher> publisher;
        GpuPaintRootOverlayVersionPtr root_overlay;
        uint32_t facet_count = 0u;
        std::vector<SurfacePaintCellKey> domain_keys;
        bool implicit_root_projection = false;
        std::vector<std::shared_ptr<const HistoryTransaction>> undo_stack;
        std::vector<std::shared_ptr<const HistoryTransaction>> redo_stack;
    };

    static SurfacePaintStoreResult build_store(const GpuPaintStoreDomainState& domain,
                                               const SurfacePaintStoreBudget&   budget,
                                               SurfacePaintStore&               out_store);

    GpuPaintStoreCommitResult commit_implicit_root(
        const GpuPaintStoreCommitRequest& request);

    GpuPaintStoreHistoryResult apply_history(int mesh_idx, bool reverse);
    GpuPaintStoreHistoryResult apply_implicit_root_history(
        int mesh_idx, bool reverse);

    size_t m_history_horizon = kSurfacePaintDefaultHistoryHorizon;
    std::map<int, MeshEntry> m_meshes;
};

const char* gpu_paint_store_commit_error_name(GpuPaintStoreCommitError error);
const char* gpu_paint_store_history_error_name(GpuPaintStoreHistoryError error);

} // namespace Slic3r::GUI

#endif // slic3r_GUI_GpuPaintCommitCoordinator_hpp_
