#ifndef slic3r_SurfacePaintSparseStructuralStore_hpp_
#define slic3r_SurfacePaintSparseStructuralStore_hpp_

#include "SurfacePaintHierarchyTransaction.hpp"

#include <memory>

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace Slic3r {

// Version 3 includes the subdivision in both canonical identity lanes. The format contains only
// source-facet logical keys and node values. GPU page slots, allocator epochs,
// generations, fences, and GL names are runtime residency and must never be
// added to this transaction or to retained undo history.
inline constexpr uint32_t kSurfacePaintSparseStructuralTransactionVersion = 3u;
inline constexpr uint32_t kSurfacePaintSparseStructuralHashVersion        = 2u;
inline constexpr uint32_t kSurfacePaintSparseStructuralCandidateVersion   = 2u;
inline constexpr uint32_t kSurfacePaintSparseStructuralHistoryProbeVersion = 2u;

// Shared finite per-mesh history-retention contract for the sparse structural
// authority and its explicit compatibility projection. Only the newest undo
// units are retained. Redo remains the reversible suffix created by Undo and
// is never independently truncated; a value of zero explicitly disables undo
// retention without changing publication semantics.
inline constexpr size_t kSurfacePaintDefaultHistoryHorizon = 256u;

// Publication identity for one canonical hierarchy value. visible_hash uses
// the versioned logical-state hash (keys, kinds, states, and subdivisions).
// structure_hash independently hashes keys, kinds and subdivisions without
// categorical labels. explicit_node_count is checked in addition to both
// hashes so node-budget admission never depends on a hash collision.
struct SurfacePaintSparseStructuralIdentity
{
    uint32_t identity_version  = kSurfacePaintSparseStructuralHashVersion;
    uint64_t visible_hash      = 0u;
    uint64_t structure_hash    = 0u;
    uint64_t explicit_node_count = 0u;

    bool operator==(const SurfacePaintSparseStructuralIdentity& other) const;
    bool operator!=(const SurfacePaintSparseStructuralIdentity& other) const
    {
        return !(*this == other);
    }
};

// Complete logical before/after value for one source-facet root. Empty nodes
// mean the implicit default-valued root. Non-empty vectors are canonical
// root-first subtrees and therefore retain an overridden mixed subtree for the
// entire undo horizon without retaining any physical GPU allocation.
struct SurfacePaintSparseStructuralRootReplacement
{
    SurfacePaintCellKey root;
    SurfacePaintHierarchyNodes before_nodes;
    SurfacePaintHierarchyNodes after_nodes;
    SurfacePaintSparseStructuralIdentity before_identity;
    SurfacePaintSparseStructuralIdentity after_identity;

    bool operator==(const SurfacePaintSparseStructuralRootReplacement& other) const;
    bool operator!=(const SurfacePaintSparseStructuralRootReplacement& other) const
    {
        return !(*this == other);
    }
};

// Canonical stroke transaction consumed by the structural Store boundary.
// replacements are strictly sorted by root logical key and contain no no-op.
// The builder accepts touched roots in arbitrary order, but publication order
// and hashes are independent of that input order. Revisions belong to the CPU
// Store; one normal forward publication advances commit_revision exactly once.
struct SurfacePaintSparseStructuralTransaction
{
    uint32_t transaction_version = kSurfacePaintSparseStructuralTransactionVersion;
    SurfacePaintRevision before_revision;
    SurfacePaintRevision after_revision;
    SurfacePaintState default_state = SurfacePaintState::Unpainted;
    SurfacePaintSparseStructuralIdentity before_identity;
    SurfacePaintSparseStructuralIdentity after_identity;
    SurfacePaintHostVector<SurfacePaintSparseStructuralRootReplacement, SurfacePaintHostMemoryKind::Directory> replacements;

    bool operator==(const SurfacePaintSparseStructuralTransaction& other) const;
    bool operator!=(const SurfacePaintSparseStructuralTransaction& other) const
    {
        return !(*this == other);
    }
};

enum class SurfacePaintSparseStructuralDirection : uint8_t
{
    Forward = 0,
    Reverse = 1
};

enum class SurfacePaintSparseStructuralStoreStatus : uint8_t
{
    Applied = 0,
    NoChange,
    Cancelled,
    InvalidInput,
    InvalidSnapshot,
    RevisionMismatch,
    VisibleHashMismatch,
    StructureHashMismatch,
    RootSourceMismatch,
    NodeBudgetExceeded,
    CandidateNotReady,
    NoUndo,
    NoRedo
};

const char* surface_paint_sparse_structural_store_status_name(
    SurfacePaintSparseStructuralStoreStatus status);

// Scalar-only description of one logical Store value. For current,
// logical_revision is the live Store revision. For undo/redo it is the
// original transaction-side revision associated with the target identity;
// apply_history() deliberately does not restore this revision and instead
// publishes a new synthetic revision by advancing the live commit revision.
struct SurfacePaintSparseStructuralHistoryTarget
{
    bool available = false;
    SurfacePaintRevision logical_revision;
    SurfacePaintSparseStructuralIdentity identity;
};

// O(1) read-only view of the current value and the immediately reachable
// history targets. No hierarchy or transaction payload is copied or replayed.
// A failed probe leaves the caller's output unchanged.
struct SurfacePaintSparseStructuralHistoryProbe
{
    uint32_t probe_version =
        kSurfacePaintSparseStructuralHistoryProbeVersion;
    size_t history_horizon = 0u;
    size_t history_size = 0u;
    size_t history_cursor = 0u;
    SurfacePaintSparseStructuralHistoryTarget current;
    SurfacePaintSparseStructuralHistoryTarget undo;
    SurfacePaintSparseStructuralHistoryTarget redo;
};

// Computes the two canonical CPU identities without mutating the hierarchy.
// Invalid snapshots return false and leave out_identity unchanged. The
// structure hash is field-wise little-endian FNV-1a and excludes native object
// padding, allocation order, revision, and every GPU residency field.
bool surface_paint_sparse_structural_identity(
    const SurfacePaintHierarchySnapshot& snapshot,
    SurfacePaintSparseStructuralIdentity& out_identity);

// Incremental form of the canonical snapshot identity contract. The caller
// supplies the final canonical node count up front, then appends nodes in the
// exact snapshot order. Page-backed authority uses this to hash a baseline plus
// terminal changed roots without allocating a model-sized target snapshot.
// This computes identity only; its caller must separately prove canonical tree
// grammar and complete changed-root coverage.
class SurfacePaintSparseStructuralIdentityBuilder
{
public:
    bool begin(SurfacePaintState default_state,
               uint64_t explicit_node_count) noexcept;
    bool append(const SurfacePaintHierarchyNodeSnapshot& node) noexcept;
    bool finish(SurfacePaintSparseStructuralIdentity& out_identity) noexcept;

private:
    SurfacePaintSparseStructuralIdentity m_identity;
    SurfacePaintCellKey m_last_key;
    uint64_t m_expected_node_count = 0u;
    uint64_t m_appended_node_count = 0u;
    bool m_started = false;
    bool m_has_last_key = false;
    bool m_failed = false;
};

SurfacePaintSparseStructuralIdentity surface_paint_sparse_structural_identity(
    const SurfacePaintSparseHierarchy& hierarchy);

// A validation result owns the exact immutable snapshot and hierarchy it proves.
// Copies share those owners; editing the original snapshot uses block COW and
// cannot invalidate this receipt. Callers cannot supply an identity or mark an
// arbitrary payload verified. Only validate() and the live Store can create it.
class SurfacePaintSparseStructuralSnapshotReceipt
{
public:
    bool valid() const noexcept { return m_snapshot != nullptr && m_hierarchy != nullptr; }
    const SurfacePaintHierarchySnapshot& snapshot() const { return *m_snapshot; }
    const SurfacePaintSparseStructuralIdentity& identity() const { return m_identity; }
    std::shared_ptr<const SurfacePaintSparseHierarchy> hierarchy_shared() const { return m_hierarchy; }
    static bool validate(const SurfacePaintHierarchySnapshot& snapshot,
                         SurfacePaintSparseStructuralSnapshotReceipt& out_receipt);
private:
    friend class SurfacePaintSparseStructuralStore;
    friend class SurfacePaintSparseStructuralCompletedRoots;
    friend class SurfacePaintSparseStructuralSnapshotBuilder;
    std::shared_ptr<const SurfacePaintHierarchySnapshot> m_snapshot;
    std::shared_ptr<const SurfacePaintSparseHierarchy> m_hierarchy;
    SurfacePaintSparseStructuralIdentity m_identity;
};

// A full canonical projection, never an incremental history update. Nodes are
// hashed as they arrive; each completed root independently checks the same
// active-child grammar and uniform-collapse rule as snapshot validation. Only a
// complete stream with the exact declared count can produce a receipt.
class SurfacePaintSparseStructuralSnapshotBuilder
{
public:
    bool begin(SurfacePaintState default_state, uint64_t explicit_node_count) noexcept;
    bool append(const SurfacePaintHierarchyNodeSnapshot& node);
    bool finish(SurfacePaintSparseStructuralSnapshotReceipt& out_receipt);
    size_t size() const noexcept { return m_snapshot.nodes.size(); }
private:
    bool finish_root();
    SurfacePaintHierarchySnapshot m_snapshot;
    SurfacePaintSparseStructuralIdentityBuilder m_identity;
    size_t m_root_begin = 0u;
    uint32_t m_facet = 0u;
    bool m_started = false, m_have_root = false, m_failed = false;
};

// Optional preparation of roots whose frozen GPU input has finished. Owns
// independently validated immutable replacements; no live Store is changed.
// Final preparation reuses a root only when every before/after block span is
// the exact same retained payload. A stale hint safely falls back to hashing.
class SurfacePaintSparseStructuralCompletedRoots
{
public:
    static bool prepare(const SurfacePaintSparseStructuralSnapshotReceipt& before,
                        const SurfacePaintHierarchySnapshot& completed_snapshot,
                        const std::vector<SurfacePaintCellKey>& roots,
                        SurfacePaintSparseStructuralCompletedRoots& out);
    size_t size() const noexcept { return m_payload ? m_payload->replacements.size() : 0u; }
private:
    friend class SurfacePaintSparseStructuralStore;
    struct Payload {
        std::shared_ptr<const SurfacePaintSparseHierarchy> source;
        SurfacePaintSparseStructuralIdentity source_identity;
        // Includes completed roots whose final value equals the baseline. This
        // lets final Store preparation prove complete touched-root coverage
        // without scanning every node in both whole-model snapshots.
        SurfacePaintHostVector<SurfacePaintCellKey, SurfacePaintHostMemoryKind::Directory>
            completed_roots;
        SurfacePaintHostVector<SurfacePaintSparseStructuralRootReplacement, SurfacePaintHostMemoryKind::Directory> replacements;
    };
    std::shared_ptr<const Payload> m_payload;
};

// Builds full logical root replacements from canonical before/after values.
// touched_roots may be unordered but may not contain duplicates. Completeness
// is proven by the existing hierarchy transaction builder, so a changed root
// omitted by the caller is rejected. Failure leaves out_transaction unchanged.
SurfacePaintSparseStructuralStoreStatus surface_paint_build_sparse_structural_transaction(
    const SurfacePaintHierarchySnapshot& before_snapshot,
    const SurfacePaintHierarchySnapshot& after_snapshot,
    const SurfacePaintRevision& before_revision,
    const SurfacePaintRevision& after_revision,
    const std::vector<SurfacePaintCellKey>& touched_roots,
    SurfacePaintSparseStructuralTransaction& out_transaction);

// Verified variant that consumes precomputed identities/hashes and may skip the
// whole-snapshot confinement scan when assume_confined is true. The caller must
// guarantee the touched-root set exactly covers all differences.
SurfacePaintSparseStructuralStoreStatus
surface_paint_build_sparse_structural_transaction_verified(
    const SurfacePaintHierarchySnapshot& before_snapshot,
    const SurfacePaintHierarchySnapshot& after_snapshot,
    const SurfacePaintSparseStructuralIdentity& before_identity,
    const SurfacePaintSparseStructuralIdentity& after_identity,
    uint64_t before_hash,
    uint64_t after_hash,
    const SurfacePaintRevision& before_revision,
    const SurfacePaintRevision& after_revision,
    const std::vector<SurfacePaintCellKey>& touched_roots,
    bool assume_confined,
    SurfacePaintSparseStructuralTransaction& out_transaction);

// Applies one direction on a private CPU value and publishes hierarchy plus
// revision only after exact root-source, visible hash, structure hash, target
// snapshot, and node-budget validation. All failures leave both outputs
// unchanged. Reverse application restores overridden subtrees bit-exactly.
SurfacePaintSparseStructuralStoreStatus surface_paint_apply_sparse_structural_transaction(
    SurfacePaintSparseHierarchy& hierarchy,
    SurfacePaintRevision& revision,
    const SurfacePaintSparseStructuralTransaction& transaction,
    SurfacePaintSparseStructuralDirection direction,
    size_t node_budget);

class SurfacePaintSparseStructuralStore;

// Private, unpublished result of applying one forward transaction. It owns a
// immutable block-backed CPU hierarchy and no GL or selector state. Callers can inspect identity
// but cannot mutate the retained transaction or candidate. Destroying or
// cancelling it is sufficient rollback because Store state was never changed.
class SurfacePaintSparseStructuralCandidate
{
public:
    SurfacePaintSparseStructuralCandidate() = default;

    bool ready() const { return m_ready; }
    uint32_t candidate_version() const { return m_candidate_version; }
    const SurfacePaintRevision& revision() const { return m_revision; }
    const SurfacePaintSparseStructuralIdentity& identity() const { return m_identity; }
    const SurfacePaintSparseHierarchy& hierarchy() const
    {
        static const SurfacePaintSparseHierarchy empty;
        return m_hierarchy != nullptr ? *m_hierarchy : empty;
    }

private:
    friend class SurfacePaintSparseStructuralStore;

    void clear();

    uint32_t m_candidate_version = kSurfacePaintSparseStructuralCandidateVersion;
    bool m_ready = false;
    SurfacePaintRevision m_revision;
    SurfacePaintSparseStructuralIdentity m_identity;
    // Immutable hierarchy shared with the published Store; copies of the
    // candidate share the same value and publish moves the pointer.
    std::shared_ptr<const SurfacePaintSparseHierarchy> m_hierarchy;
    SurfacePaintSparseStructuralTransaction m_transaction;
    // Only prepare_from_receipts() constructs this immutable, already checked
    // transaction. Its exact source owner prevents reuse after Store changes.
    std::shared_ptr<const SurfacePaintSparseStructuralTransaction> m_verified_transaction;
    std::shared_ptr<const SurfacePaintSparseHierarchy> m_verified_source_hierarchy;
};

// CPU reference for P4H-W3 candidate publication and retained structural
// history. The owner must serialize all methods; this class performs no thread
// locking and owns no renderer, Model, selector, persistence, or GL resources.
// prepare() never changes committed state, publish() is one failure-atomic
// swap, and undo/redo retain root before/after subtrees as logical history.
class SurfacePaintSparseStructuralStore
{
public:
    SurfacePaintSparseStructuralStore() :
        m_hierarchy(surface_paint_host_shared<const SurfacePaintSparseHierarchy>())
    {}
    explicit SurfacePaintSparseStructuralStore(size_t history_horizon) :
        m_history_horizon(history_horizon),
        m_hierarchy(surface_paint_host_shared<const SurfacePaintSparseHierarchy>())
    {}

    // Initializes a complete committed value on a temporary Store. Failure
    // leaves out_store unchanged. node_budget is a hard explicit-node limit,
    // not bytes of a CPU container or capacity of a physical GPU page pool.
    static SurfacePaintSparseStructuralStoreStatus build(
        const SurfacePaintRevision& revision,
        size_t node_budget,
        const SurfacePaintSparseHierarchy& hierarchy,
        SurfacePaintSparseStructuralStore& out_store);

    // Trusted persistence/import counterpart to build(). The caller supplies
    // an immutable hierarchy whose canonical snapshot and exact identity were
    // already validated by the versioned decoder. This preserves the shared
    // value without an O(node count) map copy; publication still verifies the
    // identity version/count and hard logical node budget before swapping.
    static SurfacePaintSparseStructuralStoreStatus build_shared_verified(
        const SurfacePaintRevision& revision, size_t node_budget,
        std::shared_ptr<const SurfacePaintSparseHierarchy> hierarchy,
        const SurfacePaintSparseStructuralIdentity& verified_identity,
        SurfacePaintSparseStructuralStore& out_store);

    const SurfacePaintRevision& revision() const { return m_revision; }
    size_t node_budget() const { return m_node_budget; }
    const SurfacePaintSparseHierarchy& hierarchy() const { return *m_hierarchy; }
    // Returns an immutable lease to the current hierarchy value. Stroke-local
    // private-next workers use this to snapshot the exact committed baseline on
    // a background thread without copying a multi-million-node std::map on the
    // pointer-down path. Publication replaces the Store pointer; it never
    // mutates a leased value.
    std::shared_ptr<const SurfacePaintSparseHierarchy> hierarchy_shared() const
    {
        return m_hierarchy;
    }
    SurfacePaintSparseStructuralIdentity identity() const;
    SurfacePaintSparseStructuralSnapshotReceipt snapshot_receipt() const;
    // Builds a private current-value view that shares the immutable hierarchy
    // and cached identity but deliberately carries no Undo/Redo transactions.
    // It is used only for already-current history preflight, where copying a
    // very large retained structural transaction would add no directional evidence.
    SurfacePaintSparseStructuralStore current_value_without_history() const;
    size_t history_horizon() const { return m_history_horizon; }
    size_t history_size() const { return m_history.size(); }
    size_t history_cursor() const { return m_history_cursor; }
    size_t undo_depth() const { return m_history_cursor; }
    size_t redo_depth() const { return m_history.size() - m_history_cursor; }

    // Reads only the cached current identity plus the before/after identities
    // of the two adjacent immutable transactions. Cursor bounds, null owners,
    // transaction/identity versions and adjacent source identities are checked
    // before out_probe is replaced. The method never computes identity(),
    // snapshots the hierarchy, copies a transaction, or performs history replay.
    SurfacePaintSparseStructuralStoreStatus probe_history_targets(
        SurfacePaintSparseStructuralHistoryProbe& out_probe) const noexcept;

    // Validates and applies a transaction to an unpublished shared-block candidate.
    // out_candidate is replaced only on success. This is the point at which a
    // runtime may still choose whole-stroke legacy fallback without changing
    // committed Store state.
    SurfacePaintSparseStructuralStoreStatus prepare(
        const SurfacePaintSparseStructuralTransaction& transaction,
        SurfacePaintSparseStructuralCandidate& out_candidate) const;

    // Fast-path prepare when the caller already owns the exact canonical after
    // snapshot. Builds the candidate hierarchy directly from that snapshot
    // instead of copying the live Store and replaying every replacement.
    SurfacePaintSparseStructuralStoreStatus prepare_verified(
        const SurfacePaintSparseStructuralTransaction& transaction,
        const SurfacePaintHierarchySnapshot& after_snapshot,
        SurfacePaintSparseStructuralCandidate& out_candidate) const;

    // Same failure-atomic contract as prepare_verified(), but consumes a
    // hierarchy already bulk-built by the private-next checkpoint pipeline.
    // The shared value must represent after_snapshot exactly. Normal builds
    // trust the independently validated snapshot/identity tuple and avoid a
    // second O(nodes) hierarchy construction; opt-in full verification still
    // compares the complete shared hierarchy against after_snapshot.
    SurfacePaintSparseStructuralStoreStatus prepare_verified_shared(
        const SurfacePaintSparseStructuralTransaction& transaction,
        const SurfacePaintHierarchySnapshot& after_snapshot,
        std::shared_ptr<const SurfacePaintSparseHierarchy> after_hierarchy,
        SurfacePaintSparseStructuralCandidate& out_candidate) const;

    // Builds root replacements directly from immutable validation receipts.
    // Checks complete touched-root coverage and the exact current source owner;
    // computes each changed root identity once. Output transaction is an
    // independent copy for inspection and cannot alter candidate/history proof.
    SurfacePaintSparseStructuralStoreStatus prepare_from_receipts(
        const SurfacePaintSparseStructuralSnapshotReceipt& before,
        const SurfacePaintSparseStructuralSnapshotReceipt& after,
        const SurfacePaintRevision& after_revision,
        const std::vector<SurfacePaintCellKey>& touched_roots,
        SurfacePaintSparseStructuralTransaction& out_transaction,
        SurfacePaintSparseStructuralCandidate& out_candidate,
        const std::vector<SurfacePaintSparseStructuralCompletedRoots>* completed_roots = nullptr) const;

    // Publishes a ready candidate only if the live Store still has its exact
    // base revision and identities. Successful publication appends one logical
    // history entry and clears the redo tail; no replay is permitted afterward.
    SurfacePaintSparseStructuralStoreStatus publish(
        SurfacePaintSparseStructuralCandidate& candidate);

    // Discards candidate-owned logical values. The committed Store and history
    // are unchanged, which makes stroke Cancel independent of GPU rollback.
    SurfacePaintSparseStructuralStoreStatus cancel(
        SurfacePaintSparseStructuralCandidate& candidate) const;

    // Undo and redo restore exact retained root values but advance the live
    // commit revision monotonically. They never reuse the original transaction
    // revision, and every replay is validated on a private hierarchy first.
    SurfacePaintSparseStructuralStoreStatus undo();
    SurfacePaintSparseStructuralStoreStatus redo();

private:
    SurfacePaintSparseStructuralStoreStatus apply_history(bool reverse);

    SurfacePaintRevision m_revision;
    size_t m_node_budget = 0u;
    size_t m_history_horizon = kSurfacePaintDefaultHistoryHorizon;
    // Immutable committed hierarchy. Copies of the Store share this value
    // (O(1)); publish replaces the pointer with the candidate's hierarchy and
    // undo/redo assemble a fresh directory sharing unchanged and restored blocks.
    std::shared_ptr<const SurfacePaintSparseHierarchy> m_hierarchy;
    // Retained transactions are immutable and shared across unpublished Store
    // candidates. Preparing/dry-publishing the next revision therefore copies
    // only a bounded vector of shared owners instead of deep-copying every
    // historical root replacement on the mouse-up path.
    SurfacePaintHostVector<std::shared_ptr<const SurfacePaintSparseStructuralTransaction>, SurfacePaintHostMemoryKind::Directory>
        m_history;
    size_t m_history_cursor = 0u;
    // identity() is O(facet/node count) and is called several times per
    // commit; the value is stable for the immutable committed hierarchy, so
    // cache it and invalidate on every mutation (publish/undo/redo).
    mutable SurfacePaintSparseStructuralIdentity m_cached_identity;
    mutable bool m_identity_cache_valid = false;
};

} // namespace Slic3r

#endif // slic3r_SurfacePaintSparseStructuralStore_hpp_
