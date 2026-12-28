#ifndef slic3r_GUI_GpuPaintAuthorityRuntimeRestore_hpp_
#define slic3r_GUI_GpuPaintAuthorityRuntimeRestore_hpp_

// P4H-W4 CPU prepublication for Phase1 authority recovery.
//
// This bridge accepts the exact Store retained by the project registry, either
// after compatibility publication or while that derived publication remains
// pending, plus a new epoch imported from the canonical legacy annotation
// after project reload. A durable registry record already seals
// the canonical Store identity together with the exact annotation token, so
// both Published and pending-publication restores install that structural
// authority directly. The large mesh-aware compatibility projection remains
// deferred until a strict save/slice barrier requests it; interactive restore
// must not become a second full-model admission gate. A Published
// token mismatch caused by application undo/redo is reconciled only by finding
// one exact state in the durable Store's bounded history on a private copy;
// retained hidden history is never replaced by an annotation-derived epoch.
// A real application snapshot may also replace a pure import-only derived
// epoch through a Registry-issued lease that proves no native history exists.
// Otherwise only an absent registry record may import a new epoch.
// The structural Store is deliberately process-local: 3MF persistence
// and all cross-version consumers continue to see only FacetsAnnotation.

#include "../Authority/AuthorityProjectRegistry.hpp"
#include "AuthorityEntryImport.hpp"
#include "../Compatibility/HierarchyCompatibilityBridge.hpp"

#include <memory>

