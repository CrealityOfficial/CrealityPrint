#ifndef slic3r_Fill_hpp_
#define slic3r_Fill_hpp_

#include <memory.h>
#include <memory>
#include <float.h>
#include <stdint.h>
#include <map>
#include <cstddef>
#include <vector>
#include <functional>

#include "../libslic3r.h"
#include "../PrintConfig.hpp"

#include "FillBase.hpp"

namespace Slic3r {

class ExtrusionEntityCollection;
class Layer;
class LayerRegion;

// A single homogeneous, detached model task. The caller has resolved material,
// actual cross-section and first-layer semantics; native patterns must not
// derive another Flow or apply a second bridge ratio.
struct NativeFillContext
{
    Flow flow;
    bool bed_contact = false;
    // All roles were partitioned together within their material domain.
    // Expanding a Flow group again would invade its neighboring groups.
    bool surfaces_partitioned = false;
    double sparse_spacing = 0.;
    double sparse_line_width = 0.;
    // Surfaces the native top generator actually processed and returned empty.
    ExPolygons *empty_monotonic_tops = nullptr;
    std::function<void()> throw_if_canceled;
    enum class BridgeScan { Normal, Centered, CenteredNarrow };
    BridgeScan bridge_scan = BridgeScan::Normal;

    // Only the initial scan may report a pattern failure to its island checks.
    ExPolygons *failed_surfaces = nullptr;
    bool fill_one(Fill &pattern, Surface &surface, const FillParams &params, ExtrusionEntityCollection &out) const;
};

struct LockedZagSkeletonMetrics
{
    double trajectory_length_mm = 0.;
    double extrusion_volume_mm3 = 0.;
    // Whole-group E5 error budget in output quanta: sum(2 * points + 4)
    // over every accepted extrusion leaf. Zero means UNKNOWN, never zero
    // error; consumers must reject credit until this count is proved. Legacy
    // aggregate metrics may retain zero because they are not executable groups.
    std::size_t e_quantization_steps = 0;
};

using LockedZagSkeletonMetricsByRegion = std::map<const LayerRegion*, LockedZagSkeletonMetrics>;
// Each entry is one complete native skeleton collection, before print/filament
// flow multipliers. A collection may contain several offset islands and flow
// subregions; none of those pieces can be reserved as an independent group.
using LockedZagSkeletonGroupsByRegion = std::map<const LayerRegion*, std::vector<LockedZagSkeletonMetrics>>;

LockedZagSkeletonMetricsByRegion simulate_layer_filament_wipe_locked_zag(
    const Layer& layer, float skeleton_density_percent);

class LockedZagSkeletonSimulation
{
public:
    explicit LockedZagSkeletonSimulation(const Layer& layer, bool include_solid_as_sparse = false);
    ~LockedZagSkeletonSimulation();

    LockedZagSkeletonSimulation(const LockedZagSkeletonSimulation&) = delete;
    LockedZagSkeletonSimulation& operator=(const LockedZagSkeletonSimulation&) = delete;

    // Preserve the active mode's floor: legacy minimum skeleton or automatic sparse density.
    LockedZagSkeletonMetricsByRegion simulate(float skeleton_density_percent, const LayerRegion* only_region = nullptr) const;
    // Joint planning additionally respects the configured skeleton-density floor.
    // Empty/invalid complete groups provide no capacity; volumes are geometric mm3.
    LockedZagSkeletonGroupsByRegion simulate_groups(float skeleton_density_percent, const LayerRegion* only_region = nullptr) const;

private:
    LockedZagSkeletonGroupsByRegion simulate_groups_impl(float skeleton_density_percent,
                                                        bool joint_density_planning, const LayerRegion* only_region) const;
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

// An interface class to Perl, aggregating an instance of a Fill and a FillData.
class Filler
{
public:
    Filler() : fill(nullptr) {}
    ~Filler() { 
        delete fill; 
        fill = nullptr;
    }
    Fill        *fill;
    FillParams   params;
};

} // namespace Slic3r

#endif // slic3r_Fill_hpp_
