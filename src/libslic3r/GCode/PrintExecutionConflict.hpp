#ifndef slic3r_PrintExecutionConflict_hpp_
#define slic3r_PrintExecutionConflict_hpp_

#include "../Exception.hpp"
#include "../Point.hpp"
#include <functional>
#include <optional>

namespace Slic3r::MultiDiameter {

struct PreparedExecutionInput;
struct ModelWallPlan;

enum class ObjectPathConflictPolicy { Reject, Report };

class ObjectPathConflict : public SlicingError {
public:
    ObjectPathConflict(const std::string &message, size_t object1, size_t instance1, size_t object2, size_t instance2,
                       const Point &xy, double bottom, double top, double reach)
        : SlicingError(message), first_object(object1), first_instance(instance1), second_object(object2),
          second_instance(instance2), plate_xy(xy), bottom_z(bottom), top_z(top), reach_mm(reach) {}

    // PrintObject IDs and zero-based placement indices in the source print.
    size_t first_object, first_instance, second_object, second_instance;
    // Scaled XY = local path point + instance shift - source plate origin.
    Point plate_xy;
    // Common physical deposition interval and sum of the two bead radii, in mm.
    double bottom_z, top_z, reach_mm;
};

// Probe the completed lower cap against just-generated upper walls. Shifts
// are plate-local. The caller must still prove the contact can be repaired.
std::optional<ObjectPathConflict> find_model_cap_conflict(
    const ModelWallPlan &lower, const Point &lower_shift, const ModelWallPlan &upper, const Point &upper_shift,
    double fine_height, const std::function<void()> &cancel = {});

// Check deposition from distinct placed instances before their plan can be exported.
// Throws ObjectPathConflict with the first conflicting pair and its plate position.
void check_placed_execution_paths(const PreparedExecutionInput &input, const std::function<void()> &cancel = {});
// All binding errors and cancellation still propagate to the caller.
std::optional<ObjectPathConflict> find_placed_execution_path_conflict(
    const PreparedExecutionInput &input, const std::function<void()> &cancel = {});

} // namespace Slic3r::MultiDiameter

#endif
