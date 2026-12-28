#ifndef slic3r_PrintExecutionInput_hpp_
#define slic3r_PrintExecutionInput_hpp_

#include "PrintExecutionPlan.hpp"
#include "PrintExecutionConflict.hpp"
#include "WipeTower.hpp"
#include "../ExtrusionEntity.hpp"
#include "../CustomGCode.hpp"
#include <map>
#include <memory>
#include <unordered_set>

namespace Slic3r {
class Print;
class PrintObject;
class SurfaceCollection;

namespace MultiDiameter {

struct ModelWallPlan;
struct SupportMergePlan;
struct AdhesionPlan;
struct TowerPlanningInput;
struct MultiDiameterTowerPlan;
enum class ModelPathKind { WallPerimeter, WallThinFill, Fill };
struct ModelPathRef {
    ModelPathKind kind = ModelPathKind::WallPerimeter;
    PlanId patch_id = 0;
    size_t leaf_index = invalid_index;
};

// The export workspace copies classified regions verbatim. Only whole layer
// islands may be permuted by the native travel ordering.
bool same_export_islands(const ExPolygons &actual, const ExPolygons &expected);
bool same_export_fill_surfaces(const SurfaceCollection &actual, const SurfaceCollection &expected);

// Visit the planar subpaths of one bound Path, MultiPath or Loop, keeping native widths.
bool collect_native_execution_paths(const ExtrusionEntity &entity, std::vector<const ExtrusionPath *> &paths);

// Recurse only collections. Preserve Loop/MultiPath ordering and semantics.
void collect_execution_entities(const ExtrusionEntity &entity,
                                std::vector<const ExtrusionEntity *> &entities);
// Geometric material volume only; native E0 connection paths contribute zero.
double execution_geometric_volume(const ExtrusionEntity &entity);

struct SupportPathRef {
    PlanId task_id = 0;
    size_t leaf_index = invalid_index;
};

struct AdhesionPathRef {
    PlanId task_id = 0;
    size_t leaf_index = invalid_index;
};

struct TowerPathRef {
    PlanId band_id = 0;
    size_t path_index = invalid_index;
    bool purge = false;
    bool lifecycle = false; // Priming and finish paths have no model anchor.
    bool brim = false;
};

struct ExecutionPathBinding {
    // Model/support/adhesion: object-local scaled XY. Tower: plate-local scaled XY.
    // GeometryRef::index indexes this immutable, per-export entity/path store.
    ExtrusionPath path; // Step-2 fixture and independent tower path.
    double speed_mm_s = 0.; // Native entity: -1 selects role/auxiliary speed at export.
    std::shared_ptr<const ExtrusionEntity> entity; // Actual model/support/adhesion Loop/MultiPath/Path.
    std::optional<ModelPathRef> model_source;
    std::optional<SupportPathRef> support_source;
    std::optional<AdhesionPathRef> adhesion_source;
    std::optional<TowerPathRef> tower_source;
};

struct ExecutionMoveBinding {
    PlanId event_id = 0;
    Vec2d target = Vec2d::Zero(); // Plate-local millimetres.
};

struct ExecutionBedContact {
    Polygon hull; // World XY, including placement of every bed-facing instance.
    std::vector<unsigned> filaments;
};

struct ExecutionInstanceSnapshot {
    size_t model_instance_id = 0;
    Point shift;
};

// One preparation pass only. The model builder can record the exact immutable
// result of its wall/fill checks. Imported bindings and later captures start empty.
class CheckedModelPlans {
    std::unordered_set<std::shared_ptr<const ModelWallPlan>> m_plans;
    friend class ExecutionModelWorkspace;
    friend ValidationResult capture_execution_input_source(const Print &, PreparedExecutionInput &, const CheckedModelPlans &);
};

struct ExecutionObjectBinding {
    size_t source_object_id = 0;
    size_t source_perimeters_timestamp = 0;
    std::vector<size_t> source_step_timestamps;
    std::shared_ptr<const ModelWallPlan> model_plan;
    std::shared_ptr<const SupportMergePlan> support_plan;
    std::shared_ptr<const PrintObject> export_object;
    std::vector<ExecutionInstanceSnapshot> instances;
    ExecutionBedContact bed_contact;

    // Terminal model and support extrusions at an actual deposition floor.
    ExPolygons floor_footprint(size_t layer_index, double bottom_z) const;

