#ifndef slic3r_NoWipeTowerMaterialChange_hpp_
#define slic3r_NoWipeTowerMaterialChange_hpp_

#include "../BoundingBox.hpp"
#include "../ExtrusionEntity.hpp"
#include "../Point.hpp"

#include <string>

namespace Slic3r {

class Print;
class PrintConfig;
class PrintRegionConfig;
class PrintObjectConfig;
class PrintObject;
class LayerRegion;

enum class NoTowerModelReceiver { None, Skeleton };

struct NoTowerReceiverSelection
{
    bool support = false;
    NoTowerModelReceiver model = NoTowerModelReceiver::None;

    bool model_enabled() const noexcept
    {
        return model == NoTowerModelReceiver::Skeleton;
    }
};

// Skeleton routing depends on the tower and in-plate tool change settings.
// Equal settings select neither skeleton pipeline.
constexpr bool with_tower_skeleton_capability(bool tower, bool in_plate) noexcept
{
    return tower && !in_plate;
}
bool with_tower_skeleton_capability(const PrintConfig& config) noexcept;
bool no_tower_flush_capability(bool tower, bool in_plate) noexcept;
// Legacy overrides are exclusive to real towers or an explicitly capable camera-tower flow.
bool legacy_wiping_extrusions_enabled(const Print& print);
NoTowerReceiverSelection no_tower_receiver_selection(const PrintConfig&, const PrintObjectConfig&);
bool automatic_no_wipe_tower_model_receiving_enabled(const Print&, const PrintObject&);

struct NoWipeTowerMaterialChangeEntrance
{
    bool  valid      = false;
    Point start      = Point::Zero();
    Point toolchange = Point::Zero();
    // Toolchange point back to the selected continuous path's own start.
    // This may differ from start when a later path supplied the parking point.
    Polyline reverse_wipe;
};

// Select the job's unified no-tower pipeline, including its full external fallback.
// Each object must separately authorize its sources through no_tower_receiver_selection;
// no selection may bypass execution eligibility or the native source proofs.
bool automatic_no_wipe_tower_mode_enabled(const Print& print);
// Layer hooks may reset the E coordinate only. The optional result is set only
// when the entire script satisfies this narrow, motion-free contract.
bool support_flush_receiver_layer_hook_is_supported(const std::string& script, bool* resets_e = nullptr);
// Shared by no-tower skin generation and skeleton capacity planning. The
// configured depth is kept verbatim only above 85% host-wall brightness.
float no_wipe_tower_skin_infill_depth(float configured_depth_mm, float grayscale);
float no_wipe_tower_skin_infill_depth(const PrintConfig& print_config, const PrintRegionConfig& region_config);
// Geometry preparation may resolve the host before extrusion routing is finalized.
float no_wipe_tower_skin_infill_depth(const PrintConfig& print_config, const PrintRegionConfig& region_config, int wall_filament);
// Return the 1-based wall filament before any receiver reassignment.
int no_wipe_tower_host_wall_filament(const LayerRegion& region);
float no_wipe_tower_skin_infill_depth(const PrintConfig& print_config, const LayerRegion& region);

bool no_wipe_tower_no_purge_mode_enabled(const Print& print);
// Select by the tower switch, including single-filament and non-planning paths.
float configured_skeleton_infill_density_percent(const PrintConfig& print_config, const PrintRegionConfig& region_config);
// Ordinary single-filament Locked Zag uses the configured skin depth.
bool uses_native_single_filament_skin(const Print& print);
bool flush_into_skeleton_packing_mode_enabled(const Print& print);
bool flush_into_skeleton_force_external_fill_flush(const Print& print, coordf_t print_z);

NoWipeTowerMaterialChangeEntrance no_wipe_tower_material_change_entrance(
    ExtrusionEntitiesPtr candidates,
    const Point&         start_near,
    double               scaled_distance);

// Use an already frozen model output order without chaining or copying roots.
NoWipeTowerMaterialChangeEntrance no_wipe_tower_material_change_entrance(
    const ExtrusionEntity& frozen_output, double scaled_distance);

} // namespace Slic3r

#endif // slic3r_NoWipeTowerMaterialChange_hpp_
