#ifndef slic3r_PrintExecutionTower_hpp_
#define slic3r_PrintExecutionTower_hpp_

#include "PrintExecutionInput.hpp"
#include "../FDM/WipeTowerMultiDiameter.hpp"

namespace Slic3r { struct WipeTowerPreviewInput; }

namespace Slic3r::MultiDiameter {

// Local dimensions only. No model slicing, transaction replay or bed placement.
WipeTowerPreview estimate_execution_tower(const WipeTowerPreviewInput &snapshot);

// Resolve once per replay from the entire plate, independent of visit order.
struct ExecutionTowerFlushPolicy {
    ExecutionTowerFlushPolicy() = default;
    explicit ExecutionTowerFlushPolicy(const TowerPlanningInput &tower);

    bool enabled = false;
    unsigned wall_only_filament = invalid_tool;
};

// Cubic millimetres throughout. Only explicitly assigned Purge paths are
// creditable; ordinary tower structure remains real consumption, not credit.
// The first actual use does not invent an extra tower conditioning operation;
// explicit priming requests remain independent of this startup exception.
struct ExecutionFlushBudget {
    double required_flush_volume = 0.;
    double minimum_tower_volume = 0.;
    double requested_tower_volume = 0.;
    double device_flush_volume = 0.;
    double tower_flush_credit = 0.;
    double actual_tower_purge = 0.;
};
using ExecutionFlushBudgetResult = std::variant<ExecutionFlushBudget, PlanError>;
const DynamicPrintConfig *execution_tower_profile_context(const Print &print, const PreparedExecutionInput &input);
std::optional<double> execution_tower_conditioning_volume(const PrintConfig &config, unsigned filament, unsigned nozzle);
ExecutionFlushBudgetResult execution_flush_budget(const PrintConfig &config,
    const FilamentChangeTopology &topology, const ExecutionTowerFlushPolicy &tower,
    double actual_tower_purge = 0., bool startup = false);

// Zero-based source materials. A missing result selects separate walls, -1 a single
// adhesion category and a nonnegative result the wall category for a mixed tower.
std::optional<int> common_tower_shell_category(const PrintConfig &config, std::vector<unsigned> filaments);

// Resolve from the final routed purge, after structural feedback and sparse routing.
std::optional<TowerPurgeStart> execution_tower_start(const PrintConfig &config, const TowerBand &band,
    const ExecutionPathBinding &binding, const ExecutionDeposition &deposition);

// Actual completed wall centrelines in next-nozzle coordinates. The caller
// proves that the whole wall already exists at the transaction's exact Z.
std::vector<std::pair<Vec2f, Vec2f>> execution_tower_wall_segments(
    const TowerBand &band, const Vec2d &nozzle_offset);

// Comparable only for alternative orders of the same validated source paths.
// Volumes are effective cubic millimetres after the final residency replay.
struct ExecutionOrderCost {
    size_t transactions = 0, tower_visits = 0, physical_switches = 0, resident_replacements = 0, initializations = 0;
    double tower_depth_mm = 0., tower_mm3 = 0., device_mm3 = 0., purge_mm3 = 0., credit_mm3 = 0.;
    double travel_mm = 0., tower_seconds = 0., motion_seconds = 0.;
    double ironing_seconds = 0.; // Included once in tower_seconds.
};
std::optional<ExecutionOrderCost> execution_order_cost(const PrintConfig &config, const PreparedExecutionInput &input,
    const std::function<void()> &cancel = {});
bool preserves_execution_order_cost(const ExecutionOrderCost &candidate, const ExecutionOrderCost &baseline);
bool improves_execution_order_cost(const ExecutionOrderCost &candidate, const ExecutionOrderCost &baseline);

struct TowerRouteChanges {
    size_t groups = 0, reordered_groups = 0;
    std::vector<PlanId> reversed_support_ids;
};
// Edit a copy of the frozen tower. The caller must rebind and validate it before publication.
TowerRouteChanges shorten_tower_routes(const PrintConfig &config, const PreparedExecutionInput &input,
    MultiDiameterTowerPlan &plan, const std::function<void()> &cancel);

struct TowerSourceOrder {
    size_t model_joined = 0, model_advanced = 0, support_deferred = 0, saved_changes = 0;
    bool changed() const { return model_joined || model_advanced || support_deferred; }
};

// Apply the per-layer nozzle order. Omit grouping when replaying the original schedule.
void order_execution_by_nozzle(PreparedExecutionInput &input, const PrintConfig &config,
    const DynamicPrintConfig &profile, const std::function<void()> &cancel, TowerSourceOrder *grouping = nullptr);
// Group a support material with its model only while source paths are still unfrozen.
void group_support_with_model(PreparedExecutionInput &input, const DynamicPrintConfig &profile,
    TowerSourceOrder &result, const std::function<void()> &cancel);
// Recheck the actual paths crossed by a delayed support block in the exported order.
bool valid_deferred_support(const PreparedExecutionInput &input, size_t first_support,
    const std::function<void()> &cancel);

struct ExecutionTowerSettings {
    size_t maximum_coordination_attempts = 12;
    // No implicit final layer. A caller requesting an actual finishing purge
    // supplies its material, absolute Z and effective volume explicitly.
    unsigned finish_filament = invalid_tool;
    double finish_z = 0.;
    double finish_volume = 0.;
    bool evaluate_source_order = true;
    // Optional owner when comparing or replaying automatic perimeter schedules.
    unsigned preferred_shell_filament = invalid_tool;
};

class TowerPathConflict : public SlicingError {
public:
    using SlicingError::SlicingError;
};

// Collect placed paths only after all tower geometry and source ordering are final.
ValidationResult check_execution_tower_obstacles(const PreparedExecutionInput &input,
    TowerPathOverlap &overlap, const std::function<void()> &cancel = {});

// Reconstruct fixed source anchors, resolved materials and
// current configuration. Tower bindings are excluded from the source sequence.
using ExecutionTowerSourceResult = std::variant<TowerPlanningInput, PlanError>;
ExecutionTowerSourceResult execution_tower_source_input(const Print &print,
    const PreparedExecutionInput &input, const ExecutionTowerSettings &settings = {},
    const std::function<void()> &cancel = {}, bool include_source_demands = false);

// Check the execution bindings of a freshly frozen planning candidate. The selected
// plan still requires the whole-plate preflight before it can be published.
ValidationResult validate_execution_tower_candidate(const Print &print, const PreparedExecutionInput &input);

// Source-only events/path bindings must already be fixed and captured. All
// transactions are rebuilt from the same unknown initial nozzle residents.
// No live Print state or ordinary/legacy tower output is modified here.
ValidationResult prepare_execution_tower(const Print &print, PreparedExecutionInput &input,
    const std::function<void()> &cancel = {});
ValidationResult prepare_execution_tower(const Print &print, PreparedExecutionInput &input,
    const ExecutionTowerSettings &settings, const std::function<void()> &cancel = {});

} // namespace Slic3r::MultiDiameter
#endif
