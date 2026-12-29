// Historical declarations/integration removed on 2026-09-29.
// Reference only; not a translation unit and never included by active sources.

// SurfacePaintStoreResult retired trailing values (8, 9, 10):
    JournalOrderRejected,
    JournalOldValueMismatch,
    LogicalHashMismatch

// Removed from class SurfacePaintStore:
    // Applies one complete, canonical first-touch journal as a single commit.
    // expected_revision freezes mesh/domain/base-commit identity; stroke_seq
    // identifies the producing stroke, and every delta must carry that stroke
    // and domain revision. Deltas must be strictly ordered by logical key and
    // non-overlapping, which makes the transaction independent of GPU append
    // order. P4-W2 accepts visible Label deltas only; structural journal kinds
    // remain reserved until the Store retains versioned hidden subtrees.
    //
    // The caller supplies expected_logical_hash from an independent complete
    // post-stroke domain snapshot. All validation and writes occur in a private
    // candidate. Only a matching hash and admitted budget publish the candidate
    // and advance commit_revision exactly once. Failure, including an injected
    // bad delta/hash/budget, preserves this Store and out_logical_hash. This
    // CPU-only method performs no locking, GL work, selector mutation, replay,
    // or GPU revision update; the GUI coordinator owns those sequencing steps.
    SurfacePaintStoreResult apply_journal(const SurfacePaintStoreRevision&              expected_revision,
                                          SurfacePaintVolumeId                           volume_id,
                                          uint64_t                                       stroke_seq,
                                          const std::vector<SurfacePaintJournalDelta>&   deltas,
                                          uint64_t                                       expected_logical_hash,
                                          uint64_t&                                      out_logical_hash,
                                          bool advance_revision_on_no_change = false);


// Removed from GLGizmoPainterBase:
    // CPU-only owner of atomically published logical Store snapshots and
    // stroke-granular history. Gizmo lifecycle serializes mutation; topology
    // identities below decide whether a Model reload may retain that history.
    GpuPaintCommitCoordinator                m_gpu_paint_commit_coordinator;

// Removed obsolete projection-store invalidation:
void GLGizmoPainterBase::invalidate_gpu_paint_commit_baseline(
    int mesh_idx, const char* reason)
{
    const bool previous_store_present =
        m_gpu_paint_commit_coordinator.has_mesh(mesh_idx);
    m_gpu_paint_commit_coordinator.invalidate_mesh(mesh_idx);
    if (!previous_store_present)
        return;

    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_projection_store_invalidate"
            << " mesh_idx=" << mesh_idx
            << " reason=" << (reason != nullptr ? reason : "unspecified")
            << " previous_store_present=1"
            << " next_gpu_commit_reseeds_baseline=1";
    });
}


// Removed runtime memory category: SurfacePaintHostMemoryKind::Journal.

// Retired Store snapshot publisher declaration (only the old coordinator used it):
// Thread-safe holder for one immutable shadow snapshot. load() and successful
// compare_exchange() use acquire/release ordering. CAS compares shared_ptr
// identity, updates expected to the current pointer on failure, and never
// publishes null. Readers that already loaded an older snapshot retain a valid
// immutable view. This publisher has no Model/selector commit authority.
class SurfacePaintStoreSnapshotPublisher
{
public:
    using SnapshotPtr = std::shared_ptr<const SurfacePaintStoreSnapshot>;

    // Throws std::invalid_argument for a null initial snapshot.
    explicit SurfacePaintStoreSnapshotPublisher(SnapshotPtr initial_snapshot);

    SurfacePaintStoreSnapshotPublisher(const SurfacePaintStoreSnapshotPublisher&)            = delete;
    SurfacePaintStoreSnapshotPublisher& operator=(const SurfacePaintStoreSnapshotPublisher&) = delete;

    SnapshotPtr load() const;
    bool        compare_exchange(SnapshotPtr& expected, SnapshotPtr desired);

private:
    mutable SnapshotPtr m_snapshot;
};


// Retired Store snapshot publisher implementation:
SurfacePaintStoreSnapshotPublisher::SurfacePaintStoreSnapshotPublisher(SnapshotPtr initial_snapshot)
    : m_snapshot(std::move(initial_snapshot))
{
    if (!m_snapshot)
        throw std::invalid_argument("SurfacePaintStoreSnapshotPublisher requires a non-null initial snapshot");
}

SurfacePaintStoreSnapshotPublisher::SnapshotPtr SurfacePaintStoreSnapshotPublisher::load() const
{
    return std::atomic_load_explicit(&m_snapshot, std::memory_order_acquire);
}

bool SurfacePaintStoreSnapshotPublisher::compare_exchange(SnapshotPtr& expected, SnapshotPtr desired)
{
    if (!desired) {
        expected = load();
        return false;
    }
    return std::atomic_compare_exchange_strong_explicit(&m_snapshot, &expected, std::move(desired), std::memory_order_acq_rel,
                                                        std::memory_order_acquire);
}

