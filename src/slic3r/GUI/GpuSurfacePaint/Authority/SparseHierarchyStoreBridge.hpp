#ifndef slic3r_GUI_GpuPaintSparseHierarchyStoreBridge_hpp_
#define slic3r_GUI_GpuPaintSparseHierarchyStoreBridge_hpp_

// P4H-W3 CPU authority bridge.
//
// The bridge converts the already qualified W1 before/after hierarchy values
// into a versioned structural Store candidate before any authority publishes.
// It owns logical history only: source-facet keys, node kinds, categorical
// states, and revisions. GL names, page slots, allocator generations, fences,
// renderer state, TriangleSelector, and Model annotations are intentionally
// absent. A failed prepare or cancelled candidate cannot mutate the committed
// Store. publish() is legal only after the host has selected the structural
// route as the stroke's no-replay authority boundary.

#include "libslic3r/SurfacePaint/SurfacePaintSparseStructuralStore.hpp"

#include <algorithm>
#include <limits>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace Slic3r::GUI {

inline constexpr uint32_t kGpuPaintSparseHierarchyStoreBridgeVersion = 1u;
// Keep reload/import, journal canonicalization and stroke publication on the
// same Store capacity. The bridge treats node_budget as part of the owner's
// baseline identity, so independently configured limits cannot be reused.
struct GpuPaintHostResourceBudget {
    uint64_t compatibility_bytes = 0u;
    size_t hierarchy_nodes = 0u;
};

// Separate logical index limits from memory admission. Compact Store blocks,
// private journals, archive pages and preparation scratch acquire real byte
// capacity from one process ledger. Compatibility still has its independent
// exact-format materialization admission; it does not divide Store capacity by
// the former 224-byte/map-node worst-case estimate.
inline GpuPaintHostResourceBudget gpu_paint_host_resource_budget_for_memory(
    uint64_t physical_bytes)
{
    constexpr uint64_t gib = 1024ull * 1024ull * 1024ull;
    const uint64_t bytes = std::min<uint64_t>(
        std::max(gib, physical_bytes / 8u),
        uint64_t(std::numeric_limits<size_t>::max()) / 4u);
    const uint64_t nodes = uint64_t(std::numeric_limits<uint32_t>::max()) / 4u;
    return {bytes, static_cast<size_t>(nodes)};
}

const GpuPaintHostResourceBudget& gpu_paint_host_resource_budget() noexcept;
// Resample physical RAM at CPU preparation boundaries; never changes Store
// capacity/identity, GPU stroke residency snapshots or already-owned values.
void gpu_paint_refresh_host_memory_budget(const char* boundary, uint64_t stroke_id);
void gpu_paint_log_host_memory_rejection(const char* boundary, uint64_t stroke_id);
inline size_t gpu_paint_sparse_hierarchy_node_budget() noexcept
{
    return gpu_paint_host_resource_budget().hierarchy_nodes;
}

enum class GpuPaintSparseHierarchyStoreBridgeStatus : uint8_t {
    Prepared = 0,
    NoChange,
    Published,
    Cancelled,
    InvalidInput,
    BaselineMismatch,
    RevisionMismatch,
    TransactionRejected,
    CandidateRejected,
    PublishRejected
};

const char* gpu_paint_sparse_hierarchy_store_bridge_status_name(
    GpuPaintSparseHierarchyStoreBridgeStatus status);

// Shared heap indirection makes both owner capture and authority publication
// O(1). Stores are immutable between publications; the two explicit mutating
// history operations detach on write. This remains CPU-only and never crosses
// persistence, shader, or GL ownership boundaries.
class GpuPaintSparseHierarchyStoreSlot
{
public:
    GpuPaintSparseHierarchyStoreSlot()
        : m_store(std::make_shared<SurfacePaintSparseStructuralStore>())
    {}
    GpuPaintSparseHierarchyStoreSlot(
        const GpuPaintSparseHierarchyStoreSlot&) = default;
    GpuPaintSparseHierarchyStoreSlot(
        GpuPaintSparseHierarchyStoreSlot&&) noexcept = default;
    GpuPaintSparseHierarchyStoreSlot& operator=(
        const GpuPaintSparseHierarchyStoreSlot&) = default;
    GpuPaintSparseHierarchyStoreSlot& operator=(
        GpuPaintSparseHierarchyStoreSlot&&) noexcept = default;
    GpuPaintSparseHierarchyStoreSlot& operator=(
        const SurfacePaintSparseStructuralStore& store)
    {
        m_store = std::make_shared<SurfacePaintSparseStructuralStore>(store);
        return *this;
    }
    GpuPaintSparseHierarchyStoreSlot& operator=(
        SurfacePaintSparseStructuralStore&& store)
    {
        auto value = std::make_shared<SurfacePaintSparseStructuralStore>(
            std::move(store));
        m_store.swap(value);
        return *this;
    }

