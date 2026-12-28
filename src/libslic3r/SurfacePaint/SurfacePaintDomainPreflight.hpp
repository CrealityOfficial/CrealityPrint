#ifndef slic3r_SurfacePaint_SurfacePaintDomainPreflight_hpp_
#define slic3r_SurfacePaint_SurfacePaintDomainPreflight_hpp_

#include "SurfacePaintStore.hpp"
#include "../TriangleSelector.hpp"

#include <cstdint>
#include <functional>
#include <limits>

namespace Slic3r {

// Validate and import one immutable native TriangleSelector annotation into a
// private Store. Canonicalization folds equal active children and omits default
// roots. Callers serialize access to the published output Store.
inline constexpr uint32_t kPaintDomainPreflightVersion = 1u;

// max_nodes bounds decoded source nodes, including children subsequently folded.
// The native path preserves midpoint descriptors and has zero expansion.
struct PaintDomainBudget
{
    uint64_t max_nodes                   = std::numeric_limits<uint64_t>::max();
    uint16_t max_depth                   = kSurfacePaintMaxLevel;
    uint64_t max_cpu_bytes               = std::numeric_limits<uint64_t>::max();
    uint64_t max_gpu_bytes               = std::numeric_limits<uint64_t>::max();
    uint64_t max_normalization_expansion = std::numeric_limits<uint64_t>::max();

    static PaintDomainBudget unlimited();
};

// A rejected import retains the whole previous volume.
enum class PaintDomainPreflightFailure : uint8_t {
    None = 0,
    InvalidInput,
    CorruptLegacyBitstream,
    UnsupportedState,
    InexactLegacyTopology,
    MaxDepthExceeded,
    MaxNodesExceeded,
    CpuBudgetExceeded,
    GpuBudgetExceeded,
    NormalizationExpansionExceeded,
    StoreRejected,
    Cancelled
};

const char* paint_domain_preflight_failure_name(PaintDomainPreflightFailure failure);

enum class PaintDomainPreflightResult : uint8_t { ShadowStoreAccepted = 0, LegacyWholeVolume = 1 };

// Deterministic evidence for one admission attempt. root_bytes models a sparse
// GPU root directory (not CPU root allocation), active_node_bytes is retained
// CPU hierarchy storage, shadow_bytes is total retained Store accounting, and
// gpu_bytes combines root and normalized-node estimates. Boundary refinement
// counts the four children introduced by every exact red split. On rejection,
// available partial counts are diagnostic only and no Store candidate is
// published. first_rejected_facet is UINT32_MAX when no facet is implicated.
struct PaintDomainPreflightReport
{
    uint32_t                    report_version                      = kPaintDomainPreflightVersion;
    PaintDomainPreflightFailure failure                             = PaintDomainPreflightFailure::None;
    uint32_t                    first_rejected_facet                = std::numeric_limits<uint32_t>::max();
    uint64_t                    source_node_count                   = 0u;
    uint64_t                    normalized_node_count               = 0u;
    uint64_t                    normalization_expansion_nodes       = 0u;
    uint64_t                    estimated_boundary_refinement_nodes = 0u;
    uint16_t                    max_depth                           = 0u;
    uint64_t                    root_bytes                          = 0u;
    uint64_t                    active_node_bytes                   = 0u;
    uint64_t                    shadow_bytes                        = 0u;
    uint64_t                    gpu_bytes                           = 0u;
    // topology_normalized is the legacy spelling for a stream containing a
    // native one- or two-side split. Model editing uses it to detect adaptive data.
    bool                        semantic_equivalence_verified       = false;
    bool                        topology_normalized                 = false;
    // Set by the independent streaming grammar pass after every mapped source
    // facet has been consumed exactly once. Unlike semantic_equivalence_verified,
    // this proves the legacy value itself, not its representability or cost in
    // the red hierarchy.
    bool                        exact_legacy_value_validated        = false;
};

// Immutable input for one model volume. Missing facet records inherit
// default_state. legacy_data follows TriangleSelector's canonical reverse-child
// DFS bitstream grammar. It is borrowed for the synchronous CPU call so reload
// validation never copies a potentially enormous persisted annotation.
struct SurfacePaintLegacyVolumeInput
{
    SurfacePaintVolumeId                    volume_id     = kSurfacePaintInvalidVolumeId;
    uint32_t                                facet_count   = 0u;
    SurfacePaintState                       default_state = SurfacePaintState::Unpainted;
    const TriangleSelector::TriangleSplittingData* legacy_data = nullptr;
};

// Validates the exact TriangleSelector stream without constructing normalized
// leaves or applying a hierarchy resource budget. The walk retains only a
// depth stack, so the amount of already painted topology cannot by itself turn
// a valid legacy baseline into a GPU-authority rejection. This is used by the
// baseline+overlay bootstrap when an exact red representation is unavailable
// or too expensive. out_report is always replaced.
PaintDomainPreflightFailure surface_paint_validate_exact_legacy_volume(
    const SurfacePaintLegacyVolumeInput& input,
    PaintDomainPreflightReport& out_report);

// The existing entry point keeps its ABI and behavior. Cut opts into bounded
// cancellation without expanding source geometry; a canceled proof is never
// permission to paint or to import a partial annotation.
using PaintDomainPreflightCancelCallback = std::function<bool()>;
PaintDomainPreflightFailure surface_paint_validate_exact_legacy_volume(
    const SurfacePaintLegacyVolumeInput& input,
    PaintDomainPreflightReport& out_report,
    const PaintDomainPreflightCancelCallback& cancel);

// Returns a conservative admission result for the eager red-hierarchy
// normalization pass using only statistics collected by the streaming exact
// validator. A non-None result does not invalidate the legacy value: callers
// may retain it as an immutable baseline and bootstrap an Inherited overlay.
// This precheck prevents a known-over-budget annotation from being parsed a
// second time into millions of temporary normalized seeds merely to rediscover
// the same resource limit.
PaintDomainPreflightFailure
surface_paint_exact_red_normalization_budget_failure(
    const PaintDomainBudget& budget, uint32_t facet_count,
    const PaintDomainPreflightReport& exact_validation_report);

// Imports the exact reverse-child selector grammar using active child ordinals.
// The report is always replaced. Only an accepted shadow replaces out_store.
PaintDomainPreflightResult surface_paint_preflight_legacy_volume(const SurfacePaintStoreRevision&     revision,
                                                                 const PaintDomainBudget&             budget,
                                                                 const SurfacePaintLegacyVolumeInput& input,
                                                                 SurfacePaintStore&                   out_store,
                                                                 PaintDomainPreflightReport&          out_report);

} // namespace Slic3r

#endif // slic3r_SurfacePaint_SurfacePaintDomainPreflight_hpp_
