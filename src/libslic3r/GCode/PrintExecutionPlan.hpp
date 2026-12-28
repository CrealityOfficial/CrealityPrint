#ifndef slic3r_PrintExecutionPlan_hpp_
#define slic3r_PrintExecutionPlan_hpp_

#include "../AdaptiveLayerMerge.hpp"
#include "FilamentChangeTopology.hpp"

namespace Slic3r {
namespace MultiDiameter {

enum class ExecutionLayerKind { Model, Support, Adhesion };
struct ExecutionLayerRef {
    ExecutionLayerKind kind = ExecutionLayerKind::Model;
    size_t object_id = 0;
    // Adhesion uses its immutable task index, not a synthetic model/support layer.
    size_t layer_index = invalid_index;
    size_t instance_index = 0; // Index into the captured owner's placed instances.
};

enum class ExecutionEventKind { Travel, Pause, Extrusion };

struct ExecutionDeposition {
    // Model roles require a region and a model layer. Support roles require a
    // support layer; tower and adhesion paths may have no object layer at all.
    // Model bindings identify the final effective region/configuration after
    // material reassignment. Original ownership is separate geometry provenance;
    // changing only the event's filament cannot replace rebuilding that binding.
    std::optional<RegionRef> region;
    RegionRole role = RegionRole::Wall;
    GeometryRef path;
    NozzleAssignment nozzle;
    ZSpan span; // Intended covered interval, not the bridge's cross-section.
    double actual_height = 0.; // From the generated path/Flow metadata.
    DepositionCrossSection cross_section = DepositionCrossSection::Ordinary;
    bool bed_contact = false;
    ModelHeightPolicy height_policy = ModelHeightPolicy::Normal;
    std::optional<HeightRecoveryRef> height_recovery;
};

struct ExecutionTransaction {
    PlanId id = 0;
    FilamentChangeTopology topology;
};

struct ExecutionEvent {
    PlanId id = 0;
    ExecutionEventKind kind = ExecutionEventKind::Travel;
    double print_z = 0.;
    std::optional<ExecutionLayerRef> layer;
    std::optional<ExecutionDeposition> deposition;
    // Multiple extrusion segments may refer to one transaction. This is a
    // binding, not an instruction to execute/commit that transaction per segment.
    // Once another transaction is referenced, this transaction cannot reappear.
    // Travel, pause and unbound extrusion events do not close the binding group.
    // An unbound extrusion inside a group must retain its material AND nozzle.
    // Before the first transaction, initial residency is not inferred here.
    std::optional<PlanId> transaction_id;
    double deposition_z() const { return deposition && deposition->role == RegionRole::Tower ? deposition->span.top_z : print_z; }
    std::optional<size_t> pause_index; // Exact entry in source_custom_gcodes, real-model route only.
};

// Evidence for one swallowed model-grid interval. The carrier must be an
// extrusion event of this same region, referring to this exact generated path.
// PlannedArea/SourceSlice references cannot stand in for an output path.
// An intentionally suppressed area has no such carrier. It needs a separate
// geometry disposition, not a fabricated merged-grid coverage record.
struct MergedGridCoverage {
    RegionRef region;
    size_t grid_layer = invalid_index;
    ZSpan grid_span;
    PlanId extrusion_event_id = 0;
    GeometryRef path;
};

struct PrintExecutionPlan {
    PlanStamp stamp;
    bool cancelled = false;
    // Event and transaction IDs share one nonzero ID namespace per snapshot.
    std::vector<ExecutionTransaction> transactions;
    std::vector<ExecutionEvent> events;
    std::vector<MergedGridCoverage> merged_grid_coverage;
};

// The caller supplies the CURRENT owner snapshot, not a context reconstructed
// from this plan. These runtime references are not cross-run cache identities.
// This const check does not inspect polygons/paths, commit nozzle residency,
// schedule events, establish bridge support, or certify an export-ready plan.
// Transaction-reference order is checked without simulating actual tool state.
// Layer index bounds and real path ownership remain the owner's binding duty.
ValidationResult validate_execution_plan_structure(const PrintConfig &config,
                                                   const PlanValidationContext &context,
                                                   const PrintExecutionPlan &plan);

} // namespace MultiDiameter
} // namespace Slic3r

#endif
