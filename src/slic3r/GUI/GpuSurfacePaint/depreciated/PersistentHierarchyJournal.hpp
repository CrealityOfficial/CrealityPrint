#ifndef slic3r_GUI_GpuPaintPersistentHierarchyJournal_hpp_
#define slic3r_GUI_GpuPaintPersistentHierarchyJournal_hpp_

#include "libslic3r/SurfacePaint/SurfacePaintHierarchyJournalV2.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintSparseStructuralStore.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace Slic3r::GUI {

struct GpuPaintPersistentHierarchyWorkingJournalReadback;

// CPU-only bridge from the fixed 80-byte GPU journal ABI to the physical-free
// Journal-V2 contract. The bridge performs no GL call and never reads hierarchy
// pages: the GL owner must first return one complete, renderer-qualified READY
// readback. Revision/update tuples, logical node grammar, append ordinals, and
// transient generation evidence are validated before Journal-V2 is exposed to
// Store code. Callers own synchronization and must not publish on any failure.
enum class GpuPaintPersistentHierarchyJournalStatus : uint8_t {
    Applied = 0,
    NoChange,
    InvalidInput,
    AbiMismatch,
    RevisionMismatch,
    UpdateSerialMismatch,
    InvalidRecord,
    CanonicalizationRejected,
    BeforeMismatch,
    ApplyRejected,
    NodeBudgetExceeded,
    VisibleHashMismatch,
    StructureHashMismatch,
    ExpectedSnapshotMismatch
};

const char* gpu_paint_persistent_hierarchy_journal_status_name(
    GpuPaintPersistentHierarchyJournalStatus status);

struct GpuPaintPersistentHierarchyJournalReport
{
    GpuPaintPersistentHierarchyJournalStatus status =
        GpuPaintPersistentHierarchyJournalStatus::InvalidInput;
    SurfacePaintHierarchyJournalV2Result canonicalization_result =
        SurfacePaintHierarchyJournalV2Result::InvalidInput;
    uint64_t update_serial = 0u;
    uint64_t journal_identity_hash = 0u;
    uint64_t record_count = 0u;
    uint64_t canonical_delta_count = 0u;
    bool dense_gpu_fast_path = false;
    uint32_t parallel_key_ranges = 0u;
    uint32_t parallel_snapshot_ranges = 0u;
    uint64_t before_validation_us = 0u;
    uint64_t snapshot_materialization_us = 0u;
    uint64_t hierarchy_bulk_build_us = 0u;
    uint64_t materialized_node_count = 0u;
    // Failure-only evidence for the first canonical Store baseline mismatch.
    // Physical slots/generations are intentionally absent: this records the
    // exact logical boundary that rejected Journal-V2 application.
    bool before_mismatch_valid = false;
    uint64_t before_mismatch_delta_index = 0u;
    SurfacePaintCellKey before_mismatch_key;
    SurfacePaintHierarchyJournalV2NodeValue before_mismatch_actual;
    SurfacePaintHierarchyJournalV2NodeValue before_mismatch_expected;
    std::vector<SurfacePaintCellKey> touched_roots;
    SurfacePaintSparseStructuralIdentity actual_identity;
    SurfacePaintSparseStructuralIdentity expected_identity;
};

// Converts every readback record to one Journal-V2 mutation. append_ordinal is
// promoted from zero-based GPU order to a nonzero sequence. Uniform/Mixed node
// values are reconstructed with exact logical children; before/after handles
// and the frontier container generation are used only to reject malformed or
// stale evidence. raw_capacity bounds the untrusted record vector. Failure is
// atomic for out_journal; out_report always describes the rejection.
GpuPaintPersistentHierarchyJournalStatus
gpu_paint_canonicalize_persistent_hierarchy_journal_readback(
    const GpuPaintPersistentHierarchyWorkingJournalReadback& readback,
    const SurfacePaintRevision& expected_revision,
    uint64_t expected_update_serial,
    uint32_t facet_count,
    uint64_t raw_capacity,
    SurfacePaintHierarchyJournalV2& out_journal,
    GpuPaintPersistentHierarchyJournalReport& out_report);

// Applies a canonical, renderer-qualified GPU journal to an immutable canonical
// baseline snapshot. The final reachable snapshot is materialized in key order
// and bulk-built once; no per-delta tree-map mutation or snapshot round-trip is
// performed. This is the P2-C authority path and deliberately has no W1
// dependency. Failure leaves both outputs unchanged and exposes no touched roots.
//
// The snapshot-only form is the streaming checkpoint primitive. It advances a
// private canonical snapshot by one newly sealed block without rebuilding a CPU
// hierarchy. A background transaction may call it repeatedly; history before
// the supplied baseline is never rescanned. The ordinary apply below delegates
// to this function and performs the one final hierarchy bulk build.
GpuPaintPersistentHierarchyJournalStatus
gpu_paint_apply_persistent_hierarchy_journal_snapshot(
    const SurfacePaintHierarchySnapshot& baseline_snapshot,
    const SurfacePaintHierarchyJournalV2& journal,
    const SurfacePaintRevision& expected_revision,
    size_t node_budget,
    SurfacePaintHierarchySnapshot& out_snapshot,
    GpuPaintPersistentHierarchyJournalReport& out_report);

GpuPaintPersistentHierarchyJournalStatus
gpu_paint_apply_persistent_hierarchy_journal(
    const SurfacePaintHierarchySnapshot& baseline_snapshot,
    const SurfacePaintHierarchyJournalV2& journal,
    const SurfacePaintRevision& expected_revision,
    size_t node_budget,
    SurfacePaintSparseHierarchy& out_candidate,
    SurfacePaintHierarchySnapshot& out_snapshot,
    GpuPaintPersistentHierarchyJournalReport& out_report);

} // namespace Slic3r::GUI

#endif // slic3r_GUI_GpuPaintPersistentHierarchyJournal_hpp_
