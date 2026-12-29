#ifndef slic3r_AdhesionPlan_hpp_
#define slic3r_AdhesionPlan_hpp_

#include "AdaptiveLayerMerge.hpp"
#include "ExPolygon.hpp"
#include "ExtrusionEntityCollection.hpp"

namespace Slic3r {
class Print;
class PrintObject;
namespace MultiDiameter {
struct ModelWallPlan;
struct SupportMergePlan;

enum class AdhesionTaskKind { ModelBrim, SupportBrim, Skirt };
struct AdhesionTask {
    PlanId id = 0;
    AdhesionTaskKind kind = AdhesionTaskKind::ModelBrim;
    NozzleAssignment nozzle;
    ZSpan span;
    double actual_height = 0.;
    bool bed_contact = false;
    // Model-brim source binding. Native support keeps its own bed expansion.
    size_t source_region = invalid_index;
    ExPolygons source_footprint;
    // Exact final path coverage, in the same object-local XY as the source.
    ExPolygons area;
    ExtrusionEntityCollection paths;
    size_t source_object_id = 0;
    size_t instance_index = 0;
    size_t skirt_group = invalid_index;
};
struct AdhesionInstanceRef {
    size_t object_id = 0;
    size_t instance_index = 0;
};
struct AdhesionSkirtGroup {
    std::vector<AdhesionInstanceRef> members;
};
struct AdhesionObjectSource {
    const PrintObject *source = nullptr;
    const ModelWallPlan *model = nullptr;
    const SupportMergePlan *support = nullptr;
};
// One result per source bed group, including a legitimate empty native result.
// This prevents omission of an entire instance's brim from looking like success.
struct AdhesionBrimResult {
    size_t source_object_id = 0;
    size_t instance_index = 0;
    size_t source_region = invalid_index;
    NozzleAssignment nozzle;
    ZSpan span;
    PlanId task_id = 0; // Zero means native generation retained no printable path.
};
struct AdhesionPlan {
    PlanStamp stamp;
    size_t object_id = 0;
    std::vector<AdhesionTask> tasks;
    std::vector<AdhesionSkirtGroup> skirt_groups;
    std::vector<AdhesionBrimResult> brim_results;
};
using AdhesionPlanningResult = std::variant<AdhesionPlan, PlanError>;

// Every task remains local to its explicit object/instance; placement is applied
// once at export. Plate skirts are owned by one group representative.
AdhesionPlanningResult build_plate_adhesion_plan(const std::vector<AdhesionObjectSource> &sources,
    PlanStamp stamp, const std::function<void()> &cancel = {});
ValidationResult validate_plate_adhesion_plan(const std::vector<AdhesionObjectSource> &sources,
    const AdhesionPlan &plan, const std::function<void()> &cancel = {});

// Native single-diameter slicing keeps its existing adhesion path.
bool uses_adhesion_plan(const Print &print);

} // namespace MultiDiameter
} // namespace Slic3r
#endif // slic3r_AdhesionPlan_hpp_
