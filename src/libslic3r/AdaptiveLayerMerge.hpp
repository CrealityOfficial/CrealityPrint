#ifndef slic3r_AdaptiveLayerMerge_hpp_
#define slic3r_AdaptiveLayerMerge_hpp_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace Slic3r {
class PrintConfig;
struct WipeTowerPreview;
struct WipeTowerRelocation;

namespace MultiDiameter {

using PlanId = std::uint64_t; // Zero is invalid; IDs are local to one plan revision.
constexpr size_t invalid_index = std::numeric_limits<size_t>::max();
constexpr unsigned invalid_tool = std::numeric_limits<unsigned>::max();
constexpr std::uint32_t plan_schema_version = 1;

// Runtime-only identity. The owner advances revision after any relevant input
// change, cancels/discards unfinished work, and rebuilds bindings after cloning.
// Old caches without this metadata must not restore a multi-diameter plan.
struct PlanStamp {
    std::uint32_t schema_version = plan_schema_version;
    std::uint64_t revision = 0;
    std::uint64_t owner_id = 0; // Unique identity of the live geometry/path-store owner.
};

struct RegionRef {
    size_t object_id = 0; // Model/PrintObject stable ObjectID::id, not a pointer.
    size_t region_id = invalid_index; // Region index within this revision/owner.
};

enum class PlanErrorCode {
    UnsupportedMode, InvalidMapping, InvalidNozzle, InvalidHeight,
    InvalidGrid, InvalidBand, HardBoundaryCrossed, InvalidIdentity,
    StalePlan, InvalidReference, DuplicateId, MissingPath,
    InvalidEvent, InvalidTransaction, Cancelled,
    // Local normal-window failure, not necessarily failure of the whole print.
    // A geometry-aware caller may reassign, recover or suppress the residual.
    NoLegalBandCover,
    // A physical conflict remains after local ownership and path checks.
    ObjectGeometryConflict
};

// Proven tower constraints that can change when automatic source visits are reordered.
enum class TowerOrderFailure { None, Capacity, BedBoundary, Obstacle, Clearance };

struct PlanError {
    PlanErrorCode code;
    std::string message;
    std::optional<RegionRef> region;
    std::optional<unsigned> filament_id; // Zero-based, as are all tool IDs here.
    std::optional<double> print_z;
    PlanId task_id = 0;
    TowerOrderFailure tower_order_failure = TowerOrderFailure::None;
    std::shared_ptr<const WipeTowerPreview> outside_bed_preview;
    std::shared_ptr<const WipeTowerRelocation> tower_relocation;