    // Adopt an immutable Store value produced by a canonical projection. The
    // shared hierarchy remains O(1); detach() preserves the slot's existing
    // copy-on-write behavior before any later mutable history operation.
    void assign_shared(
        std::shared_ptr<const SurfacePaintSparseStructuralStore> store)
    {
        m_store = store != nullptr ?
            std::const_pointer_cast<SurfacePaintSparseStructuralStore>(
                std::move(store)) :
            std::make_shared<SurfacePaintSparseStructuralStore>();
    }

    void swap(GpuPaintSparseHierarchyStoreSlot& other) noexcept
    {
        m_store.swap(other.m_store);
    }

    const SurfacePaintRevision& revision() const { return m_store->revision(); }
    size_t node_budget() const { return m_store->node_budget(); }
    const SurfacePaintSparseHierarchy& hierarchy() const
    {
        return m_store->hierarchy();
    }
    // Expose the same immutable value lease as the underlying structural
    // Store without leaking the slot's heap indirection. The Stage-4 worker
    // snapshots this value on its CPU thread; publication replaces the Store
    // pointer and never mutates a hierarchy held by an outstanding lease.
    std::shared_ptr<const SurfacePaintSparseHierarchy> hierarchy_shared() const
    {
        return m_store->hierarchy_shared();
    }
    SurfacePaintSparseStructuralSnapshotReceipt snapshot_receipt() const
    {
        return m_store->snapshot_receipt();
    }
    SurfacePaintSparseStructuralIdentity identity() const
    {
        return m_store->identity();
    }
    size_t history_horizon() const
    {
        return m_store != nullptr ? m_store->history_horizon() : 0u;
    }
    size_t history_size() const
    {
        return m_store != nullptr ? m_store->history_size() : 0u;
    }
    size_t history_cursor() const
    {
        return m_store != nullptr ? m_store->history_cursor() : 0u;
    }
    size_t undo_depth() const { return m_store->undo_depth(); }
    size_t redo_depth() const { return m_store->redo_depth(); }
    SurfacePaintSparseStructuralStoreStatus probe_history_targets(
        SurfacePaintSparseStructuralHistoryProbe& out_probe) const noexcept
    {
        return m_store != nullptr ?
            m_store->probe_history_targets(out_probe) :
            SurfacePaintSparseStructuralStoreStatus::InvalidInput;
    }
    SurfacePaintSparseStructuralStore current_value_without_history() const
    {
        return m_store->current_value_without_history();
    }
    SurfacePaintSparseStructuralStoreStatus undo()
    {
        detach();
        return m_store->undo();
    }
    SurfacePaintSparseStructuralStoreStatus redo()
    {
        detach();
        return m_store->redo();
    }

    operator const SurfacePaintSparseStructuralStore&() const
    {
        return *m_store;
    }
private:
    void detach()
    {
        if (!m_store.unique())
            m_store = std::make_shared<SurfacePaintSparseStructuralStore>(
                *m_store);
    }

    std::shared_ptr<SurfacePaintSparseStructuralStore> m_store;
};

inline void swap(GpuPaintSparseHierarchyStoreSlot& lhs,
                 GpuPaintSparseHierarchyStoreSlot& rhs) noexcept
{
    lhs.swap(rhs);
}

struct GpuPaintSparseHierarchyStoreOwner {
    uint32_t bridge_version = kGpuPaintSparseHierarchyStoreBridgeVersion;
    bool initialized = false;
    uint64_t reseed_count = 0u;
    // facet_count binds the logical root-key namespace to one mesh domain.
    // last_stroke_id advances even for NoChange publications, so a retry may
    // never reuse an already consumed business stroke id.
    uint32_t facet_count = 0u;
    uint64_t last_stroke_id = 0u;
    GpuPaintSparseHierarchyStoreSlot store;
};

