#ifndef slic3r_Fill_Tower_FillLayerFilamentWipePacking_hpp_
#define slic3r_Fill_Tower_FillLayerFilamentWipePacking_hpp_

#include "../../libslic3r.h"
#include "../../FDM/FlushReceiver/Plan.hpp"

#include <map>
#include <set>
#include <cstddef>
#include <vector>

namespace Slic3r {

class LayerRegion;
class Print;
class Surface;
class ToolOrdering;

namespace FillTower {

struct LayerFilamentWipePackingTransition
{
    coord_t      print_z      = 0;
    unsigned int old_extruder = (unsigned int)-1;
    unsigned int new_extruder = (unsigned int)-1;

    bool operator==(const LayerFilamentWipePackingTransition& rhs) const
    {
        return print_z == rhs.print_z && old_extruder == rhs.old_extruder && new_extruder == rhs.new_extruder;
    }

    bool operator<(const LayerFilamentWipePackingTransition& rhs) const
    {
        if (print_z != rhs.print_z)
            return print_z < rhs.print_z;
        if (old_extruder != rhs.old_extruder)
            return old_extruder < rhs.old_extruder;
        return new_extruder < rhs.new_extruder;
    }
};

using LayerFilamentWipePackingTransitionRegionVolumes =
    std::map<const LayerRegion*, std::map<unsigned int, float>>;

struct LayerFilamentWipePackingPlan
{
    std::map<const Surface*, float>                    sparse_infill_densities;
    std::map<const Surface*, float>                    skin_depths;
    std::set<const Surface*>                           plain_infill_surfaces;
    std::set<LayerFilamentWipePackingTransition>       infill_transitions;
    std::set<LayerFilamentWipePackingTransition>       external_flush_transitions;
    std::map<LayerFilamentWipePackingTransition,
             LayerFilamentWipePackingTransitionRegionVolumes> transition_region_volumes;
};

LayerFilamentWipePackingTransition layer_filament_wipe_packing_transition_key(
    coordf_t print_z, unsigned int old_extruder, unsigned int new_extruder);

LayerFilamentWipePackingPlan plan_layer_filament_wipe_packing(
    const Print& print, const ToolOrdering& tool_ordering,
    const std::set<LayerFilamentWipePackingTransition>& blocked_transitions = {},
    bool use_actual_trajectory_capacity = false,
    bool perform_density_search = true);

/// Model density hints for automatic no-tower flushing. Native support stays
/// fixed and is allocated first; only rebuilt real model paths grant credit.
struct ModelDensityPlan
{
    std::map<const Surface*, float> sparse_infill_densities;
    // Statistic only: each growing layer retains its independently checked
    // request. No maximum is propagated to other layers or support geometry.
    float       max_requested_density = 0.f;
    std::size_t target_transitions = 0;
    std::size_t support_credited_transitions = 0;
    std::size_t model_credited_transitions = 0;
    bool        density_increased = false;
    std::map<coord_t, float> requested_densities_by_layer;
    std::vector<FlushReceiver::EventDensityTarget> event_targets;
    // Model growth statistic; excludes untouched skin/perimeters and support.
    // This is not measured net filament saved.
    double added_geometry_mm3 = 0.;
};

/// Automatic model density follows no-tower mode independently of legacy
/// flush permissions. Native support participates through the fixed source pool.
bool model_density_mode_enabled(const Print& print);

// Lifetime is restricted to the synchronous replans of one export. The
// implementation stores only simulated group metrics tied to prepared regions.
struct IdlePurgeDensityCache
{
    IdlePurgeDensityCache();
    ~IdlePurgeDensityCache();
    void clear();
    IdlePurgeDensityCache(const IdlePurgeDensityCache&) = delete;
    IdlePurgeDensityCache& operator=(const IdlePurgeDensityCache&) = delete;

    struct LayerTrials;
    std::vector<LayerTrials> layers;
};

/// Preserve native support priority, then search model density for the actual
/// event remainder. User model floors, E5 search reserve and final real-path
/// credit rules remain unchanged. Trials never authorize executable credit.
ModelDensityPlan plan_model_density(const Print& print, const ToolOrdering& tool_ordering,
                                    IdlePurgeDensityCache* cache = nullptr,
                                    const std::set<double>* heights = nullptr);

} // namespace FillTower

} // namespace Slic3r

#endif // slic3r_Fill_Tower_FillLayerFilamentWipePacking_hpp_
