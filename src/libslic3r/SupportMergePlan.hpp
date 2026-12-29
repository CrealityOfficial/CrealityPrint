#ifndef slic3r_SupportMergePlan_hpp_
#define slic3r_SupportMergePlan_hpp_
#include "AdaptiveLayerMerge.hpp"
#include "ExPolygon.hpp"
#include "ExtrusionEntityCollection.hpp"

namespace Slic3r {
class PrintObject;
namespace MultiDiameter {
struct ModelWallPlan;
namespace ModelPlanning { class PlacedModelSlices; }

enum class SupportTaskKind { Base, Interface, TopContact, BottomContact, Transition };
struct SupportTaskSource {
    PlanId task_id = 0;
    SupportTaskKind kind = SupportTaskKind::Base;
    size_t contact_layer = invalid_index;
};
struct SupportTask {
    PlanId id = 0;
    RegionRole role = RegionRole::SupportBase;
    NozzleAssignment nozzle;
    ZSpan span;
    double actual_height = 0.;
    DepositionCrossSection cross_section = DepositionCrossSection::Ordinary;
    bool bed_contact = false;
    // Ordinary support owns a filled region; native tree tasks own the envelope
    // of their final paths, including branches and local contour repairs.
    ExPolygons area;
    SupportTaskKind kind = SupportTaskKind::Base;
    Polygons overhang;
    bool upper_transition = false;
    ExtrusionEntityCollection paths;
    // Source contact and resolved relationship remain diagnostic evidence.
    size_t contact_layer = invalid_index;
    std::vector<SupportTaskSource> sources;
    unsigned base_filament_id = invalid_tool;
    unsigned interface_filament_id = invalid_tool;
    std::string selection_reason;
};
struct SupportMergePlan {
    PlanStamp stamp;
    size_t object_id = 0;
    bool native_tree_paths = false;
    std::vector<SupportTask> tasks;
};
using SupportMergePlanningResult = std::variant<SupportMergePlan, PlanError>;
// Cap a multi-diameter support path without raising a lower first-layer or volumetric limit.
double limit_thin_support_speed(double speed, double role_speed, double height, double diameter);
// Resolves the native default tree style as well as explicitly selected Organic.
bool supports_tree_merge_plan(const PrintObject &object);
// Lifecycle ownership only; unsupported effective modes are rejected when building the plan.
bool uses_support_merge_plan(const PrintObject &object);
SupportMergePlanningResult build_support_merge_plan(const PrintObject &source,
    const ModelWallPlan &model, const std::function<void()> &cancel = {},
    const ModelPlanning::PlacedModelSlices *placed = nullptr);
ValidationResult validate_support_merge_plan(const PrintObject &source,
    const ModelWallPlan &model, const SupportMergePlan &plan,
    const std::function<void()> &cancel = {});
// Compare ordinary support occupancy before and after task reconciliation or merging.
ValidationResult validate_support_coverage(const PrintObject &source,
    const std::vector<SupportTask> &native, const std::vector<SupportTask> &final,
    const std::function<void()> &cancel = {});
} // namespace MultiDiameter
} // namespace Slic3r
#endif