struct GpuPaintSparseHierarchyStoreCandidate {
    uint32_t bridge_version = kGpuPaintSparseHierarchyStoreBridgeVersion;
    bool ready = false;
    bool no_change = false;
    bool owner_was_reseeded = false;
    bool source_owner_initialized = false;
    uint64_t stroke_id = 0u;
    uint64_t source_reseed_count = 0u;
    uint64_t source_last_stroke_id = 0u;
    uint32_t source_facet_count = 0u;
    size_t source_node_budget = 0u;
    SurfacePaintRevision source_revision;
    SurfacePaintSparseStructuralIdentity source_identity;
    SurfacePaintRevision prepared_revision;
    SurfacePaintSparseStructuralTransaction transaction;

    // prepare() completely constructs and privately publishes this Store.
    // The live owner is not touched until bridge publish swaps this value in.
    // Consequently every allocating or validating operation remains on the
    // pre-authority side of the boundary.
    GpuPaintSparseHierarchyStoreSlot prepared_store;

    void clear() noexcept;
};

struct GpuPaintSparseHierarchyStorePrepareReport {
    GpuPaintSparseHierarchyStoreBridgeStatus status =
        GpuPaintSparseHierarchyStoreBridgeStatus::InvalidInput;
    SurfacePaintSparseStructuralStoreStatus structural_status =
        SurfacePaintSparseStructuralStoreStatus::InvalidInput;
    uint64_t explicit_nodes_before = 0u;
    uint64_t explicit_nodes_after = 0u;
    uint64_t visible_hash_before = 0u;
    uint64_t visible_hash_after = 0u;
    uint64_t structure_hash_before = 0u;
    uint64_t structure_hash_after = 0u;
    size_t replacement_count = 0u;
    bool owner_reused = false;
    bool owner_reseeded = false;
};

// Installs the exact all-Unpainted hierarchy into a genuinely fresh local
// owner before the first stroke starts its private-next worker. This is a
// baseline bootstrap, not a business commit: revision.stroke_id remains zero,
// no history entry is appended and no Model/project authority is changed.
// The empty sparse hierarchy makes the operation O(1) in source-facet count.
GpuPaintSparseHierarchyStoreBridgeStatus
gpu_paint_seed_implicit_default_sparse_hierarchy_store_owner(
    GpuPaintSparseHierarchyStoreOwner& owner,
    const SurfacePaintSparseHierarchy& baseline,
    uint64_t mesh_revision,
    uint64_t domain_revision,
    uint64_t base_commit_revision,
    uint32_t facet_count,
    size_t node_budget);

// Establishes a baseline only for a genuinely fresh owner, or validates every
// chain field of an initialized owner. prepare() never mutates owner, including
// when it has to seed the first Store: it builds and publishes into the private
// candidate.prepared_store instead. facet_count defines the valid root facet
// range [0, facet_count). expected_commit_revision is the revision the host
// will publish for a changed stroke. It must equal base_commit_revision+1; a
// no-change candidate retains base revision while consuming its stroke id.
GpuPaintSparseHierarchyStoreBridgeStatus
gpu_paint_prepare_sparse_hierarchy_store_candidate(
    const GpuPaintSparseHierarchyStoreOwner& owner,
    const SurfacePaintSparseHierarchy& baseline,
    const SurfacePaintSparseHierarchy& result,
    uint64_t mesh_revision,
    uint64_t domain_revision,
    uint64_t base_commit_revision,
    uint64_t expected_commit_revision,
    uint64_t stroke_id,
    uint32_t facet_count,
    const std::vector<SurfacePaintCellKey>& touched_roots,
    size_t node_budget,
    GpuPaintSparseHierarchyStoreCandidate& out_candidate,
    GpuPaintSparseHierarchyStorePrepareReport& out_report);