namespace Slic3r::GUI {

inline constexpr uint32_t kGpuPaintAuthorityRuntimeRestoreVersion = 1u;

enum class GpuPaintAuthorityRuntimeRestoreStatus : uint8_t {
    ReadyDurable = 0,
    ReadyImported,
    NotApplicable,
    InvalidInput,
    AnnotationTokenRejected,
    DurableStoreRejected,
    HistoryNoMatch,
    HistoryAmbiguous,
    HistoryRejected,
    // Another exact compatibility producer currently owns the per-mesh lane.
    // This is a retryable scheduling condition, never an authority failure.
    DeferredCompatibility,
    DeferredImport,
    ImportRejected,
    CompatibilityRejected,
    PublishedBarrierMismatch,
    RegistryRejected,
    AllocationFailure
};

enum class GpuPaintAuthorityRuntimeRestoreAdmission : uint8_t {
    Durable = 0,
    PendingDurable,
    ReconcileHistory,
    ImportNewEpoch,
    Reject
};

// Pure decision seam used before any annotation decode. Import is deliberately
// narrow: only an absent project record (reload) may start a new epoch. An
// exact Published token drift enters durable history reconciliation instead.
// PublicationRequired restores the exact retained Store for interactive
// continuation but deliberately leaves compatibility/save/slice admission
// pending. Store/mesh identity failures and every other error are rejected.
inline GpuPaintAuthorityRuntimeRestoreAdmission
gpu_paint_authority_runtime_restore_admission(
    GpuPaintAuthorityProjectStatus project_status,
    SurfacePaintAuthorityObligationStatus core_status)
{
    if (project_status == GpuPaintAuthorityProjectStatus::Ready)
        return GpuPaintAuthorityRuntimeRestoreAdmission::Durable;
    if (project_status == GpuPaintAuthorityProjectStatus::CoreRejected &&
        core_status ==
            SurfacePaintAuthorityObligationStatus::PublicationRequired)
        return GpuPaintAuthorityRuntimeRestoreAdmission::PendingDurable;
    if (project_status == GpuPaintAuthorityProjectStatus::CoreRejected &&
        core_status ==
            SurfacePaintAuthorityObligationStatus::AnnotationMismatch)
        return GpuPaintAuthorityRuntimeRestoreAdmission::ReconcileHistory;
    if (project_status == GpuPaintAuthorityProjectStatus::NotApplicable)
        return GpuPaintAuthorityRuntimeRestoreAdmission::ImportNewEpoch;
    return GpuPaintAuthorityRuntimeRestoreAdmission::Reject;
}

const char* gpu_paint_authority_runtime_restore_status_name(
    GpuPaintAuthorityRuntimeRestoreStatus status);

struct GpuPaintAuthorityRuntimeRestoreRequest {
    uint32_t restore_version = kGpuPaintAuthorityRuntimeRestoreVersion;
    GpuPaintHierarchyRolloutStage rollout_stage =
        GpuPaintHierarchyRolloutStage::Disabled;
    GpuPaintAuthorityModelVolumeKey key;
    uint32_t facet_count = 0u;
    SurfacePaintRevision new_epoch_revision;
    size_t structural_node_budget = 0u;
    SurfacePaintCompatibilityBudget compatibility_budget;
    // Undo/Redo can restore an exact canonical Model annotation.
    // Import into a new Store only when the next edit needs one.
    bool defer_legacy_import = false;
    // Explicit native entry may publish the exact empty annotation as a cheap
    // complete Store. It still passes normal entry/publication admission; this
    // is separate from identity-only decoding of a retained history target.
    bool allow_empty_annotation_import = false;
    // Issued only for a real application snapshot crossing an unchanged,
    // history-free import seed; retained while that target's timer imports it.
    std::shared_ptr<const GpuPaintAuthorityImportedSnapshotNavigation> imported_snapshot_navigation;
    size_t application_snapshot_time = 0u;
    bool prepare_import_async = false;
    // Applies to new painted async entry, never identity-only history.
    bool import_refresh_host_budget = false;
    bool import_worker_start_allowed = true;
    uint64_t import_gpu_headroom_bytes = UINT64_MAX;
    uint32_t import_max_state = uint32_t(EnforcerBlockerType::ExtruderMax);
    std::shared_ptr<GpuPaintAuthorityEntryImport> entry_import;
    // Process-local baseline retained by ModelVolume for an existing
    // Inherited Store from older in-process paths. Never persisted to 3MF;
    // complete new imports do not retain or depend on this baseline.
    std::shared_ptr<const TriangleSelector::TriangleSplittingData>
        inherited_legacy_baseline;
};

struct GpuPaintAuthorityRuntimeRestoreReport {
    GpuPaintAuthorityRuntimeRestoreStatus status =
        GpuPaintAuthorityRuntimeRestoreStatus::InvalidInput;
    GpuPaintAuthorityProjectStatus durable_status =
        GpuPaintAuthorityProjectStatus::InvalidInput;
    GpuPaintAuthorityReloadImportStatus import_status =
        GpuPaintAuthorityReloadImportStatus::InvalidInput;
    GpuPaintHierarchyCompatibilityStatus compatibility_status =
        GpuPaintHierarchyCompatibilityStatus::InvalidInput;
    GpuPaintAuthorityProjectStatus registry_status =
        GpuPaintAuthorityProjectStatus::InvalidInput;
    SurfacePaintAuthorityObligationStatus core_status =
        SurfacePaintAuthorityObligationStatus::InvalidInput;
    uint64_t annotation_token = 0u;
    uint64_t selector_bit_count = 0u;
    bool annotation_unchanged = true;
    bool imported_new_epoch = false;
    bool imported_snapshot_reseeded = false;
    bool legacy_import_deferred = false;
    bool history_reconciled = false;
    bool compatibility_deferred = false;
    bool published_registry_proof = false;
    PaintDomainPreflightFailure legacy_preflight_failure =
        PaintDomainPreflightFailure::InvalidInput;
    GpuPaintEntryFailure import_failure = GpuPaintEntryFailure::None;
    uint64_t legacy_source_node_count = 0u;
    bool legacy_semantic_equivalence_verified = false;
    bool legacy_topology_normalized = false;
    bool legacy_exact_value_validated = false;
    bool exact_legacy_bootstrap = false;
};

// Complete private Phase1 value. For an exact Published durable restore,
// private_registry is null and compatibility remains a cache-only empty owner:
// the project registry plus the unchanged legacy annotation already prove the
// current value, so no duplicate projection obligation is created. Reload
// import carries a complete
// Published initial-decode registry candidate, while durable history reconciliation
// carries a Published candidate. The caller installs either with the registry's
// noexcept swap only after Store/Shadow derivatives are ready.
struct GpuPaintAuthorityRuntimeRestoreCandidate {
    bool ready = false;
    bool imported_new_epoch = false;
    // A Page restore retains exact authority without manufacturing a Store.
    std::shared_ptr<GpuPaintCanonicalStoreOwner> page_owner;
    GpuPaintCanonicalPageBaseline page_baseline;
    // Historical targets are prepared privately; the caller commits this
    // epoch guard and swaps private_registry before admitting Page derivatives.
    GpuPaintCanonicalStoreHistoryPreflight page_history_preflight;
    std::shared_ptr<GpuPaintAuthorityEntryImport> entry_import;
    GpuPaintSparseHierarchyStoreOwner store;
    GpuPaintHierarchyCompatibilityOwner compatibility;
    // Present only when preparation observed another producer in the exact
    // volume/mesh lane. Phase-1 retains this opaque ticket and retries once the
    // lane is truly idle instead of rescanning/rebuilding every render frame.
    GpuPaintHierarchyCompatibilityLaneTicket compatibility_lane_wait;
    std::unique_ptr<GpuPaintAuthorityProjectRegistry> private_registry;
    std::shared_ptr<const TriangleSelector::TriangleSplittingData>
        inherited_legacy_baseline;
};

// annotation is non-const only because the compatibility publisher owns the
// single canonical publication API. An exact Published durable restore returns
// from the registry proof without entering that publisher or creating a local
// compatibility value. Import/history paths that do require local publication
// prove selector equality before entering it and accept success only when
// annotation_changed=false;
// therefore reload/selection recovery never touches Model timestamps.
GpuPaintAuthorityRuntimeRestoreStatus
gpu_paint_prepare_authority_runtime_restore(
    GpuPaintAuthorityProjectRegistry& live_registry,
    const TriangleMesh& mesh,
    FacetsAnnotation& annotation,
    const GpuPaintAuthorityRuntimeRestoreRequest& request,
    GpuPaintAuthorityRuntimeRestoreCandidate& out_candidate,
    GpuPaintAuthorityRuntimeRestoreReport& out_report);

} // namespace Slic3r::GUI

#endif // slic3r_GUI_GpuPaintAuthorityRuntimeRestore_hpp_