    bool tower_placement_failed() const
    {
        return tower_order_failure == TowerOrderFailure::BedBoundary || tower_order_failure == TowerOrderFailure::Obstacle ||
               tower_order_failure == TowerOrderFailure::Clearance;
    }
};

using ValidationResult = std::optional<PlanError>; // nullopt means structurally valid.

struct LayerHeightRange {
    double minimum = 0.;
    double maximum = 0.;
};

struct NozzleAssignment {
    unsigned filament_id = invalid_tool;
    unsigned physical_nozzle_id = invalid_tool;
    double diameter = 0.;
    // The normal window from runtime config is part of this assignment's identity.
    // Local residual-height policy remains separate from this immutable value.
    LayerHeightRange heights;
};

using NozzleResolution = std::variant<NozzleAssignment, PlanError>;

// Reads a FINAL, projected runtime config. No preset lookup, normalization or
// legacy fallback to nozzle zero. Validates only the requested real filament.
// Machine feature combinations and preset compatibility remain upstream checks.
NozzleResolution resolve_nozzle_assignment(const PrintConfig &config, unsigned filament_id);
ValidationResult validate_nozzle_assignment(const PrintConfig &config, const NozzleAssignment &assignment);

// CombinedSparse is reserved for common sparse footprints across multiple fine layers.
enum class ModelHeightPolicy { Normal, ResidualDiameter, DirectGrid, CombinedSparse };
enum class DepositionCrossSection { Ordinary, ThinBridge, RoundBridge };

struct ZSpan {
    double bottom_z = 0.;
    double top_z = 0.;
    double height = 0.; // mm; for ordinary deposition equals top_z - bottom_z.
};

// Structural locator only. The prepared input must bind this exact local
// recovery and final patch to its immutable geometry owner before export.
struct HeightRecoveryRef {
    PlanId patch_id = 0;
    size_t recovery_index = invalid_index;
    bool fill = false;
    ZSpan source_span;
};

enum class BoundaryReason { Material, GeometryConfig, Structure };
// Non-negotiable boundaries of the settled geometry/configuration domain.
// Raw paint changes and retractable band marks are not automatically hard;
// the geometry coordinator resolves them before submitting a final request.
struct HardBoundary {
    double print_z = 0.;
    BoundaryReason reason = BoundaryReason::Structure;
};

struct LayerGrid {
    double bottom_z = 0.;
    std::vector<double> print_z; // Layer tops in mm, separated beyond the shared Z tolerance.
    std::vector<HardBoundary> hard_boundaries;
};

struct LayerBand {
    size_t bottom_layer = invalid_index; // Inclusive zero-based grid indices.
    size_t top_layer = invalid_index;
    ZSpan span;
};

// An indivisible model grid cell may exceed the merge window, never the
// nozzle diameter. Merged bands and auxiliary paths keep their own limits.
bool is_direct_grid_layer(const NozzleAssignment &nozzle, const LayerBand &band);

// Standalone layer-grid query. Object geometry errors do not trigger replanning.
using ObjectBandSchedule = std::map<unsigned, std::vector<LayerBand>>; // Real filament ID -> legal bands.
namespace ModelPlanning {
std::variant<ObjectBandSchedule, PlanError> plan_simplified_object_bands(const LayerGrid &grid,
    const std::vector<NozzleAssignment> &nozzles, double target_height, const std::function<void()> &cancel = {},
    size_t variable_target_steps = 0);
}

// One continuous interval of SETTLED material/configuration ownership on an
// existing source grid. Raw paint appearances/disappearances may be normalized
// or reassigned first. Any remaining gap or incompatible height window needs a
// separate request; this planner cannot establish ownership or physical support.
struct LayerBandRequest {
    NozzleAssignment nozzle; // Already resolved from the final runtime config.
    size_t bottom_layer = 0; // Inclusive; its lower grid boundary is the anchor.
    size_t top_layer = invalid_index; // Inclusive; no implicit whole-object fallback.
    // Soft preference derived by the caller from the actual grid/nozzle ratio.
    // The real first-layer height is already in the grid, not multiplied again.
    size_t preferred_layer_count = 1;
    bool bed_contact = false; // Only the first resulting band may inherit this.
    std::optional<RegionRef> source; // Optional error context, not geometry input.
};

struct LayerBandPlan {
    std::vector<LayerBand> bands; // Complete cover, including legal single layers.
    // Local grid index -> index into bands. Entry 0 is request.bottom_layer.
    std::vector<size_t> band_for_layer;
};

using LayerBandPlanningResult = std::variant<LayerBandPlan, PlanError>;

// Pure normal-window vertical planning: no config lookup, source-grid mutation,
// geometry, printer state or cache. Hard boundaries must match unique existing grid
// boundaries within the shared Z tolerance; they are never dropped for a tail.
// Minimize sum(abs(band layer count - preferred_layer_count)) per hard span.
// On equal cost prefer a nominal band at the bottom, then a thicker band.
// Complexity O(N * W + H log(N + 1) + H log(H + 1)), memory O(N + H), where W
// is the most grid layers fitting inside the maximum height, H the boundaries.
// Cancellation follows the owner's exception contract; partial output stays local.
// NoLegalBandCover lets the geometry coordinator try further recovery. This
// function does not implement cross-material transfer, a diameter-height fallback
// or suppression, and its failure must not fabricate a successful coverage map.
LayerBandPlanningResult plan_layer_bands(const LayerGrid &grid, const LayerBandRequest &request,
                                        const std::function<void()> &throw_if_canceled = {});
// Optional span constraint for replanning a band around established material.
LayerBandPlanningResult plan_layer_bands(const LayerGrid &grid, const LayerBandRequest &request,
                                        const std::function<void()> &throw_if_canceled,
                                        const std::function<bool(size_t bottom, size_t top)> &span_allowed);

enum class GeometryKind { SourceSlice, PlannedArea, ExtrusionPath };
struct GeometryRef {
    GeometryKind kind = GeometryKind::SourceSlice;
    size_t index = invalid_index;
    PlanStamp stamp;
};

// Supplied by the CURRENT owner, never reconstructed from a cached plan. Counts
// refer to distinct immutable geometry/path stores, not an interchangeable arena.
// Validation does not inspect geometry or establish an object's region bounds.
struct PlanValidationContext {
    PlanStamp stamp;
    size_t source_slice_count = 0;
    size_t planned_area_count = 0;
    size_t extrusion_path_count = 0;
};

enum class RegionRole { Wall, SparseInfill, SolidInfill, Bridge, SupportBase, SupportInterface, Adhesion, Tower };

ValidationResult validate_plan_stamp(PlanStamp actual, PlanStamp expected);
ValidationResult validate_geometry_ref(const GeometryRef &reference, GeometryKind expected_kind,
                                       const PlanValidationContext &context);
ValidationResult validate_z_span(const ZSpan &span);
// Validates scalar policy/provenance only; geometry and bridge clearance remain
// the current owner's binding duty. NozzleAssignment always keeps its normal window.
ValidationResult validate_height_policy(const ZSpan &span, const NozzleAssignment &nozzle,
                                        ModelHeightPolicy policy,
                                        const std::optional<HeightRecoveryRef> &recovery);
ValidationResult validate_layer_grid(const LayerGrid &grid);

// Band construction is purely vertical. Polygon ownership/overlap, bridge
// cross-sections and physical support checks belong to later steps.
} // namespace MultiDiameter
} // namespace Slic3r

#endif