// Same contract as gpu_paint_prepare_sparse_hierarchy_store_candidate but
// accepts already computed baseline/result snapshots and identities so the
// caller can avoid canonicalizing either large hierarchy a second time.
GpuPaintSparseHierarchyStoreBridgeStatus
gpu_paint_prepare_sparse_hierarchy_store_candidate_snapshot(
    const GpuPaintSparseHierarchyStoreOwner& owner,
    const SurfacePaintSparseHierarchy& baseline,
    const SurfacePaintHierarchySnapshot& baseline_snapshot,
    const SurfacePaintSparseStructuralIdentity& baseline_identity,
    const SurfacePaintHierarchySnapshot& result_snapshot,
    const SurfacePaintSparseStructuralIdentity& result_identity,
    uint64_t after_hash,
    uint64_t mesh_revision,
    uint64_t domain_revision,
    uint64_t base_commit_revision,
    uint64_t expected_commit_revision,
    uint64_t stroke_id,
    uint32_t facet_count,
    const std::vector<SurfacePaintCellKey>& touched_roots,
    size_t node_budget,
    GpuPaintSparseHierarchyStoreCandidate& out_candidate,
    GpuPaintSparseHierarchyStorePrepareReport& out_report);

// Private-next variant of the snapshot prepare path. result_hierarchy is the
// exact immutable hierarchy already built after the final tail block. The
// structural transaction and retained undo data are still validated normally,
// but Store preparation shares this value instead of bulk-building the same
// result a second time on LeftUp.
GpuPaintSparseHierarchyStoreBridgeStatus
gpu_paint_prepare_sparse_hierarchy_store_candidate_private_next(
    const GpuPaintSparseHierarchyStoreOwner& owner,
    const SurfacePaintSparseHierarchy& baseline,
    const SurfacePaintHierarchySnapshot& baseline_snapshot,
    const SurfacePaintSparseStructuralIdentity& baseline_identity,
    const SurfacePaintHierarchySnapshot& result_snapshot,
    const SurfacePaintSparseStructuralIdentity& result_identity,
    uint64_t after_hash,
    std::shared_ptr<const SurfacePaintSparseHierarchy> result_hierarchy,
    uint64_t mesh_revision,
    uint64_t domain_revision,
    uint64_t base_commit_revision,
    uint64_t expected_commit_revision,
    uint64_t stroke_id,
    uint32_t facet_count,
    const std::vector<SurfacePaintCellKey>& touched_roots,
    size_t node_budget,
    GpuPaintSparseHierarchyStoreCandidate& out_candidate,
    GpuPaintSparseHierarchyStorePrepareReport& out_report);

// Private-next continuation carrying the exact immutable validation owners.
// The initialized owner's snapshot_receipt() supplies before; validate() creates
// after once on the CPU worker. No caller-supplied hash can forge either proof.
GpuPaintSparseHierarchyStoreBridgeStatus
gpu_paint_prepare_sparse_hierarchy_store_candidate_receipts(
    const GpuPaintSparseHierarchyStoreOwner& owner,
    const SurfacePaintSparseStructuralSnapshotReceipt& before,
    const SurfacePaintSparseStructuralSnapshotReceipt& after,
    uint64_t mesh_revision,
    uint64_t domain_revision,
    uint64_t base_commit_revision,
    uint64_t expected_commit_revision,
    uint64_t stroke_id,
    uint32_t facet_count,
    const std::vector<SurfacePaintCellKey>& touched_roots,
    size_t node_budget,
    GpuPaintSparseHierarchyStoreCandidate& out_candidate,
    GpuPaintSparseHierarchyStorePrepareReport& out_report,
    const std::vector<SurfacePaintSparseStructuralCompletedRoots>* completed_roots = nullptr);

// Publishes the fully prepared private owner with one no-throw Store swap.
// authoritative_commit_revision must match prepared_revision. NoChange keeps
// commit_revision unchanged, consumes stroke_id, and appends no history.
GpuPaintSparseHierarchyStoreBridgeStatus
gpu_paint_publish_sparse_hierarchy_store_candidate(
    GpuPaintSparseHierarchyStoreOwner& owner,
    GpuPaintSparseHierarchyStoreCandidate& candidate,
    uint64_t authoritative_commit_revision);

GpuPaintSparseHierarchyStoreBridgeStatus
gpu_paint_cancel_sparse_hierarchy_store_candidate(
    const GpuPaintSparseHierarchyStoreOwner& owner,
    GpuPaintSparseHierarchyStoreCandidate& candidate);

} // namespace Slic3r::GUI

#endif // slic3r_GUI_GpuPaintSparseHierarchyStoreBridge_hpp_
