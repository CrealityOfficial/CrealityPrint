#ifndef slic3r_GUI_GpuPaintAuthorityReloadImport_hpp_
#define slic3r_GUI_GpuPaintAuthorityReloadImport_hpp_

// CPU-only complete project-reload importer. Exact native midpoint values
// enter a new, history-free Unpainted-default epoch. Decode one bounded root
// at a time into shared canonical blocks; never build a full mutable tree.
// Unsupported topology may use the exact CPU path only after fallback admission.

#include "../Authority/SparseHierarchyStoreBridge.hpp"

#include "libslic3r/SurfacePaint/SurfacePaintCompatibilityMaterialization.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintDomainPreflight.hpp"

#include <atomic>
#include "EntryPreparationPolicy.hpp"

namespace Slic3r::GUI {

inline constexpr uint32_t kGpuPaintAuthorityReloadImportVersion = 2u;

enum class GpuPaintAuthorityReloadImportStatus : uint8_t {
    Imported = 0,
    ImportedExactLegacyBootstrap,
    InvalidInput,
    EmptyLegacyValue,
    InexactLegacyTopology,
    BudgetExceeded,
    PreflightRejected,
    StructuralStoreRejected,
    MaterializationRejected,
    RoundTripMismatch,
    Cancelled
};

const char* gpu_paint_authority_reload_import_status_name(
    GpuPaintAuthorityReloadImportStatus status);

enum class GpuPaintEntryFailure : uint8_t {
    None, InvalidInput, OutputQuota, RootLimit, DepthLimit, NodeLimit,
    HostAdmission, GpuAdmission, HostLedger, Allocation, ThreadLaunch,
    UnsupportedTopology, Cancelled, Verification, Accounting
};
const char* gpu_paint_entry_failure_name(GpuPaintEntryFailure failure) noexcept;

// This value belongs to the decoder worker. A callback may sample CPU memory
// and return a finite total producer quota; it must never mutate the scope.
struct GpuPaintEntryDecodeCheckpoint {
    uint64_t private_live_bytes = 0u, private_peak_bytes = 0u;
    uint64_t private_limit_bytes = 0u, completed_root_count = 0u;
    uint64_t source_node_count = 0u;
};
using GpuPaintEntryDecodeBudgetRefresh = uint64_t (*)(
    void*, const GpuPaintEntryDecodeCheckpoint&) noexcept;

struct GpuPaintAuthorityReloadImportRequest {
    uint32_t import_version = kGpuPaintAuthorityReloadImportVersion;
    uint64_t volume_id = kSurfacePaintInvalidVolumeId;
    uint32_t facet_count = 0u;
    SurfacePaintRevision new_epoch_revision;
    size_t structural_node_budget = 0u;
    // Zero derives each root's finite source-visit bound from its encoded
    // segment. Nonzero is an explicit additional policy cap. Actual scratch
    // allocations remain bounded by max_output_bytes and the host ledger.
    size_t max_root_nodes = 0u;
    // History may match an all-unpainted retained value. Explicit native entry
    // may also import it with normal downstream admission; default callers
    // retain the legacy NotApplicable empty-entry contract.
    bool allow_empty_value = false;
    uint32_t max_state = uint32_t(EnforcerBlockerType::ExtruderMax);
    // Private allocator peak, including root scratch and shared block metadata.
    // The asynchronous boundary narrows this finite cap using an entry plan.
    uint64_t max_output_bytes = kGpuPaintEntryTaskCap;
    // Sampled on the GL owner thread; worker never queries OpenGL.
    uint64_t gpu_headroom_bytes = UINT64_MAX;
    bool history_identity_only = false;
    // GUI-managed async entry refreshes the shared policy at each stage.
    // Reference callers retain their explicit ledger limits by default.
    bool refresh_host_budget = false;
    // Optional GUI async continuation only. The entry boundary freezes the
    // original caller/task/wire ceiling separately from max_output_bytes,
    // which is the initial quota. Null/zero defaults preserve finite reference
    // policies; history never invokes this callback even if supplied.
    uint64_t decode_output_hard_limit_bytes = 0u;
    GpuPaintEntryDecodeBudgetRefresh decode_budget_refresh = nullptr;
    void* decode_budget_context = nullptr;
    const std::atomic<bool>* cancel = nullptr;
    std::atomic<size_t>* completed_roots = nullptr;
};

struct GpuPaintAuthorityReloadImportReport {
    GpuPaintAuthorityReloadImportStatus status =
        GpuPaintAuthorityReloadImportStatus::InvalidInput;
    PaintDomainPreflightFailure preflight_failure =
        PaintDomainPreflightFailure::InvalidInput;
    SurfacePaintSparseStructuralStoreStatus structural_status =
        SurfacePaintSparseStructuralStoreStatus::InvalidInput;
    SurfacePaintCompatibilityResult materialization_status =
        SurfacePaintCompatibilityResult::InvalidInput;
    GpuPaintEntryFailure failure = GpuPaintEntryFailure::None;
    uint64_t completed_root_count = 0u;
    uint64_t partial_node_count = 0u;
    uint64_t private_peak_bytes = 0u;
    uint64_t private_live_bytes = 0u;
    uint64_t rejected_allocation_bytes = 0u;
    uint64_t private_limit_bytes = 0u;
    uint64_t private_limit_min_bytes = 0u, private_limit_max_bytes = 0u;
    uint64_t decode_budget_refresh_count = 0u;
    GpuPaintEntryDecodeCheckpoint decode_budget_last_checkpoint;
    uint64_t downstream_host_reserve = 0u;
    uint64_t downstream_gpu_reserve = 0u;
    uint64_t explicit_node_count = 0u;
    uint64_t retained_mixed_parent_count = 0u;
    // Canonical roots retained after folding and omission of default values.
    uint64_t explicit_root_count = 0u;
    uint64_t visible_hash = 0u;
    uint64_t structure_hash = 0u;
    uint64_t selector_bit_count = 0u;
    uint64_t legacy_source_node_count = 0u;
    bool round_trip_equal = false;
    bool semantic_equivalence_verified = false;
    bool topology_normalized = false;
    bool exact_legacy_value_validated = false;
    // Retained for old log readers. New imports never create an Inherited overlay.
    bool exact_legacy_bootstrap = false;
    uint64_t annotation_token = 0u;
    uint64_t peak_root_nodes = 0u;
    uint64_t root_work_limit = 0u;
    // Initial decode evidence, NOT a topology/materialization cache receipt.
    SurfacePaintCompatibilityBarrierToken exact_import_barrier;

    GpuPaintEntryRetainedCounts retained_counts() const noexcept {
        return {explicit_root_count, explicit_node_count, retained_mixed_parent_count};
    }
};

// Builds every allocating value privately and replaces out_owner only after
// all exactness checks pass. The new Store intentionally has empty undo/redo
// history: 3MF restores only the canonical legacy annotation, never the
// preceding process's structural history epoch. Failure leaves out_owner
// unchanged.
GpuPaintAuthorityReloadImportStatus
gpu_paint_import_authority_store_from_annotation(
    const TriangleSelector::TriangleSplittingData& annotation,
    const GpuPaintAuthorityReloadImportRequest& request,
    GpuPaintSparseHierarchyStoreOwner& out_owner,
    GpuPaintAuthorityReloadImportReport& out_report);

} // namespace Slic3r::GUI

#endif // slic3r_GUI_GpuPaintAuthorityReloadImport_hpp_
