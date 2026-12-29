#ifndef slic3r_WipeTowerMultiDiameter_hpp_
#define slic3r_WipeTowerMultiDiameter_hpp_

#include "WipeTowerPurge.hpp"
#include "../AdaptiveLayerMerge.hpp"
#include "../ExPolygon.hpp"
#include "../ExtrusionEntity.hpp"
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>

namespace Slic3r::MultiDiameter {

enum class TowerBandKind { Interior, OuterWall };

// Step 10 owns geometry, not firmware transactions. All XY values/paths are
// plate-local; placement and rotation are applied exactly once, here.
struct TowerMaterial {
    NozzleAssignment nozzle;
    int adhesion_category = 0;
    double line_width = 0.;
    double preferred_height = 0.;
    // Effective volume / geometric path volume. The exporter must apply the
    // same print and filament ratios once, not put this ratio into Flow again.
    double extrusion_multiplier = 1.;
    double qualified_bridge_span_mm = 0.; // Positive only for a qualified filament/nozzle combination.
    bool auto_sparse_support = false; // Apply the layer-height spacing rule for a supported rigid material.
    std::string support_profile_id; // Empty keeps contacts with other filament slots solid.
};
using TowerMaterialResult = std::variant<TowerMaterial, PlanError>;
TowerMaterialResult tower_material_from_config(const PrintConfig &config,
    unsigned filament, double print_flow_ratio);

enum class TowerAnchorKind { Source, Priming, Finish };
struct TowerAnchor {
    PlanId event_id = 0;
    double print_z = 0.;
    unsigned filament_id = invalid_tool;
    TowerAnchorKind kind = TowerAnchorKind::Source;
    // In no-sparse mode print_z follows the physical tower, while layer_z is the original source height.
    double layer_z = 0.;
    double execution_z() const { return layer_z > 0. ? layer_z : print_z; }
};
struct TowerPurgeDemand {
    PlanId id = 0;
    PlanId transaction_id = 0;
    PlanId before_event_id = 0;
    unsigned filament_id = invalid_tool;
    // NET tower budget supplied by the common transaction coordinator. Device
    // flush, priming and model-flush credits are not inferred here.
    double required_volume = 0.; // mm^3 after the effective extrusion multiplier.
};
// Exact reference into a candidate's deterministic structural bands. Feedback
// may allocate purge to an existing use, but cannot silently move its material,
// Z, group or lane. Primary demands remain fixed during residency replay.
struct TowerBandReference {
    PlanId band_id = 0;
    int adhesion_category = 0;
    double nozzle_diameter = 0.;
    size_t lane = 0;
    TowerBandKind kind = TowerBandKind::Interior;
    unsigned filament_id = invalid_tool;
    ZSpan span;
};
struct TowerAuxiliaryPurgeDemand {
    PlanId id = 0;
    PlanId transaction_id = 0;
    TowerBandReference target;
    double required_volume = 0.;
};
struct TowerObstacle {
    ExPolygons area;
    ZSpan span;
};
struct TowerLayout {
    Vec2d origin = Vec2d::Zero();
    double rotation_degrees = 0.;
    double width = 60.;
    double minimum_slot_depth = 6.;
    double maximum_depth = 200.;
    double slot_gap = 0.2; // Nominal edge-to-edge clearance between slots, in mm.
    size_t max_slots_per_group = 16;
    size_t max_layout_attempts = 4;
    size_t max_bands = 100000;
    size_t max_path_points = 2000000;
    bool automatic_width = false;
    double configured_width = 0.; // Source setting; width is the effective width of this build.
    std::optional<double> corner_rib_length; // Common wall only. Zero uses the native automatic rib length.
    double brim_width = 0.; // Negative selects automatic width from the physical tower height.
    WipeTowerPurge purge;
    double purge_start_offset = 0.;
    bool purge_start_ironing = false;
    double cone_angle = 0.; // Included angle in degrees, on a common wall only.
    bool fillet_wall = false;
    bool chamfer = false;
    bool framework = false;