    bool has_validated_model_geometry() const
    {
        return m_validated_model_plan && m_validated_model_plan == model_plan;
    }

private:
    // Tower candidates share this exact immutable model, checked against its live source.
    std::shared_ptr<const ModelWallPlan> m_validated_model_plan;
    friend ValidationResult capture_execution_input_source(const Print &, PreparedExecutionInput &, const CheckedModelPlans &);
};

// The slicing thread owns the contents. Apply detaches the whole cache on a
// model change, so an interrupted export cannot publish into a later job.
struct ModelGeometryCache {
    struct Object {
        std::shared_ptr<const ModelWallPlan> model;
        std::shared_ptr<const SupportMergePlan> support;
        size_t support_timestamp;
    };
    std::vector<Object> objects;
    int plate_index = -1;
    CustomGCode::Info custom_gcodes;
    bool matches(const Print &print) const;
};

// The tower plan retains the uncut row. Only the selected output starts at entry.
struct TowerPurgeStart {
    Point origin, entry, tip;
    double back_speed = 0., return_speed = 0.; // mm/s
    double retract_mm = 0., retract_seconds = 0.;
    bool ironing() const { return tip != entry; }
    double ironing_distance() const { return unscale<double>(tip.distance_to(entry)); }
    double ironing_seconds() const {
        return ironing() ? ironing_distance() * (1. / back_speed + 1. / return_speed) + retract_seconds : 0.;
    }
    bool operator==(const TowerPurgeStart &other) const {
        return origin == other.origin && entry == other.entry && tip == other.tip &&
            back_speed == other.back_speed &&
            return_speed == other.return_speed && retract_mm == other.retract_mm && retract_seconds == other.retract_seconds;
    }
};

struct PreparedExecutionInput {
    // Model, support and adhesion use the geometry revision. Tower events and
    // path bindings always use the new execution revision.
    std::optional<PlanStamp> reused_geometry_stamp;
    PlanStamp geometry_stamp() const { return reused_geometry_stamp.value_or(context.stamp); }
    PlanValidationContext context;
    PrintExecutionPlan plan;
    std::vector<ExecutionPathBinding> paths;
    std::vector<ExecutionMoveBinding> moves;
    std::vector<WipeTower::ExecutionTransaction> transactions;
    std::vector<ExecutionObjectBinding> objects;
    std::shared_ptr<const AdhesionPlan> adhesion_plan; // Whole-plate adhesion; each task binds its placed owner.
    std::shared_ptr<const TowerPlanningInput> tower_input;
    std::shared_ptr<const MultiDiameterTowerPlan> tower_plan;
    std::map<PlanId, TowerPurgeStart> tower_starts; // Only events with a nontrivial start motion.
    const TowerPurgeStart *tower_start(PlanId event_id) const {
        const auto it = tower_starts.find(event_id);
        return it == tower_starts.end() ? nullptr : &it->second;
    }
    Point tower_entry(const ExecutionEvent &event) const {
        if (const auto *start = tower_start(event.id)) return start->entry;
        return paths.at(event.deposition->path.index).path.first_point();
    }
    bool has_model_plan() const { return !objects.empty(); }
    const ExecutionObjectBinding *find_object(size_t object_id) const {
        for (const auto &object : objects)
            if (object.source_object_id == object_id) return &object;
        return nullptr;
    }
    CustomGCode::Info source_custom_gcodes;
    int source_modified_count = -1;
    ExecutionBedContact bed_contact;
    unsigned initial_filament = invalid_tool;
    // Material used for the machine-start prime line, before planned nozzle transactions.
    unsigned startup_prime_filament(const PrintConfig &config) const;
    // One row per physical nozzle. -1 means unknown, not empty/initialized.
    std::vector<int> initial_residents;
    // Legacy fixture identity only. Real models use objects and per-instance evidence.
    size_t source_object_id = 0;
    size_t source_perimeters_timestamp = 0;
    std::vector<std::pair<std::string, std::string>> source_print_config;
    double source_tower_print_flow_ratio = 0.; // From default_region_config.
    Point source_instance_shift;
    int source_plate_index = 0;
    bool source_no_check = false;
    Vec3d source_plate_origin = Vec3d::Zero();
    // A reported conflict belongs to the bound model paths of this candidate.
    std::optional<ObjectPathConflict> object_path_conflict;
};

void update_execution_bed_contacts(PreparedExecutionInput &input);

// Shared GUI/CLI preflight. Uses current effective configuration and materials;
// does not require generated layers or a prepared execution plan.
ValidationResult validate_model_execution_mode(const Print &print);

// Set objects first for real model export; the fixture uses completed live perimeters.
// Capture before copying source paths. A later validation compares these values
// to the live Print rather than accepting the input's own stamp as evidence.
ValidationResult capture_execution_input_source(const Print &print, PreparedExecutionInput &input,
                                                const CheckedModelPlans &checked = {});

// Check immutable source geometry during binding and the merged schedule after tower planning.
ValidationResult validate_bound_execution_paths(const Print &print, const PreparedExecutionInput &input);
ValidationResult validate_frozen_execution_schedule(const Print &print, const PreparedExecutionInput &input);
ValidationResult validate_execution_source_revision(const Print &print, const PreparedExecutionInput &input);
// Controlled by-layer export: placed objects with settled model/support/adhesion roles
// or isolated manual fixture paths.
// Validates live layer bindings, path metadata, topology replay and declared
// purge accounting. It does not plan a complete print or certify collision
// freedom. The caller must provide a CURRENT owner snapshot/revision.
ValidationResult validate_prepared_execution_input(const Print &print,
                                                   const PreparedExecutionInput &input);

using PreparedExecutionResult = std::variant<PreparedExecutionInput, PlanError>;

// Order the bound source depositions before adding pauses, tower paths and transactions.
bool automatic_filament_order(const DynamicPrintConfig &config, bool first_layer);
std::optional<double> thin_support_start_z(const PreparedExecutionInput &input, const DynamicPrintConfig &config);
int execution_source_phase(const PreparedExecutionInput &input, const ExecutionEvent &event, std::optional<double> support_start = {});
void order_execution_depositions(PreparedExecutionInput &input, const DynamicPrintConfig &config,
                                 const std::function<void()> &cancel);

// Resolve against actual model/support layers. Auxiliary tower layers may
// change during coordination and must never attract a pause.
struct ResolvedPause {
    size_t source_index;
    double print_z;
};
ValidationResult resolve_execution_pauses(const PreparedExecutionInput &input, std::vector<ResolvedPause> &pauses);

enum class ExecutionOrderCandidate { PreferFewerVisits, PreferLoadedNozzle, GroupRegionMaterials, GroupRegionResidents };

struct ExecutionOrderSearchStats {
    struct Window {
        double z_mm = 0., elapsed_ms = 0.;
        PlanId first_id = 0;
        size_t path_count = 0, nodes = 0, geometry_work = 0;
        const char *reason = nullptr;
    };
    bool collect_windows = false;
    std::vector<Window> windows;
    size_t nodes = 0, groups = 0, reordered_groups = 0, budget_fallbacks = 0, geometry_fallbacks = 0;
    double elapsed_ms = 0.;
};

// Try a bounded topological order of the material runs in an already ordered
// source plan. A pause and every phase/Z boundary are hard barriers.
bool reorder_execution_source_candidate(PreparedExecutionInput &input, const DynamicPrintConfig &config,
    ExecutionOrderCandidate strategy, const std::function<void()> &cancel);
bool reorder_execution_source_candidate(PreparedExecutionInput &input, const DynamicPrintConfig &config,
    ExecutionOrderCandidate strategy, const std::function<void()> &cancel, ExecutionOrderSearchStats &stats);

// Builds the immutable model/support/adhesion/tower input for the selected execution route.
PreparedExecutionResult make_prepared_model_execution(Print &print, PlanStamp stamp,
    ObjectPathConflictPolicy conflict_policy = ObjectPathConflictPolicy::Reject, int *plate_progress = nullptr,
    ModelGeometryCache *geometry_cache = nullptr,
    const std::function<bool(const ObjectPathConflict &)> &prepare_early_contact = {});

struct ExecutionFixtureSettings {
    PlanStamp stamp;
    unsigned initial_filament = invalid_tool;
    unsigned second_filament = invalid_tool;
    Vec2d tower_origin = Vec2d::Zero(); // Plate-local millimetres.
    double speed_mm_s = 20.;
};

// Builds a manual interface fixture from existing real wall paths/layers.
// Requires compatible real source layers and two mapped nozzle diameters;
// missing prerequisites fail explicitly. This is not an automatic planner.
PreparedExecutionResult make_prepared_execution_fixture(const Print &print,
                                                        const ExecutionFixtureSettings &settings);

} // namespace MultiDiameter
} // namespace Slic3r

#endif