    bool shaped_wall() const { return corner_rib_length.has_value() || cone_angle > 0.; }
};
using TowerSlotGroup = std::pair<int, double>; // adhesion category and nozzle diameter
struct TowerPlanningInput {
    PlanStamp stamp;
    bool enabled = true;
    std::vector<TowerMaterial> materials;
    // First bed-contact source Z for each physical nozzle that actually prints on the bed.
    std::map<unsigned, double> bed_layer_heights;
    // Immutable non-tower extrusion order. No implicit sorting/reordering.
    std::vector<TowerAnchor> anchors;
    std::vector<TowerPurgeDemand> demands;
    // Explicit net budgets found by the step-11 replay for existing filler or
    // wall uses. Converted prefixes gain purge credit; unassigned structure
    // does not. This adds no new material use or printing height.
    std::vector<TowerAuxiliaryPurgeDemand> auxiliary_demands;
    // Configured fixed material applies to outer walls only. Interior purge
    // always retains its incoming material and diameter group.
    unsigned wall_filament = invalid_tool;
    TowerLayout layout;
    ExPolygons bed_area; // Usable bed with exclusions already subtracted.
    std::vector<TowerObstacle> obstacles; // Final placed model/support/adhesion.
    bool allow_shared_primary_slots = true; // Disable to replay using the independent-lane layout.
    std::set<TowerSlotGroup> individual_slot_groups; // Groups already retried on independent lanes.
    bool compact_structure = true; // Disable to replay the original dense bands at their original heights.
    double bridge_limit_mm = 0.; // Current process maximum; both limits must permit a span.
    bool common_shell = false;
    int shell_adhesion_category = -1; // Only this adhesion category may carry a mixed-material shell.
    bool independent_mixed_walls = false; // Retry an automatic mixed tower after exhausting the shared layouts.
    bool sparse_finish_fill = true; // Support-only control for separating the two structural uses.
    bool fixed_shell = false; // One continuous perimeter around the full layout, including a single lane.
    bool per_layer_shell = false; // Place a perimeter at every distinct interior layer top.
    unsigned shell_filament = invalid_tool; // Automatic owner. An explicit wall_filament takes precedence.
    bool use_purge_as_support = false; // Trim structural fill where the planned purge already supports the next band.
    // Coordinator output like compact_structure. The source order and purge slot remain unchanged.
    bool source_aligned_support = false;
    // Optional replay at the selected width. Only the fill between fixed source and purge levels may be merged.
    bool merge_structure_layers = false;
    // Optional replay of split tower visits. Only unreserved paths may join an existing visit.
    std::set<PlanId> grouped_support_anchors;
};

// Keep the immutable source order and project only the tower onto material-change layers.
void compact_tower_layers(TowerPlanningInput &input, bool startup_purge);
double tower_execution_z(const TowerPlanningInput &input, double tower_z);

struct TowerSlot {
    int adhesion_category = 0;
    double nozzle_diameter = 0.;
    size_t lane = 0;
    unsigned wall_filament = invalid_tool;
    // Axis-aligned BEFORE the common placement transform, in millimetres.
    Vec2d minimum = Vec2d::Zero();
    Vec2d maximum = Vec2d::Zero();
    double wall_width = 0.;
    double interior_width = 0.;
};
enum class TowerPathKind { Purge, SupportFill, MaterialContact, FinishFill, OuterWall, Brim, Chamfer };

inline bool is_wall_offset(TowerPathKind kind)
{
    return kind == TowerPathKind::Brim || kind == TowerPathKind::Chamfer;
}
struct TowerPath {
    TowerPathKind kind = TowerPathKind::SupportFill;
    ExtrusionPath path;
};
struct TowerBand {
    PlanId id = 0;
    size_t slot = invalid_index;
    TowerBandKind kind = TowerBandKind::Interior;
    unsigned filament_id = invalid_tool;
    ZSpan span;
    // Zero means no purge: it may be a supporting/contact/wall band only.
    PlanId demand_id = 0;
    PlanId before_event_id = 0;
    std::vector<PlanId> supporting_bands;
    ExPolygons area; // Actual swept path coverage, not a reserved rectangle.
    std::vector<TowerPath> paths;
    double geometric_volume = 0.;
    double effective_volume = 0.;
    double purge_volume = 0.; // Only explicitly budgeted Purge prefixes get credit.
    double brim_volume = 0.; // Effective bed adhesion, included in total volume but never in purge credit.
    double brim_width = 0.; // Rounded width on this bed-facing wall.
    // Measured from the near inner wall in slot-local Y. A negative end
    // extends to the far inner wall, including extra depth from purge replay.
    double interior_y_begin_mm = 0.;
    double interior_y_end_mm = -1.;
    double filled_y_end_mm = -1.; // Actual fill or automatic wall rear edge in slot-inner Y; negative uses the full reserved depth.
    double spaced_pitch_mm = 0.; // Nonzero for an intentionally open, aligned interior raster.
    bool sparse_structure = false;
    bool support_driven = false; // Partial track coverage is checked against actual lower and dependent upper extrusion.
    const char *structure_reason = "dense"; // Static diagnostic literal.
    double max_unsupported_mm = 0.; // Measured on this band against its actual lower paths.
};
struct TowerReservation {
    PlanId demand_id = 0;
    size_t slot = invalid_index;
    ZSpan span;
    // Interior footprint only. Independent walls do not consume this space.
    ExPolygons area;
};
struct TowerPurgeLedger {
    PlanId demand_id = 0;
    PlanId transaction_id = 0;
    double required_volume = 0.;
    double actual_volume = 0.;
};
struct TowerScheduledEvent {
    // Exactly one is nonzero. Tower band IDs have their own namespace.
    PlanId anchor_id = 0;
    PlanId band_id = 0;
    // Scheduling coordinate. A joined support band retains its exact deposition Z in its span.
    double print_z = 0.;
    unsigned filament_id = invalid_tool;
};
struct MultiDiameterTowerPlan {
    PlanStamp stamp;
    std::vector<TowerSlot> slots;
    std::vector<TowerBand> bands;
    std::vector<TowerReservation> reservations;
    std::vector<TowerPurgeLedger> purge;
    std::vector<TowerScheduledEvent> schedule;
    ExPolygons footprint; // Actual wall/fill swept footprint after placement.
    double maximum_z = 0.;
    size_t layout_attempts = 0;
    size_t shell_slot = invalid_index; // Host lane for the shared perimeter. Its wall material may differ from its interior.
    // Deterministic canonical description; no std::hash or rounded-Z identities.
    std::string signature;
    bool purge_grid = false; // Check actual split purge entries on the rebuilt supporting grid.
};
using TowerPlanningResult = std::variant<MultiDiameterTowerPlan, PlanError>;

std::shared_ptr<const WipeTowerPreview> execution_tower_preview(const TowerLayout &layout, const MultiDiameterTowerPlan &plan);

// Estimated square width for these local slots, including the gaps between them.
double suggested_tower_width(const TowerLayout &layout, const std::vector<TowerSlot> &slots);

// Complete offline rectangular-column planning. Dense foundations/contact
// surfaces establish support before creditable purge; independent wall ladders
// are not forced onto each tool-change Z. No device state is mutated.
TowerPlanningResult build_multi_diameter_tower_plan(const TowerPlanningInput &input,
    const std::function<void()> &cancel = {}, bool *used_shared_slots = nullptr,
    std::optional<TowerSlotGroup> *retry_group = nullptr, double *suggested_width = nullptr);
ValidationResult validate_multi_diameter_tower_plan(const TowerPlanningInput &input,
    const MultiDiameterTowerPlan &plan, const std::function<void()> &cancel = {});

struct TowerPathOverlap {
    Point plate_xy;
    double bottom_z, top_z;
};

// Only TowerOrderFailure::Obstacle is previewable.
ValidationResult check_tower_obstacles(const MultiDiameterTowerPlan &plan,
    const std::vector<TowerObstacle> &obstacles, TowerPathOverlap *overlap,
    const std::function<void()> &cancel = {});

// The step-11 residency coordinator calls observe only for a candidate that
// needs another full replay from its original state. A settled candidate is
// accepted without observe. This guard never declares transaction correctness.
class TowerCoordinationGuard {
public:
    explicit TowerCoordinationGuard(size_t maximum_attempts = 4) : m_limit(maximum_attempts) {}
    ValidationResult observe(const MultiDiameterTowerPlan &candidate);
    size_t attempts() const { return m_signatures.size(); }
private:
    size_t m_limit;
    std::vector<std::string> m_signatures;
};

namespace TowerPlanning {
// Shared by the planner and its independent validation pass.
ValidationResult validate_shell_options(const TowerPlanningInput &input);
const TowerMaterial *material(const TowerPlanningInput &input, unsigned filament);
PlanError error(PlanErrorCode code, const std::string &message,
    PlanId demand_id = 0, unsigned filament = invalid_tool, double z = -1.);
PlanError order_error(TowerOrderFailure reason, PlanErrorCode code, const std::string &message,
    PlanId demand_id = 0, unsigned filament = invalid_tool, double z = -1.);
// Geometry bounds before placement. Insetting the returned interior slot by wall_width
// gives the strip reserved for its fill, including its portion of the connected base.
TowerSlot interior_slot(const MultiDiameterTowerPlan &plan, size_t slot);
TowerSlot wall_slot(const MultiDiameterTowerPlan &plan, size_t slot);
double required_slot_depth(const TowerMaterial &material, const TowerLayout &layout,
    double wall_width, double interior_width, double height, double effective_volume, bool first_layer);
double required_wall_depth(const TowerMaterial &material, double width,
    double wall_width, double height, double effective_volume);
ValidationResult generate_geometry(const TowerPlanningInput &input,
    MultiDiameterTowerPlan &plan, const std::function<void()> &cancel);
// Only the binding path can defer signing until transaction IDs are final.
enum class SignatureMode { Refresh, DeferToBinding };

// Reduce structural extrusion on the frozen tower while preserving its visits,
// reservations, material budgets, and all actual upper/lower support constraints.
bool apply_sparse_tower_structure(const TowerPlanningInput &input, MultiDiameterTowerPlan &plan,
    const std::function<void()> &cancel = {}, SignatureMode mode = SignatureMode::Refresh);
using ShellWallLayers = std::map<double, const TowerBand *>;
// Real bead coverage must attach the four corners and bound every opening.
const char *check_sparse_footprint(const TowerPlanningInput &input, const TowerSlot &slot,
    const TowerBand &band, double limit, double common_edge_height = 0., const ShellWallLayers *walls = nullptr);
std::string signature(const TowerPlanningInput &input, const MultiDiameterTowerPlan &plan);
}
} // namespace Slic3r::MultiDiameter
#endif
