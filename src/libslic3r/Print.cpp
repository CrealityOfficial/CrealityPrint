#include "GCode/GCodeExportWriteTask.hpp"
#include <system_error>
#include "Config.hpp"
#include "Exception.hpp"
#include "Print.hpp"
#ifdef CREALITY_RUNTIME_BUILD_METADATA
#include "common_header/common_header.h"
#endif
#include "GCode/ScopedToolQueries.hpp"
#include "DoubleWallValidation.hpp"
#include "DoubleWallCoverage.hpp"
#include "VirtualFilamentResolver.hpp"
#include "TextureMappingTargetColor.hpp"
#include "SkeletonFlushDensitySimulator.hpp"
#include "BoundingBox.hpp"
#include "Brim.hpp"
#include "ClipperUtils.hpp"
#include "Extruder.hpp"
#include "FDM/WipeTowerCreality.hpp"
#include "WipeTowerPlacement.hpp"
#include "FDM/WipeTowerMultiDiameterSupport.hpp"
#include "GCode/PrintExecutionTower.hpp"
#include "FDM/NoWipeTowerMaterialChange.hpp"
#include "FDM/FlushReceiver/Plan.hpp"
#include "FDM/FlushReceiver/Support.hpp"
#include "FDM/FlushReceiver/Program.hpp"
#include "Flow.hpp"
#include "Fill/NoWipeTowerFlushIntoSkeleton.hpp"
#include "Fill/Tower/FillLayerFilamentWipePacking.hpp"
#include "Geometry/ConvexHull.hpp"
#include "Diagnostics/Performance.hpp"
#include "I18N.hpp"
#include "ShortestPath.hpp"
#include "SlicesToTriangleMesh.hpp"
#include "Support/SupportMaterial.hpp"
#include "Thread.hpp"
#include "Time.hpp"
#include "GCode.hpp"
#include "GCode/PrintExecutionInput.hpp"
#include "ParameterUtils.hpp"
#include "GCode/PrintExecutionConflict.hpp"
#include "MultiDiameterDiagnostics.hpp"
#include "SupportMergePlan.hpp"
#include "AdhesionPlan.hpp"
#include "VariableSection.hpp"
#include "GCode/IdlePurgeReplay.hpp"
#include "FDM/WipeTowerTiming.hpp"
#include "GCode/WipeTower.hpp"
#include "GCode/WipeTower2.hpp"
#include "libslic3r/FDM/WipeTowerCreality.hpp"

#include "Utils.hpp"
#include "PrintConfig.hpp"
#include "Model.hpp"
#include "format.hpp"
#include <float.h>
#include <cstdint>
#include <exception>
#include "libslic3r/FDM/Filament.hpp"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <mutex>
#include <sstream>
#include <thread>
#include <type_traits>
#include <set>
#include <unordered_set>
#include <boost/filesystem/path.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/format.hpp>
#include <boost/regex.hpp>
#include <boost/nowide/fstream.hpp>
#include <boost/nowide/cstdlib.hpp>

#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>

//BBS: add json support
#include "nlohmann/json.hpp"

#include "GCode/ConflictChecker.hpp"

#include <codecvt>
#include "baseline.hpp"
#include "baselineorcinput.hpp"

#include "libslic3r/FDM/MachineVender.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

using namespace nlohmann;

// Mark string for localization and translate.
#define L(s) Slic3r::I18N::translate(s)

namespace Slic3r {

namespace {
static ExPolygons wipe_tower_expolygons_from_polylines(const Polylines& polylines, bool first_polyline_only)
{
    Polygons polygons;
    const size_t count = first_polyline_only ? std::min<size_t>(polylines.size(), 1) : polylines.size();
    polygons.reserve(count);

    for (size_t i = 0; i < count; ++i) {
        Polygon polygon(polylines[i].points);
        remove_same_neighbor(polygon);
        remove_sticks(polygon);
        if (!polygon.is_valid() || std::abs(polygon.area()) <= 1.0)
            continue;
        polygon.make_counter_clockwise();
        polygons.emplace_back(std::move(polygon));
    }

    remove_degenerate(polygons);
    return polygons.empty() ? ExPolygons{} : union_ex(polygons);
}

static TriangleMesh wipe_tower_mesh_from_outer_wall(const std::map<float, Polylines>& outer_wall, float height, bool first_polyline_only)
{
    if (height <= EPSILON || outer_wall.empty())
        return {};

    std::vector<ExPolygons> slices;
    std::vector<float>      grid;
    slices.reserve(outer_wall.size());
    grid.reserve(outer_wall.size());

    for (const auto& [z, polylines] : outer_wall) {
        if (z <= EPSILON || polylines.empty())
            continue;
        if (z > height + EPSILON)
            continue;

        ExPolygons slice = wipe_tower_expolygons_from_polylines(polylines, first_polyline_only);
        if (slice.empty())
            continue;

        const float layer_z = std::min(z, height);
        if (!grid.empty() && layer_z <= grid.back() + EPSILON) {
            slices.back() = std::move(slice);
            grid.back()   = layer_z;
            continue;
        }

        slices.emplace_back(std::move(slice));
        grid.emplace_back(layer_z);
    }

    if (slices.empty())
        return {};

    if (height > grid.back() + EPSILON) {
        slices.emplace_back(slices.back());
        grid.emplace_back(height);
    }

    indexed_triangle_set mesh = slices_to_mesh(slices, 0.0, grid);
    return mesh.empty() ? TriangleMesh{} : TriangleMesh(std::move(mesh));
}

static TriangleMesh wipe_tower_brim_mesh_from_outer_wall(const std::map<float, Polylines>& outer_wall, float first_layer_height)
{
    if (first_layer_height <= EPSILON || outer_wall.empty())
        return {};

    ExPolygons brim = wipe_tower_expolygons_from_polylines(outer_wall.begin()->second, false);
    if (brim.empty())
        return {};

    std::vector<ExPolygons> slices;
    slices.emplace_back(std::move(brim));
    std::vector<float> grid{first_layer_height};

    indexed_triangle_set mesh = slices_to_mesh(slices, 0.0, grid);
    return mesh.empty() ? TriangleMesh{} : TriangleMesh(std::move(mesh));
}

std::string format_zaa_mm(double value)
{
    // Keep enough digits that a displayed recommended maximum is not rounded
    // upward past the actual object-specific limit.
    std::ostringstream stream;
    stream << std::fixed << std::setprecision(6) << value;
    std::string formatted = stream.str();
    formatted.erase(formatted.find_last_not_of('0') + 1);
    if (!formatted.empty() && formatted.back() == '.')
        formatted.pop_back();
    return formatted;
}

std::string format_zaa_slice_plane_offset_limit_error(
    const std::vector<ZaaSlicePlaneOffsetObjectViolation> &violations)
{
    if (violations.empty())
        throw LogicError(_u8L("ZAA slice-plane offset error requires at least one violation"));

    std::ostringstream message;
    message << _u8L("Z contouring slice-plane offset is too high.") << "\n\n";
    message << _u8L("Slicing was stopped before geometry generation because the configured offset does not fit inside the thinnest prepared layer.") << "\n";
    for (const ZaaSlicePlaneOffsetObjectViolation &object_violation : violations) {
        const std::string object_name = object_violation.object_name.empty()
            ? _u8L("Object")
            : object_violation.object_name;
        const ZaaSlicePlaneOffsetViolation &limit = object_violation.limit;
        message << Slic3r::format(
            _u8L("%1%: requested %2% mm; recommended maximum %3% mm (minimum layer height %4% mm, top-boundary clearance %5% mm)."),
            object_name,
            format_zaa_mm(limit.requested_offset_mm),
            format_zaa_mm(limit.maximum_offset_mm),
            format_zaa_mm(limit.min_layer_height_mm),
            format_zaa_mm(limit.top_clearance_mm)) << "\n";
    }
    message << "\n" << _u8L("Set the value to the recommended maximum or lower, or set it to 0 for automatic selection.");
    return message.str();
}

// Rebuild the Locked-Zag skeletons before WipingExtrusions stores pointers to
// the current fill collections. The simulator only changes the hidden
// erInternalInfill paths; mark_wiping_extrusions() still decides which part
// of those paths is assigned to the old extruder.
static void replace_skeletons_for_flush_volume(Print& print, coordf_t print_z, float flush_volume)
{
    if (flush_volume <= EPSILON)
        return;

    for (PrintObject* object : print.objects()) {
        Layer* layer = object->get_layer_at_printz(print_z, EPSILON);
        if (layer == nullptr || !object->config().flush_into_skeleton.value)
            continue;

        size_t region_id = 0;
        for (LayerRegion* layer_region : layer->regions()) {
            SkeletonFlushDensityResult result =
                replace_skeleton_with_flush_density(*layer_region, flush_volume);
            if (result.replaced) {
                BOOST_LOG_TRIVIAL(debug)
                    << "Locked-Zag skeleton flush density: z=" << print_z
                    << ", object=" << object->id().id
                    << ", region=" << region_id
                    << ", density=" << result.selected_density * 100.f
                    << "% , base=" << result.base_volume
                    << " mm3, simulated=" << result.simulated_volume
                    << " mm3, required=" << result.required_volume
                    << " mm3, target_met=" << (result.target_met ? "yes" : "no")
                    << ", simulations=" << result.simulation_count;
            }
            ++region_id;
        }
    }
}
void mark_skeleton_flush_extrusions_for_tool_ordering(Print& print, ToolOrdering& tool_ordering)
{
    if (!print.config().enable_prime_tower.value &&
        (!print.config().prime_tower_toolchange_at_start.value || !print.has_prime_volume_solid_skeleton()))
        return;
    // Automatic no-tower packing owns one ledger for native support and model infill.
    // Never populate legacy object-wide wipe overrides for the same paths.
    if (automatic_no_wipe_tower_mode_enabled(print)) {
        // Freeze only the tool sequence here. Density planning may rebuild
        // model fills; every receiver ledger is published against final paths
        // after simplification and ZAA planning have completed below.
        return;
    }
    const bool solid_skeleton_mode = print.has_prime_volume_solid_skeleton();
    const bool layer_filament_wipe_packing_mode = no_wipe_tower_no_purge_mode_enabled(print) ||
        flush_into_skeleton_packing_mode_enabled(print);
    if ((!print.config().multicolor_method.value && !solid_skeleton_mode && !layer_filament_wipe_packing_mode) || print.has_wipe_tower() ||
        (!solid_skeleton_mode && !layer_filament_wipe_packing_mode &&
         !with_tower_skeleton_capability(print.config())))
        return;

    const std::vector<double>& flush_matrix = print.config().flush_volumes_matrix.values;
    const size_t number_of_extruders = print.config().filament_diameter.size();
    const size_t nozzle_count = std::max<size_t>(1, print.config().nozzle_diameter.size());
    const size_t block_size = number_of_extruders * number_of_extruders;
    const bool has_per_nozzle_matrices = flush_matrix.size() == block_size * nozzle_count;
    const bool has_legacy_matrix = flush_matrix.size() == block_size;
    if (number_of_extruders == 0 || (!has_per_nozzle_matrices && !has_legacy_matrix))
        return;
    const float flush_multiplier = float(print.config().flush_multiplier.value);
    auto required_flush_volume = [&](coordf_t print_z, unsigned int old_extruder, unsigned int new_extruder) {
        if (old_extruder >= number_of_extruders || new_extruder >= number_of_extruders)
            return 0.f;
        const size_t target_nozzle = std::min<size_t>(get_physical_nozzle_index(print.config(), new_extruder), nozzle_count - 1);
        const size_t matrix_offset = has_per_nozzle_matrices ? target_nozzle * block_size : 0;
        const float matrix_volume = float(flush_matrix[matrix_offset + old_extruder * number_of_extruders + new_extruder]) * flush_multiplier;
        return std::max(matrix_volume, print.no_tower_thermal_purge_volume(print_z, old_extruder, new_extruder));
    };


    coordf_t first_object_print_z = std::numeric_limits<coordf_t>::max();
    for (const PrintObject* object : print.objects()) {
        for (const Layer* layer : object->layers()) {
            if (layer->has_extrusions()) {
                first_object_print_z = std::min(first_object_print_z, layer->print_z);
                break;
            }
        }
    }
    const bool has_first_object_print_z = first_object_print_z != std::numeric_limits<coordf_t>::max();

    coordf_t second_object_print_z = std::numeric_limits<coordf_t>::max();
    bool has_second_object_print_z = false;
    coordf_t first_skeleton_transition_print_z = std::numeric_limits<coordf_t>::max();
    bool has_first_skeleton_transition_print_z = false;

    if (solid_skeleton_mode && has_first_object_print_z) {
        std::vector<LayerTools>& layer_tools_list = tool_ordering.layer_tools();
        auto first_it = std::find_if(layer_tools_list.begin(), layer_tools_list.end(),
            [&](const LayerTools& lt) { return std::abs(lt.print_z - first_object_print_z) < EPSILON; });
        if (first_it != layer_tools_list.end() && first_it->extruders.size() > 1) {
            auto second_it = std::find_if(std::next(first_it), layer_tools_list.end(),
                [](const LayerTools& lt) { return lt.has_object && !lt.extruders.empty(); });
            if (second_it != layer_tools_list.end()) {
                second_object_print_z = second_it->print_z;
                has_second_object_print_z = true;
                auto third_it = std::find_if(std::next(second_it), layer_tools_list.end(),
                    [](const LayerTools& lt) { return lt.has_object && !lt.extruders.empty(); });
                if (third_it != layer_tools_list.end()) {
                    first_skeleton_transition_print_z = third_it->print_z;
                    has_first_skeleton_transition_print_z = true;
                    std::vector<unsigned int> reordered_third_extruders;
                    reordered_third_extruders.reserve(third_it->extruders.size());
                    for (unsigned int extruder_id : first_it->extruders)
                        if (std::find(third_it->extruders.begin(), third_it->extruders.end(), extruder_id) != third_it->extruders.end())
                            reordered_third_extruders.emplace_back(extruder_id);
                    for (unsigned int extruder_id : third_it->extruders)
                        if (std::find(reordered_third_extruders.begin(), reordered_third_extruders.end(), extruder_id) == reordered_third_extruders.end())
                            reordered_third_extruders.emplace_back(extruder_id);
                    if (!reordered_third_extruders.empty())
                        third_it->extruders = std::move(reordered_third_extruders);
                }
            }
        }
    }

    unsigned int current_solid_skeleton_extruder = (unsigned int)-1;
    bool has_current_solid_skeleton_extruder = false;
    unsigned int previous_layer_last_extruder = (unsigned int)-1;

    for (LayerTools& layer_tools : tool_ordering.layer_tools()) {
        if (layer_tools.extruders.empty())
            continue;

        const bool protected_object_layer =
            solid_skeleton_mode &&
            ((has_first_object_print_z && std::abs(layer_tools.print_z - first_object_print_z) < EPSILON) ||
             (has_second_object_print_z && std::abs(layer_tools.print_z - second_object_print_z) < EPSILON));
        const bool first_layer_protection_transition_layer =
            solid_skeleton_mode && has_first_skeleton_transition_print_z &&
            std::abs(layer_tools.print_z - first_skeleton_transition_print_z) < EPSILON;

        if (protected_object_layer) {
            current_solid_skeleton_extruder = layer_tools.extruders.back();
            has_current_solid_skeleton_extruder = true;
            previous_layer_last_extruder = layer_tools.extruders.back();
            continue;
        }

        if (!solid_skeleton_mode && !layer_filament_wipe_packing_mode && layer_tools.extruders.size() >= 2) {
            float max_layer_purge_volume = 0.f;
            for (size_t purge_idx = 0; purge_idx + 1 < layer_tools.extruders.size(); ++purge_idx) {
                const unsigned int purge_old_extruder = layer_tools.extruders[purge_idx];
                const unsigned int purge_new_extruder = layer_tools.extruders[purge_idx + 1];
                if (purge_old_extruder >= number_of_extruders || purge_new_extruder >= number_of_extruders)
                    continue;
                const float purge_volume = required_flush_volume(layer_tools.print_z, purge_old_extruder, purge_new_extruder);
                max_layer_purge_volume = std::max(max_layer_purge_volume, purge_volume);
            }
            if (max_layer_purge_volume > EPSILON)
                replace_skeletons_for_flush_volume(print, layer_tools.print_z, max_layer_purge_volume);
        }
        if (layer_filament_wipe_packing_mode && previous_layer_last_extruder != (unsigned int)-1) {
            const unsigned int entry_old_extruder = previous_layer_last_extruder;
            const unsigned int entry_new_extruder = layer_tools.extruders.front();
            if (entry_old_extruder != entry_new_extruder &&
                entry_old_extruder < number_of_extruders && entry_new_extruder < number_of_extruders &&
                print.layer_filament_wipe_packing_uses_infill(layer_tools.print_z, entry_old_extruder, entry_new_extruder)) {
                const float purge_volume = required_flush_volume(layer_tools.print_z, entry_old_extruder, entry_new_extruder);
                if (purge_volume > EPSILON)
                    layer_tools.wiping_extrusions().mark_wiping_extrusions(print, entry_old_extruder, entry_new_extruder,
                                                                            purge_volume, purge_volume, true, false, true, true, true);
            }
        }

        if (solid_skeleton_mode && has_current_solid_skeleton_extruder && !first_layer_protection_transition_layer) {
            const unsigned int entry_old_extruder = current_solid_skeleton_extruder;
            const unsigned int entry_new_extruder = layer_tools.extruders.front();
            if (entry_old_extruder != entry_new_extruder &&
                entry_old_extruder < number_of_extruders && entry_new_extruder < number_of_extruders) {
                const float purge_volume = required_flush_volume(layer_tools.print_z, entry_old_extruder, entry_new_extruder);
                if (purge_volume > EPSILON)
                    layer_tools.wiping_extrusions().mark_wiping_extrusions(print, entry_old_extruder, entry_new_extruder,
                                                                            purge_volume, purge_volume, true, false, true, true);
            }
        }

        if (layer_tools.extruders.size() >= 2) {
            for (size_t extruder_idx = 0; extruder_idx + 1 < layer_tools.extruders.size(); ++extruder_idx) {
                const unsigned int old_extruder = layer_tools.extruders[extruder_idx];
                const unsigned int new_extruder = layer_tools.extruders[extruder_idx + 1];
                if (old_extruder >= number_of_extruders || new_extruder >= number_of_extruders)
                    continue;

                if (layer_filament_wipe_packing_mode &&
                    !print.layer_filament_wipe_packing_uses_infill(layer_tools.print_z, old_extruder, new_extruder))
                    continue;

                float purge_volume = solid_skeleton_mode ?
                                         float(print.config().prime_volume.value) :
                                         required_flush_volume(layer_tools.print_z, old_extruder, new_extruder);
                if (purge_volume <= EPSILON)
                    continue;
                layer_tools.wiping_extrusions().mark_wiping_extrusions(print, old_extruder, new_extruder, purge_volume,
                                                                        purge_volume, true, first_layer_protection_transition_layer,
                                                                        layer_filament_wipe_packing_mode, true,
                                                                        layer_filament_wipe_packing_mode);
            }
        }

        layer_tools.wiping_extrusions().ensure_perimeters_infills_order(print);
        previous_layer_last_extruder = layer_tools.extruders.back();
        if (solid_skeleton_mode) {
            current_solid_skeleton_extruder = layer_tools.extruders.back();
            has_current_solid_skeleton_extruder = true;
        }
    }
}
bool lockedzag_skin_depth_needs_actual_replan(const PrintObject& object, const PrintRegionConfig& region_config)
{
    if (object.print() == nullptr)
        return false;

    if (!object.print()->config().enable_prime_tower.value &&
        !object.print()->config().prime_tower_toolchange_at_start.value)
        return false;

    const bool solid_skeleton_mode = object.print()->has_prime_volume_solid_skeleton();
    const bool no_wipe_tower_no_purge_mode = automatic_no_wipe_tower_model_receiving_enabled(*object.print(), object);
    const bool skeleton_packing_mode = flush_into_skeleton_packing_mode_enabled(*object.print());
    if (!solid_skeleton_mode && !no_wipe_tower_no_purge_mode && !skeleton_packing_mode &&
        !with_tower_skeleton_capability(object.print()->config()))
        return false;

    if (no_wipe_tower_no_purge_mode || skeleton_packing_mode)
        return region_config.sparse_infill_density.value > 0;

    return (region_config.sparse_infill_pattern.value == ipLockedZag || solid_skeleton_mode) &&
           (object.config().flush_into_skeleton.value || solid_skeleton_mode);
}
bool print_has_lockedzag_skin_depth_replan_region(const Print& print)
{
    for (const PrintObject* object : print.objects()) {
        for (size_t region_id = 0; region_id < object->num_printing_regions(); ++region_id) {
            const PrintRegionConfig& region_config = object->printing_region(region_id).config();
            if (lockedzag_skin_depth_needs_actual_replan(*object, region_config))
                return true;
        }
    }

    return false;
}

class ZaaPlanningProgressReporter {
public:
    explicit ZaaPlanningProgressReporter(Print &print, size_t total_samples)
        : m_print(print)
        , m_total_samples(total_samples)
    {
        this->publish_raycast_status();
        if (m_total_samples > 0)
            m_ticker = std::thread([this]() { this->ticker_loop(); });
    }

    ~ZaaPlanningProgressReporter()
    {
        this->stop_ticker();
    }

    ZaaPathPlanningProgress callbacks()
    {
        return {
            [this](size_t sample_count) {
                m_completed_samples.fetch_add(sample_count, std::memory_order_relaxed);
            }
        };
    }

    void complete()
    {
        this->stop_ticker();
        const size_t completed = m_completed_samples.load(std::memory_order_relaxed);
        if (completed != m_total_samples) {
            BOOST_LOG_TRIVIAL(warning)
                << "ZAA planning progress sample mismatch: completed=" << completed
                << " total=" << m_total_samples;
        }

        // Keep sample accounting for progress calculation and diagnostics.
        // The UI completion status intentionally omits raw sample counts.
        this->publish_status(80, L("ZAA processing"));
    }

private:
    static constexpr auto kStatusInterval = std::chrono::seconds(5);

    int raycast_percentage(size_t completed) const noexcept
    {
        if (m_total_samples == 0)
            return 75;

        const size_t clamped = std::min(completed, m_total_samples);
        const long double ratio = static_cast<long double>(clamped) /
                                  static_cast<long double>(m_total_samples);
        const int increment = std::min(4, static_cast<int>(ratio * 5.0L));
        return 75 + increment;
    }

    void publish_raycast_status()
    {
        const size_t completed = std::min(
            m_completed_samples.load(std::memory_order_relaxed), m_total_samples);
        // Keep completed samples for percentage calculation and diagnostics.
        // User-facing ray-casting status omits raw sample counts.
        this->publish_status(this->raycast_percentage(completed), L("ZAA ray casting"));
    }

    void publish_status(int percentage, const std::string &message)
    {
        try {
            m_print.set_status(percentage, message);
        } catch (...) {
            BOOST_LOG_TRIVIAL(warning) << "ZAA planning progress status callback failed";
        }
    }

    void ticker_loop()
    {
        std::unique_lock<std::mutex> lock(m_ticker_mutex);
        while (!m_stop_ticker) {
            if (m_ticker_cv.wait_for(lock, kStatusInterval, [this]() { return m_stop_ticker; }))
                break;
            lock.unlock();
            this->publish_raycast_status();
            lock.lock();
        }
    }

    void stop_ticker()
    {
        {
            std::lock_guard<std::mutex> lock(m_ticker_mutex);
            m_stop_ticker = true;
        }
        m_ticker_cv.notify_one();
        if (m_ticker.joinable())
            m_ticker.join();
    }

    Print &m_print;
    const size_t m_total_samples;
    std::atomic<size_t> m_completed_samples{0};
    std::mutex m_ticker_mutex;
    std::condition_variable m_ticker_cv;
    bool m_stop_ticker{false};
    std::thread m_ticker;
};
} // namespace

template class PrintState<PrintStep, psCount>;
template class PrintState<PrintObjectStep, posCount>;

// Forward declarations from Brim.cpp used for auto-brim width estimation.
double configBrimWidthByVolumeGroups(double adhesion, double maxSpeed, const std::vector<ModelVolume*> modelVolumePtrs, const ExPolygons& expolys, double &groupHeight);
double getadhesionCoeff(const PrintObject* printObject);

PrintRegion::PrintRegion(const PrintRegionConfig &config) : PrintRegion(config, config.hash()) {}
PrintRegion::PrintRegion(PrintRegionConfig &&config) : PrintRegion(std::move(config), config.hash()) {}

//BBS
// ORCA: Now this is a parameter
//float Print::min_skirt_length = 0;

Print::Print()
    :Inherited()
{
    m_machine_vender.reset(new creality::MachineVender());
}

Print::~Print()
{
    this->clear();
}

void Print::clear()
{
	std::scoped_lock<std::mutex> lock(this->state_mutex());
    // The following call should stop background processing if it is running.
    this->invalidate_all_steps();
    cancel_gcode_write();
    m_filament_compatibility_cache = {};
    m_gcode_export_uses_execution_plan = false;
    m_model_geometry_cache.reset();
    m_execution_tower_preview.reset();
    m_moved_tower_preview.reset();
    m_outside_bed_tower_preview.reset();
    m_single_diameter_layering_nozzle = 0.;
    m_sequential_tools.clear();
	for (PrintObject *object : m_objects)
		delete object;
	m_objects.clear();
    m_print_regions.clear();
    m_skirt.clear();
    m_skirt_brim_groups.clear();
    m_has_shared_per_object_skirt = false;
    m_brimMap.clear();
    m_supportBrimMap.clear();
    m_brimMapByInstance.clear();
    m_supportBrimMapByInstance.clear();
    m_objectBrimAreasByInstance.clear();
    m_flush_receiver_density_targets.clear();
    m_model.clear_objects();
}

// Called by Print::apply().
// This method only accepts PrintConfig option keys.
bool Print::invalidate_state_by_config_options(const ConfigOptionResolver & /* new_config */, const std::vector<t_config_option_key> &opt_keys)
{
    if (opt_keys.empty())
        return false;

    // Cache the plenty of parameters, which influence the G-code generator only,
    // or they are only notes not influencing the generated G-code.
    static std::unordered_set<std::string> steps_gcode = {
        //BBS
        "additional_cooling_fan_speed",
        "enable_special_area_additional_cooling_fan",
        "cool_cds_fan_start_at_height",
        "cool_special_cds_fan_speed",
        "reduce_crossing_wall",
        "max_travel_detour_distance",
        "printable_area",
        //BBS: add bed_exclude_area
        "bed_exclude_area",
        "thumbnail_size",
        "before_layer_change_gcode",
        "enable_pressure_advance",
        "pressure_advance",
        "enable_overhang_bridge_fan",
        "overhang_fan_speed",
        "overhang_fan_threshold",
        "slow_down_for_layer_cooling",
        "default_acceleration",
        "deretraction_speed",
        "close_fan_the_first_x_layers",
        "machine_end_gcode",
        "printing_by_object_gcode",
        "filament_end_gcode",
        "post_process",
        "extruder_clearance_height_to_rod",
        "extruder_clearance_height_to_lid",
        "extruder_clearance_radius",
        "nozzle_height",
        "extruder_colour",
        "extruder_offset",
        "filament_flow_ratio",
        "reduce_fan_stop_start_freq",
        "cooling_slowdown_logic",
        "cooling_perimeter_transition_distance",
        "fan_cooling_layer_time",
        "full_fan_speed_layer",
        "fan_kickstart",
        "fan_speedup_overhangs",
        "fan_speedup_time",
        "filament_diameter",
        "filament_density",
        "filament_cost",
        "filament_notes",
        "filament_map_mode",
        "filament_volume_map",
        "filament_map_2",
        "outer_wall_acceleration",
        "inner_wall_acceleration",
        "initial_layer_acceleration",
        "top_surface_acceleration",
        "bridge_acceleration",
        "travel_acceleration",
        "sparse_infill_acceleration",
        "internal_solid_infill_acceleration"
        "travel_short_distance_acceleration",
        "travel_short_distance_threshold",
        // BBS
        "cool_plate_temp_initial_layer",
        "eng_plate_temp_initial_layer",
        "hot_plate_temp_initial_layer",
        "textured_plate_temp_initial_layer",
         "customized_plate_temp_initial_layer",
        "gcode_add_line_number",
        "layer_change_gcode",
        "time_lapse_gcode",
        "fan_min_speed",
        "fan_max_speed",
        "printable_height",
        "slow_down_min_speed",
        "max_volumetric_extrusion_rate_slope",
        "max_volumetric_extrusion_rate_slope_segment_length",
        "extrusion_rate_smoothing_external_perimeter_only",
        "reduce_infill_retraction",
        "filename_format",
        "retraction_minimum_travel",
        "retract_before_wipe",
        "retract_when_changing_layer",
        //"retraction_length",
        "retract_length_toolchange",
        "z_hop",
        "travel_slope",
        "retract_lift_above",
        "retract_lift_below", 
        "retract_lift_enforce",
        "retract_restart_extra",
        "retract_restart_extra_toolchange",
        "no_prime_tower_retract_restart_extra",
        //"retraction_speed",
        "use_firmware_retraction",
        "slow_down_layer_time",
        "wait_for_temperature_after_toolchange",
        "wipe_tower_wipe_before_nozzle_change",
        "standby_temperature_delta",
        "preheat_temperature_delta",
        "preheat_time",
        "preheat_steps",
        "machine_start_gcode",
        "filament_start_gcode",
        "change_filament_gcode",
        "time_flush_interval",
        "filament_pre_flush_speed_ratio",
        "time_flush_gcode",
        "wipe",
        // BBS
        "wipe_distance",
        "curr_bed_type",
        "nozzle_volume",
        "nozzle_hrc",
        "required_nozzle_HRC",
        "filament_extruder_compatibility",
        "filament_allowed_nozzle_variants",
        "upward_compatible_machine",
        "is_infill_first",
        // Orca
        "chamber_temperature",
        "thumbnails",
        "thumbnails_format",
        "seam_gap",
        "role_based_wipe_speed",
        "wipe_speed",
        "use_relative_e_distances",
        "machine_load_filament_time",
        "machine_unload_filament_time",
        "machine_tool_change_time",
        "accel_to_decel_enable",
        "accel_to_decel_factor",
        "wipe_on_loops",
        "gcode_comments",
        "gcode_label_objects", 
        "exclude_object",
        "support_material_interface_fan_speed",
        "single_extruder_multi_material_priming",
        "activate_air_filtration",
        "during_print_exhaust_fan_speed",
        "complete_print_exhaust_fan_speed",
        "activate_chamber_temp_control",
        "manual_filament_change",
        "disable_m73",
        "use_firmware_retraction",
        "enable_long_retraction_when_cut",
        "long_retractions_when_cut",
        "retraction_distances_when_cut",
        "filament_long_retractions_when_cut",
        "filament_retraction_distances_when_cut",
        //add cura
         "epoxy_resin_plate_temp",
         "epoxy_resin_plate_temp_initial_layer",
        "acceleration_limit_mess_enable",
        "acceleration_limit_mess",
        "speed_limit_to_height_enable",
        "speed_limit_to_height",
        "material_flow_dependent_temperature",
        "material_flow_temp_graph"
        // creality
        "activate_chamber_layer",
         "filament_can_change",
         "default_flush_multiplier",
        "flush_box_first_clean_length",
        "flush_box_need_clean_length",
        "flush_box_need_clean_length_max",
        "multicolor_method",
		"machine_is_belt",
        "belt_Z_offset"

    };

    static std::unordered_set<std::string> steps_ignore { "texture_mapping_global_settings", "wipe_tower_extra_interlayer_wipe_layers" };

    std::vector<PrintStep> steps;
    std::vector<PrintObjectStep> osteps;
    bool invalidated = false;

    // Receiver capacity is derived from incoming flow and template capabilities,
    // not just geometry. Some of these historically invalidated export alone;
    // rebuilding ToolOrdering also destroys its old pointer-based reservations.
    static const std::unordered_set<std::string> receiver_plan_options = {
        "filament_flow_ratio", "print_flow_ratio", "filament_diameter",
        "change_filament_gcode", "change_extrusion_role_gcode", "manual_filament_change", "exclude_object",
        "nozzle_temperature", "nozzle_temperature_initial_layer",
        "nozzle_temperature_range_low", "nozzle_temperature_range_high",
        "filament_type", "filament_soluble", "filament_is_support", "filament_colour",
        "single_extruder_multi_material", "print_sequence", "timelapse_type", "time_lapse_gcode",
        "before_layer_change_gcode", "layer_change_gcode", "use_firmware_retraction", "machine_start_gcode"
    };
    static const std::unordered_set<std::string> receiver_geometry_options = {
        "filament_type", "filament_soluble", "filament_is_support", "filament_colour",
        "single_extruder_multi_material", "print_sequence", "timelapse_type", "time_lapse_gcode",
        "before_layer_change_gcode", "layer_change_gcode", "use_firmware_retraction", "machine_start_gcode"
    };
    for (const t_config_option_key &opt_key : opt_keys) {
        if (receiver_plan_options.count(opt_key)) {
            steps.emplace_back(psWipeTower);
            if (receiver_geometry_options.count(opt_key)) {
                clear_lockedzag_skin_infill_depths();
                // Bridge-over-infill prepares its angle from group_fills'
                // effective pattern. Mode changes invalidate that dependency,
                // not merely the already generated extrusion paths.
                for (PrintObject* object : m_objects)
                    invalidated |= object->invalidate_step(posPrepareInfill);
            }
        }
        if (opt_key == "filament_colour" &&
            std::any_of(m_objects.begin(), m_objects.end(), [this](const PrintObject *object) {
                return active_texture_mapping_object_zone(*object->model_object(), texture_mapping_manager()) != nullptr;
            })) {
            // A color change changes the target field and inverse palette solve,
            // including V2 geometry. Re-exporting cached paths is insufficient.
            osteps.emplace_back(posSlice);
            continue;
        }
        if (steps_gcode.find(opt_key) != steps_gcode.end()) {
            // These options only affect G-code export or they are just notes without influence on the generated G-code,
            // so there is nothing to invalidate.
            steps.emplace_back(psGCodeExport);
            if (m_config.single_color_time_flush_tower.value &&
                (opt_key == "time_flush_interval" || opt_key == "time_flush_gcode")) {
                steps.emplace_back(psWipeTower);
                steps.emplace_back(psSkirtBrim);
            }
            // Tower extrusion speeds are cached before G-code export.
            if (opt_key == "filament_pre_flush_speed_ratio")
                steps.emplace_back(psWipeTower);
        } else if (steps_ignore.find(opt_key) != steps_ignore.end()) {
            // These steps have no influence on the G-code whatsoever. Just ignore them.
        } else if (
               opt_key == "skirt_type"
            || opt_key == "skirt_loops"
            || opt_key == "skirt_speed"
            || opt_key == "skirt_height"
            || opt_key == "min_skirt_length"
            || opt_key == "draft_shield"
            || opt_key == "skirt_distance"
            || opt_key == "ooze_prevention"
            || opt_key == "wipe_tower_x"
            || opt_key == "wipe_tower_y"
            || opt_key == "wipe_tower_rotation_angle") {
            steps.emplace_back(psSkirtBrim);
        } else if (
               opt_key == "initial_layer_print_height"
            || opt_key == "nozzle_diameter"
            || opt_key == "multi_nozzle_diameter_mode"
            || opt_key == "printer_variant"
            // The logical-to-physical mapping selects the nozzle diameter and
            // layer-height limits used to build each object's SlicingParameters.
            // A mapping change therefore requires a full object re-slice instead
            // of only invalidating G-code export.
            || opt_key == "filament_map"
            || opt_key == "support_filament_nozzle_mapping"
            || opt_key == "filament_shrink" 
            || opt_key == "filament_shrinkage_compensation_z"
            || opt_key == "resolution"
            || opt_key == "precise_z_height"
            || opt_key == "dithering_z_step_size"
            || opt_key == "dithering_local_z_mode"
            || opt_key == "dithering_step_painted_zones_only"
            || opt_key == "mixed_color_layer_height_a"
            || opt_key == "mixed_color_layer_height_b"
            || opt_key == "mixed_filament_gradient_mode"
            || opt_key == "mixed_filament_height_lower_bound"
            || opt_key == "mixed_filament_height_upper_bound"
            || opt_key == "mixed_filament_advanced_dithering"
            || opt_key == "mixed_filament_surface_indentation"
            || opt_key == "mixed_filament_definitions"
            || opt_key == "enable_mixed_color_sublayer"
            || opt_key == "mixed_color_min_sublayer_height"
            || opt_key == "texture_mapping_definitions"
            || opt_key == "texture_mapping_global_strength"
            || opt_key == "texture_mapping_max_outer_wall_width"
            || opt_key == "texture_mapping_min_outer_wall_width"
            // texture_mapping_global_settings is preview-only and does not invalidate slicing.
            // Spiral Vase forces different kind of slicing than the normal model:
            // In Spiral Vase mode, holes are closed and only the largest area contour is kept at each layer.
            // Therefore toggling the Spiral Vase on / off requires complete reslicing.
            || opt_key == "spiral_mode"
            || opt_key == "ignore_inner_color") {
            osteps.emplace_back(posSlice);
        } else if (
               opt_key == "print_sequence"
            || opt_key == "filament_type"
            || opt_key == "chamber_temperature"
            || opt_key == "nozzle_temperature_initial_layer"
            || opt_key == "filament_minimal_purge_on_wipe_tower"
            || opt_key == "filament_pre_flush_tower_time"
            || opt_key == "filament_pre_flush_tower_volume"
            || opt_key == "filament_pre_flush_volume"
            || opt_key == "filament_max_volumetric_speed"
            || opt_key == "filament_loading_speed"
            || opt_key == "filament_loading_speed_start"
            || opt_key == "filament_unloading_speed"
            || opt_key == "filament_unloading_speed_start"
            || opt_key == "filament_toolchange_delay"
            || opt_key == "filament_cooling_moves"
            || opt_key == "filament_stamping_loading_speed"
            || opt_key == "filament_stamping_distance"
            || opt_key == "filament_cooling_initial_speed"
            || opt_key == "filament_cooling_final_speed"
            || opt_key == "filament_ramming_parameters"
            || opt_key == "filament_multitool_ramming"
            || opt_key == "filament_multitool_ramming_volume"
            || opt_key == "filament_multitool_ramming_flow"
            || opt_key == "filament_max_volumetric_speed"
            || opt_key == "filament_colour"
            || opt_key == "default_filament_colour"
            || opt_key == "gcode_flavor"
            || opt_key == "single_extruder_multi_material"
            || opt_key == "nozzle_temperature"
            || opt_key == "cool_plate_temp"
            || opt_key == "eng_plate_temp"
            || opt_key == "hot_plate_temp"
            || opt_key == "textured_plate_temp"
            || opt_key == "epoxy_resin_plate_temp"
            || opt_key == "customized_plate_temp"
            || opt_key == "enable_prime_tower"
            || opt_key == "prime_tower_enable_framework"
            || opt_key == "prime_tower_width"
            || opt_key == "prime_tower_brim_width"
            || opt_key == "first_layer_print_sequence"
            || opt_key == "other_layers_print_sequence"
            || opt_key == "other_layers_print_sequence_nums"
            || opt_key == "first_layer_sequence_choice"
            || opt_key == "other_layers_sequence_choice"
            || opt_key == "wipe_tower_bridging"
            || std::find(std::begin(wipe_tower_bridge_span_keys), std::end(wipe_tower_bridge_span_keys), opt_key)
                != std::end(wipe_tower_bridge_span_keys)
            || opt_key == "wipe_tower_extra_flow" 
            || opt_key == "filament_adhesiveness_category"
            || opt_key == "wipe_tower_no_sparse_layers"
            || opt_key == "single_color_time_flush_tower"
            || opt_key == "flush_volumes_matrix"
            || opt_key == "flush_multiplier"
            || opt_key == "prime_volume"
            || opt_key == "filament_ids"
            || opt_key == "bottom_fill_flush_layers"
            || opt_key == "top_fill_flush_layers"
            || opt_key == "skeleton_flush_slowdown_speed"
            || opt_key == "flush_into_solid_skeleton"
            || opt_key == "flush_into_infill"
            || opt_key == "flush_into_support"
            || opt_key == "flush_into_skeleton"
            || opt_key == "initial_layer_infill_speed"
            || opt_key == "travel_speed"
            || opt_key == "travel_speed_z"
            || opt_key == "initial_layer_speed"
            || opt_key == "initial_layer_travel_speed"
            || opt_key == "slow_down_layers" 
            || opt_key == "idle_temperature"
            || opt_key == "wipe_tower_cone_angle"
            || opt_key == "wipe_tower_extra_spacing"
            || opt_key == "prime_tower_start_ironing"
            || opt_key == "prime_tower_start_offset"
            || opt_key == "prime_tower_toolchange_at_start"
            || opt_key == "prime_tower_enhance_type"
            || opt_key == "prime_tower_corner_rib_length"
            || opt_key == "prime_tower_fillet_wall"
            || opt_key == "wipe_tower_max_purge_speed"
            || opt_key == "wipe_tower_filament"
            || opt_key == "wiping_volumes_extruders"
            || opt_key == "enable_filament_ramming"
            || opt_key == "purge_in_prime_tower"
            || opt_key == "z_offset"
            || opt_key == "support_multi_bed_types" 
            || opt_key == "retraction_length"
            || opt_key == "retraction_speed"
            || opt_key == "initial_layer_travel_acceleration"
            ) {
            if (has_nozzle_type_parameters(m_config) &&
                multi_nozzle_diameter_mode_enabled(m_config) &&
                (opt_key == "enable_prime_tower" || opt_key == "wipe_tower_no_sparse_layers"))
                osteps.emplace_back(posPrepareInfill);
            if (opt_key == "enable_prime_tower" || opt_key == "prime_tower_toolchange_at_start" ||
                opt_key == "flush_into_solid_skeleton" || opt_key == "prime_volume" ||
                opt_key == "flush_into_infill" || opt_key == "flush_into_skeleton" ||
                opt_key == "flush_into_support" || opt_key == "flush_volumes_matrix" ||
                opt_key == "flush_multiplier" || opt_key == "filament_minimal_purge_on_wipe_tower") {
                // Preparation samples lower infill before psWipeTower runs.
                // Remove previous planning hints before that native rebuild.
                this->clear_lockedzag_skin_infill_depths();
                for (PrintObject* object : m_objects) {
                    // Changing the no-tower generation mode also changes the
                    // lower infill sampled while preparing internal bridges.
                    invalidated |= object->invalidate_step(posPrepareInfill);
                }
                for (PrintObject* object : m_objects)
                    invalidated |= object->invalidate_step(posInfill);
            }
            steps.emplace_back(psWipeTower);
            steps.emplace_back(psSkirtBrim);
        } else if (opt_key == "transmittance_matrix") {
            // Non-concentric automatic regions still use optical geometry.
            // Keep this invalidation conservative for mixed-pattern objects;
            // the shared protection policy leaves concentric UI bands intact.
            // Clear prior density hints before bridge preparation samples
            // lower infill, independently of legacy flush permissions.
            this->clear_lockedzag_skin_infill_depths();
            bool affects_skeleton_flush = false;
            for (PrintObject *object : m_objects) {
                if (!automatic_no_wipe_tower_mode_enabled(*this) &&
                    !object->config().flush_into_skeleton.value && !this->has_prime_volume_solid_skeleton())
                    continue;
                object->invalidate_step(posPrepareInfill);
                affects_skeleton_flush = true;
            }
            if (affects_skeleton_flush) {
                steps.emplace_back(psWipeTower);
                steps.emplace_back(psSkirtBrim);
                invalidated = true;
            }
        } else if (opt_key == "filament_soluble"
                || opt_key == "filament_is_support"
                || opt_key == "independent_support_layer_height") {
            steps.emplace_back(psWipeTower);
            // Soluble support interface / non-soluble base interface produces non-soluble interface layers below soluble interface layers.
            // Thus switching between soluble / non-soluble interface layer material may require recalculation of supports.
            //FIXME Killing supports on any change of "filament_soluble" is rough. We should check for each object whether that is necessary.
            osteps.emplace_back(posSupportMaterial);
            osteps.emplace_back(posSimplifySupportPath);
        } else if (
               opt_key == "initial_layer_line_width"
            || opt_key == "min_layer_height"
            || opt_key == "max_layer_height"
            //|| opt_key == "resolution"
            //BBS: when enable arc fitting, we must re-generate perimeter
            || opt_key == "enable_arc_fitting"
            || opt_key == "print_order"
            || opt_key == "wall_sequence"
            || opt_key == "z_direction_outwall_speed_continuous"
            || opt_key == "embedding_wall_into_infill") {
            osteps.emplace_back(posPerimeters);
            osteps.emplace_back(posEstimateCurledExtrusions);
            osteps.emplace_back(posInfill);
            osteps.emplace_back(posSupportMaterial);
			osteps.emplace_back(posSimplifyPath);
            osteps.emplace_back(posSimplifyInfill);
            osteps.emplace_back(posSimplifySupportPath);
            steps.emplace_back(psSkirtBrim);
        } 
        else if (opt_key == "automatic_extrusion_widths") {
            osteps.emplace_back(posPerimeters);
        } 
        else if (opt_key == "z_hop_types") {
            osteps.emplace_back(posDetectOverhangsForLift);
        } else {
            // for legacy, if we can't handle this option let's invalidate all steps
            //FIXME invalidate all steps of all objects as well?
            invalidated |= this->invalidate_all_steps();
            // Continue with the other opt_keys to possibly invalidate any object specific steps.
        }
    }

    sort_remove_duplicates(steps);
    for (PrintStep step : steps)
        invalidated |= this->invalidate_step(step);
    sort_remove_duplicates(osteps);
    for (PrintObjectStep ostep : osteps)
        for (PrintObject *object : m_objects)
            invalidated |= object->invalidate_step(ostep);

    return invalidated;
}

void Print::set_calib_params(const Calib_Params& params) {
    m_calib_params = params;
    m_calib_params.mode = params.mode;
}

bool Print::invalidate_step(PrintStep step)
{
	bool invalidated = Inherited::invalidate_step(step);
    // Propagate to dependent steps.
    if (step != psGCodeExport)
        invalidated |= Inherited::invalidate_step(psGCodeExport);
    return invalidated;
}

// returns true if an object step is done on all objects
// and there's at least one object
bool Print::is_step_done(PrintObjectStep step) const
{
    if (m_objects.empty())
        return false;
    std::scoped_lock<std::mutex> lock(this->state_mutex());
    for (const PrintObject *object : m_objects)
        if (! object->is_step_done_unguarded(step))
            return false;
    return true;
}

void Print::collect_object_runtime_extruders(const PrintObject& object, std::vector<unsigned int>& runtime_extruders) const
{
    for (const PrintRegion &region : object.all_regions())
        region.collect_object_printing_extruders(*this, runtime_extruders);
    const ModelObject *model_object = object.model_object();
    if (active_texture_mapping_object_zone(*model_object, texture_mapping_manager()) != nullptr)
        return; // Raw extruder/paint IDs on bound objects are target colors.
    for (const ModelVolume *volume : model_object->volumes) {
        for (const int runtime_id_1based : volume->get_extruders()) {
            assert(runtime_id_1based > 0);
            if (runtime_id_1based > 0)
                runtime_extruders.emplace_back(unsigned(runtime_id_1based - 1));
        }
    }
    for (const auto &layer_range : model_object->layer_config_ranges) {
        if (layer_range.second.has("extruder")) {
            const int runtime_id_1based = layer_range.second.option("extruder")->getInt();
            if (runtime_id_1based > 0)
                runtime_extruders.emplace_back(unsigned(runtime_id_1based - 1));
        }
    }
}

std::vector<unsigned int> Print::object_runtime_extruders() const
{
    std::vector<unsigned int> runtime_extruders;
    runtime_extruders.reserve(m_print_regions.size() * m_objects.size() * 3);
    for (const PrintObject *object : m_objects)
        collect_object_runtime_extruders(*object, runtime_extruders);
    sort_remove_duplicates(runtime_extruders);
    return runtime_extruders;
}

void Print::release_previous_slice_memory()
{
    // Slicing thread only. Shared-object aliases must already be detached
    // (clear_shared_object), otherwise owner clear_* would leave dangling pointers.
    // Do not call this when Print::finished() is still true: process() is not entered
    // in that path and old results must be reused.
    // Wipe tower / Print-level skirt & brim are not cleared here: the UI canvas
    // reads wipe_tower_data() without a lock while the worker runs.
    const bool skirt_brim_stale = !this->is_step_done(psSkirtBrim);
    for (PrintObject *obj : m_objects) {
        // Support layers may reference object layers; free support first.
        if (!obj->is_step_done(posSupportMaterial)) {
            obj->clear_support_layers();
            // Collision / avoidance cache is kept after the first slice until the
            // next tree-support run; drop it as soon as support will be rebuilt.
            obj->clear_tree_support_preview_cache();
        }
        // Only drop lslices (and the Layer objects that own perimeters / infill)
        // when slice geometry will be rebuilt. Wall-loop or infill-density changes
        // keep posSlice done ??? keep those layers.
        if (!obj->is_step_done(posSlice)) {
            obj->clear_layers();
            obj->firstLayerObjSliceByVolume = {};
            obj->firstLayerObjSliceByGroups = {};
        }
        // Adaptive octrees / lightning graphs are rebuilt in prepare_infill and
        // otherwise survive until that assignment. Free them even when posSlice
        // is still done (e.g. infill density change).
        if (!obj->is_step_done(posPrepareInfill)) {
            obj->m_adaptive_fill_octrees.first.reset();
            obj->m_adaptive_fill_octrees.second.reset();
            obj->m_lightning_generator.reset();
        }
        if (!obj->is_step_done(posDetectOverhangsForLift))
            obj->clear_overhangs_for_lift();
        // Layers are kept, but extrusion paths for steps that will rerun can go now.
        const bool perimeters_stale = !obj->is_step_done(posPerimeters);
        const bool infill_stale     = !obj->is_step_done(posInfill);
        if (perimeters_stale || infill_stale) {
            for (Layer *layer : obj->m_layers) {
                for (LayerRegion *region : layer->regions()) {
                    if (perimeters_stale) {
                        region->perimeters.clear();
                        region->thin_fills.clear();
                    }
                    if (infill_stale)
                        region->fills.clear();
                }
            }
        }
        if (skirt_brim_stale)
            obj->m_skirt.clear();
    }
}

// Complete logical runtime references used by validation and filament mapping.
std::vector<unsigned int> Print::object_used_extruders() const
{
    std::vector<unsigned int> runtime_extruders = this->object_runtime_extruders();

    const int structured_tool_limit =
        int(m_mixed_filament_mgr.total_filaments(m_config.filament_diameter.size()));
    const auto plate_gcodes = m_model.plates_custom_gcodes.find(m_model.curr_plate_index);
    if (plate_gcodes != m_model.plates_custom_gcodes.end()) {
        for (const CustomGCode::Item &item : plate_gcodes->second.gcodes) {
            if (item.type == CustomGCode::Type::ToolChange && item.extruder > 0 &&
                item.extruder <= structured_tool_limit)
                runtime_extruders.emplace_back(unsigned(item.extruder - 1));
        }
    }

    // Support roles are legal runtime assignment locations for the established
    // FullSpectrum path. Texture IDs are retained here so Gate 1 can reject
    // that forbidden location before ToolOrdering.
    for (const PrintObject *object : m_objects) {
        if (!object->has_support_material())
            continue;
        if (object->config().support_filament.value > 0)
            runtime_extruders.emplace_back(
                unsigned(object->config().support_filament.value - 1));
        if (object->config().support_interface_filament.value > 0)
            runtime_extruders.emplace_back(
                unsigned(object->config().support_interface_filament.value - 1));
    }

    sort_remove_duplicates(runtime_extruders);
    return runtime_extruders;
}

bool Print::uses_gradient_mixed_filament() const
{
    if (m_mixed_filament_mgr.enabled_count() == 0)
        return false;

    const size_t num_physical = m_config.filament_diameter.size();
    for (unsigned int extruder : object_used_extruders()) {
        const MixedFilament* mixed = m_mixed_filament_mgr.mixed_filament_from_id(extruder + 1, num_physical);
        if (mixed != nullptr && mixed->enabled && !mixed->deleted && mixed->gradient_enabled)
            return true;
    }
    return false;
}

static std::vector<bool> nozzle_layer_height_compatibility(const PrintConfig &config, double layer_height, bool hard_limits = false, bool direct_layering = false)
{
    std::vector<bool> compatible(config.nozzle_diameter.size(), false);
    const bool auto_limits = multi_nozzle_diameter_mode_enabled(config);
    const double subdivision = layer_grid_subdivision(config);
    const double initial_height = config.initial_layer_print_height.value / subdivision;
    layer_height /= subdivision;
    for (size_t nozzle = 0; nozzle < compatible.size(); ++nozzle) {
        const int band = direct_layering ? nozzle_layer_band_size(config, config.nozzle_diameter.get_at(nozzle), layer_height) : 1;
        compatible[nozzle] = hard_limits
            ? nozzle_supports_layer_heights(config.nozzle_diameter.get_at(nozzle), layer_height * band, initial_height * band)
            : is_nozzle_compatible_with_layer_heights(
            config.nozzle_diameter.get_at(nozzle),
            auto_limits ? multi_nozzle_min_layer_height(config.nozzle_diameter.get_at(nozzle), config.min_layer_height.get_at(nozzle)) : config.min_layer_height.get_at(nozzle),
            auto_limits ? multi_nozzle_max_layer_height(config.nozzle_diameter.get_at(nozzle), config.max_layer_height.get_at(nozzle)) : config.max_layer_height.get_at(nozzle),
            layer_height * band,
            initial_height * band);
    }
    return compatible;
}

// Mapping and nozzle validation use the active FullSpectrum components (zero
// weights are excluded), while Texture zones contribute their physical palette.
// Keep this separate from the conservative union used to size path/tool storage.
static ExpandedFilamentUsage expand_print_filament_usage(
    const Print &print, const std::vector<unsigned int> &runtime_ids_1based)
{
    const size_t num_physical = print.config().filament_diameter.size();
    std::vector<unsigned int> mixed_or_physical_ids;
    std::vector<unsigned int> texture_ids;
    for (const unsigned int runtime_id : runtime_ids_1based) {
        if (print.texture_mapping_manager().zone_from_runtime_id(runtime_id) != nullptr)
            texture_ids.emplace_back(runtime_id);
        else
            mixed_or_physical_ids.emplace_back(runtime_id);
    }

    ExpandedFilamentUsage usage = print.mixed_filament_manager().expand_filament_usage(
        mixed_or_physical_ids, num_physical);
    const PhysicalFilamentCandidateResolution texture_usage = resolve_runtime_filament_candidates(
        texture_ids, num_physical, print.mixed_filament_manager(), print.texture_mapping_manager());
    append(usage.physical_filament_ids, texture_usage.physical_ids_1based);
    append(usage.invalid_filament_ids, texture_usage.unresolved_runtime_ids_1based);
    sort_remove_duplicates(usage.physical_filament_ids);
    sort_remove_duplicates(usage.invalid_filament_ids);
    return usage;
}

// Validate the same grid heights used for slicing. The resolved profile already accounts for
// the fixed first layer, clipped ranges and any saved curve that overrides the range heights.
static std::string layer_range_height_error(const PrintObject &object, const std::vector<coordf_t> &profile)
{
    if (object.model_object()->layer_config_ranges.empty() || !is_multi_diameter_execution_candidate(object.print()->config()))
        return {};

    const double base = primary_nozzle_diameter(object.print()->full_print_config());
    const double limit = object.slicing_parameters().to_layer_height(base + EPSILON);
    for (size_t i = 1; i < profile.size(); i += 2)
        if (!std::isfinite(profile[i]) || profile[i] <= EPSILON || profile[i] > limit)
            return Slic3r::format(_u8L("Object \"%1%\" has an invalid layer height at Z = %2% mm. Set a positive layer height no greater than %3% mm in the height range modifier."),
                                  object.model_object()->name, profile[i - 1], base);
    return {};
}

Print::SequentialTools Print::resolve_sequential_tools() const
{
    SequentialTools result;
    if (!uses_per_object_sequential_layering())
        return result;
    for (const PrintObject *object : m_objects) {
        std::vector<unsigned int> tools;
        collect_object_runtime_extruders(*object, tools);
        sort_remove_duplicates(tools);
        auto &tool = result[object->id()];
        if (tools.size() == 1 && tools.front() < m_config.filament_diameter.size())
            tool = {tools.front() + 1, get_physical_nozzle_index(m_config, tools.front()) + 1};
    }
    return result;
}

unsigned int Print::sequential_filament(const PrintObject &object) const
{
    const auto it = m_sequential_tools.find(object.id());
    return it == m_sequential_tools.end() ? 0 : it->second.first;
}

static StringObjectException sequential_filament_error(const PrintObject *object)
{
    return {Slic3r::format(_u8L("Multi-diameter printing by object requires one physical filament per object. Assign a single filament to \"%1%\" or switch to By layer."),
                            object->model_object()->name), object, "print_sequence", STRING_EXCEPT_PROCESS_PARAMETER_MUTEX};
}

static StringObjectException validate_sequential_tools(const Print &print)
{
    for (const PrintObject *object : print.objects()) {
        const unsigned int filament = print.sequential_filament(*object);
        if (filament == 0)
            return sequential_filament_error(object);
        const auto different = [filament](int id) { return id > 0 && unsigned(id) != filament; };
        if (object->has_support_material() && (different(object->config().support_filament.value) ||
                                               different(object->config().support_interface_filament.value)))
            return {Slic3r::format(_u8L("Use the same filament for \"%1%\", its supports and support interfaces, or switch to By layer."),
                                    object->model_object()->name), object, "support_filament", STRING_EXCEPT_PROCESS_PARAMETER_MUTEX};
        if (object->belt() || object->config().flush_into_skeleton.value)
            return {L("Multi-diameter printing by object does not support belt printing or flushing into the object skeleton."),
                    object, "print_sequence", STRING_EXCEPT_PROCESS_PARAMETER_MUTEX};
    }
    for (const auto &item : print.model().get_curr_plate_custom_gcodes().gcodes)
        if (item.type == CustomGCode::ToolChange || item.type == CustomGCode::ColorChange)
            return {L("Remove layer-based filament changes before using multi-diameter printing by object."),
                    nullptr, "print_sequence", STRING_EXCEPT_PROCESS_PARAMETER_MUTEX};
    return {};
}

static StringObjectException validate_spiral_vase(const Print &print)
{
    if (print.num_object_instances() > 1 && print.config().print_sequence != PrintSequence::ByObject)
        return {L("Please select \"By object\" print sequence to print multiple objects in spiral vase mode."),
                nullptr, "spiral_mode", STRING_EXCEPT_SPIRAL_MODE_REQUIRES_BY_OBJECT};

    const auto multi_material_error = [](const PrintObject *object) -> StringObjectException {
        return {L("The spiral vase mode does not work when an object contains more than one materials."),
                object, "spiral_mode", STRING_EXCEPT_SPIRAL_MODE_MULTI_MATERIAL_UNSUPPORTED};
    };
    if (!print.uses_per_object_vase_layering()) {
        if (!print.objects().empty() && print.objects().front()->all_regions().size() > 1)
            return multi_material_error(print.objects().front());
        return {};
    }

    for (const PrintObject *object : print.objects()) {
        // Check roles as well as volume/paint/range assignments. A different bottom
        // filament would require a tool change even with one region and one wall.
        std::vector<unsigned int> tools;
        print.collect_object_runtime_extruders(*object, tools);
        sort_remove_duplicates(tools);
        if (tools.size() != 1 || tools.front() >= print.config().filament_diameter.size())
            return multi_material_error(object);
        if (object->num_printing_regions() != 1 || object->shared_regions()->layer_ranges.size() != 1 ||
            object->has_support_material() || object->belt() || object->config().flush_into_skeleton.value)
            return {L("Multi-diameter spiral vase requires one print region per object, without supports, raft or flushing into the object."),
                    object, "spiral_mode", STRING_EXCEPT_PROCESS_PARAMETER_MUTEX};
        const PrintRegionConfig &region = object->printing_region(0).config();
        if (region.wall_loops.value != 1 || region.alternate_extra_wall.value ||
            region.top_shell_layers.value != 0 || region.sparse_infill_density.value != 0.)
            return {L("Spiral vase requires one wall, no extra walls, no top shell layers and zero sparse infill."),
                    object, "spiral_mode", STRING_EXCEPT_PROCESS_PARAMETER_MUTEX};
    }
    for (const auto &item : print.model().get_curr_plate_custom_gcodes().gcodes)
        if (item.type == CustomGCode::ToolChange || item.type == CustomGCode::ColorChange)
            return {L("Remove layer-based filament changes before printing in spiral vase mode."),
                    nullptr, "spiral_mode", STRING_EXCEPT_PROCESS_PARAMETER_MUTEX};
    return {};
}

Print::FilamentMappingState Print::resolve_filament_mapping(bool before_slicing)
{
    // Direct slicing callers may skip preflight.
    if (uses_per_object_layering()) {
        const auto error = uses_per_object_vase_layering() ? validate_spiral_vase(*this) : validate_sequential_tools(*this);
        if (!error.string.empty())
            throw SlicingError(error.string);
    }

    FilamentMappingState previous {
        m_config.filament_map.values,
        m_config.filament_map_2.values,
        m_config.filament_volume_map.values,
        m_full_print_config.option<ConfigOptionInts>("filament_map", true)->values,
        m_full_print_config.option<ConfigOptionInts>("filament_map_2", true)->values,
        m_full_print_config.option<ConfigOptionInts>("filament_volume_map", true)->values,
        m_full_print_config.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode", true)->value
    };

    previous.retraction_config.apply_only(m_config, print_config_def.extruder_retract_keys());

    ScopeGuard restore_on_error([this, &previous]() {
        this->restore_filament_mapping(std::move(previous));
    });

    FilamentMapAutoInput input;
    const std::vector<unsigned int> logical_extruders = this->object_used_extruders();

    auto copy_string_option = [this](const char* key) {
        const ConfigOptionStrings* option = m_full_print_config.option<ConfigOptionStrings>(key, false);
        return option != nullptr ? option->values : std::vector<std::string>();
    };
    input.filament_presets = copy_string_option("filament_settings_id");
    input.filament_types   = copy_string_option("filament_type");
    input.filament_colours = copy_string_option("filament_colour");

    const size_t num_physical = m_config.filament_diameter.size();
    std::vector<unsigned int> logical_filament_ids;
    logical_filament_ids.reserve(logical_extruders.size());
    for (const unsigned int extruder : logical_extruders)
        logical_filament_ids.emplace_back(extruder + 1);

    const ExpandedFilamentUsage plate_usage =
        expand_print_filament_usage(*this, logical_filament_ids);
    if (!plate_usage.valid())
        throw Slic3r::SlicingError(L("Unable to resolve a mixed filament used by the current plate."));

    if (is_multi_diameter_execution_candidate(m_config) &&
        std::any_of(logical_filament_ids.begin(), logical_filament_ids.end(),
                    [num_physical](unsigned int id) { return id > num_physical; }))
        throw SlicingError(L("Mixed filaments and texture mapping are not supported in multi-diameter mode. Use physical filaments or switch to single-diameter mode."));

    input.used_filaments.reserve(plate_usage.physical_filament_ids.size());
    for (const unsigned int filament_id : plate_usage.physical_filament_ids)
        input.used_filaments.emplace_back(filament_id - 1);
    input.filament_count = num_physical;

    input.nozzle_count = m_config.nozzle_diameter.size();
    const bool direct_layering = m_single_diameter_layering_nozzle > EPSILON || uses_per_object_layering();
    input.nozzle_compatibility = nozzle_layer_height_compatibility(m_config, m_default_object_config.layer_height.value, true, direct_layering);
    input.nozzle_recommendation = nozzle_layer_height_compatibility(m_config, m_default_object_config.layer_height.value, false, direct_layering);

    const auto *configured_map_option =
        m_full_print_config.option<ConfigOptionInts>("filament_map", false);
    const std::vector<int> configured_physical_map = configured_map_option == nullptr
        ? std::vector<int>() : configured_map_option->values;

    const auto validate_mixed_nozzle_diameters = [this, &input, &plate_usage](const std::vector<int> &filament_map) {
        if (!plate_usage.has_mixed_filament)
            return;

        bool has_diameter = false;
        double first_diameter = 0.0;
        for (const unsigned int physical_filament_id : plate_usage.physical_filament_ids) {
            const size_t filament = size_t(physical_filament_id - 1);
            if (filament >= filament_map.size())
                throw Slic3r::SlicingError(L("Filament nozzle mapping is incomplete."));
            const int mapped_nozzle = filament_map[filament];
            if (mapped_nozzle < 1 || size_t(mapped_nozzle) > input.nozzle_count)
                throw Slic3r::SlicingError(L("Filament nozzle mapping points to an unavailable nozzle."));

            const double diameter = m_config.nozzle_diameter.get_at(size_t(mapped_nozzle - 1));
            if (!has_diameter) {
                first_diameter = diameter;
                has_diameter = true;
            } else if (std::abs(diameter - first_diameter) > EPSILON) {
                throw Slic3r::SlicingError(L(
                    "The current plate uses mixed filaments with different nozzle diameters, which is not supported for slicing. "
                    "Map all filaments on this plate to nozzles of the same diameter and try again."));
            }
        }
    };

    // A complete manual map already represents the user's final choice. Check
    // the mixed-nozzle rule before the generic layer-height validation so the
    // user sees the direct cause first.
    if (m_config.filament_map_mode.value == fmmManual &&
        validate_complete_filament_map(configured_physical_map, num_physical, input.nozzle_count).empty())
        validate_mixed_nozzle_diameters(configured_physical_map);

    // AutoForSaving describes how the project map was prepared; it must not
    // cause the slicing backend to replace an already prepared map.
    const FilamentMapMode resolution_mode =
        m_config.support_filament_nozzle_mapping.value &&
        m_config.filament_map_mode.value == fmmAutoForSaving
            ? fmmManual : m_config.filament_map_mode.value;
    std::string error;
    const std::vector<int> physical_effective_map = resolve_effective_filament_map(
        resolution_mode, configured_physical_map, input, &error);
    if (!error.empty())
        throw Slic3r::SlicingError(error);

    // Selected filament values may move between physical nozzles only when
    // their drive type and diameter/flow specification remain identical.
    const auto *catalog = m_full_print_config.option<ConfigOptionFloats>("nozzle_variant_diameters");
    if (has_nozzle_type_parameters(m_full_print_config)) {
        DynamicPrintConfig mapped_runtime = m_full_print_config;
        mapped_runtime.set_key_value("filament_map", new ConfigOptionInts(physical_effective_map));
        std::vector<unsigned int> used_filaments;
        for (unsigned int filament : input.used_filaments)
            used_filaments.push_back(filament + 1);
        try {
            validate_nozzle_type_runtime_config(mapped_runtime, used_filaments);
        } catch (const ConfigurationError& error) {
            throw SlicingError(error.what());
        }
    } else if (catalog != nullptr && !catalog->empty()) {
        const auto *parameter_variants = m_full_print_config.option<ConfigOptionStrings>("filament_extruder_variant");
        const auto *parameter_specs = m_full_print_config.option<ConfigOptionInts>("filament_nozzle_variant");
        const auto *types = dynamic_cast<const ConfigOptionVector<int> *>(m_full_print_config.option("extruder_type"));
        const auto *flows = dynamic_cast<const ConfigOptionVector<int> *>(m_full_print_config.option("nozzle_volume_type"));
        if (parameter_variants == nullptr || parameter_specs == nullptr ||
            parameter_variants->size() != num_physical || parameter_specs->size() != num_physical)
            throw SlicingError(_u8L("Filament nozzle parameter identities do not match the filament count."));
        for (unsigned int filament : input.used_filaments) {
            if (filament >= physical_effective_map.size() || physical_effective_map[filament] < 1)
                throw SlicingError(_u8L("Filament nozzle mapping is incomplete."));
            const size_t nozzle = size_t(physical_effective_map[filament] - 1);
            const ExtruderType type = types == nullptr || types->empty() ? etDirectDrive : ExtruderType(types->get_at(nozzle));
            const NozzleVolumeType flow = flows == nullptr || flows->empty() ? nvtStandard : NozzleVolumeType(flows->get_at(nozzle));
            const int specification = filament_nozzle_variant_index_for_spec(
                m_full_print_config, m_config.nozzle_diameter.get_at(nozzle), flow);
            const std::string variant = get_extruder_variant_string(type, flow);
            if (specification < 0 || parameter_specs->values[filament] != specification ||
                parameter_variants->values[filament] != variant)
                throw SlicingError(_u8L("Filament nozzle parameters do not match the final assignment. Confirm the filament grouping again."));
        }
    }
    validate_mixed_nozzle_diameters(physical_effective_map);
    this->ensure_filament_nozzle_compatibility(physical_effective_map, false);

    std::vector<int> runtime_effective_map = physical_effective_map;
    for (const unsigned int filament_id : logical_filament_ids) {
        if (filament_id <= num_physical)
            continue;

        const ExpandedFilamentUsage mixed_usage =
            expand_print_filament_usage(*this, {filament_id});
        if (!mixed_usage.valid() || mixed_usage.physical_filament_ids.empty())
            throw Slic3r::SlicingError(L("Unable to resolve a mixed filament used by the current plate."));

        const TextureMappingZone *texture_zone =
            m_texture_mapping_mgr.zone_from_runtime_id(filament_id);
        const unsigned int representative_filament = texture_zone != nullptr ?
            texture_zone->component_ids.front() : mixed_usage.physical_filament_ids.front();
        const size_t representative = size_t(representative_filament - 1);
        if (representative >= physical_effective_map.size())
            throw Slic3r::SlicingError(L("Filament nozzle mapping is incomplete."));
        const int mapped_nozzle = physical_effective_map[representative];
        if (mapped_nozzle < 1 || size_t(mapped_nozzle) > input.nozzle_count)
            throw Slic3r::SlicingError(L("Filament nozzle mapping points to an unavailable nozzle."));

        runtime_effective_map.resize(std::max(runtime_effective_map.size(), size_t(filament_id)), 0);
        runtime_effective_map[filament_id - 1] = mapped_nozzle;
    }

    // SlicingParameters are initially materialized while applying the project
    // config, before this plate's final mapping is resolved. Install the
    // runtime proxy first and refresh them so mixed-filament geometry never
    // falls back to a same-numbered (or first) physical nozzle.
    m_config.filament_map.values = runtime_effective_map;
    std::string layering_reason;
    const double single_nozzle = this->resolve_single_diameter_layering_nozzle(&layering_reason);
    auto sequential_tools = resolve_sequential_tools();
    if (std::abs(single_nozzle - m_single_diameter_layering_nozzle) > EPSILON || sequential_tools != m_sequential_tools) {
        if (!before_slicing)
            throw SlicingError("Nozzle layering changed after slicing. Slice the plate again before exporting.");
        // The slicing worker owns this task. Invalidate without invoking its UI
        // cancellation callback, and rebuild all objects on the final map's stack.
        std::lock_guard<std::mutex> lock(this->state_mutex());
        for (PrintObject *object : m_objects) {
            object->invalidate_all_steps_without_cancel();
            object->reset_zaa_slice_state();
            object->m_slicing_params.valid = false;
        }
        for (int step = 0; step < psCount; ++step)
            this->invalidate_step_without_cancel(PrintStep(step));
        m_single_diameter_layering_nozzle = single_nozzle;
        m_sequential_tools = std::move(sequential_tools);
        previous.layering_changed = true;
    }
    const bool tower_enabled = resolved_prime_tower_enabled();
    const bool independent_support = resolved_independent_support_layer_height();
    if (tower_enabled != m_config.enable_prime_tower.value ||
        independent_support != m_config.independent_support_layer_height.value) {
        if (!before_slicing)
            throw SlicingError("Tower or support layering changed after slicing. Slice the plate again before exporting.");
        std::lock_guard<std::mutex> lock(this->state_mutex());
        for (PrintObject *object : m_objects) {
            object->invalidate_all_steps_without_cancel();
            object->reset_zaa_slice_state();
            object->m_slicing_params.valid = false;
        }
        for (int step = 0; step < psCount; ++step)
            this->invalidate_step_without_cancel(PrintStep(step));
        m_config.enable_prime_tower.value = tower_enabled;
        m_config.independent_support_layer_height.value = independent_support;
    }
    if (is_multi_diameter_execution_candidate(m_config)) {
        m_placeholder_parser.set("enable_prime_tower", tower_enabled);
        m_placeholder_parser.set("independent_support_layer_height", independent_support);
    }
    if (before_slicing && multi_nozzle_diameter_mode_enabled(m_config))
        BOOST_LOG_TRIVIAL(warning) << "[K3 layering route] stage=resolved_mapping route="
            << (uses_per_object_vase_layering() ? "native_vase" : uses_per_object_sequential_layering() ? "native_by_object" :
                single_nozzle > EPSILON ? "native_single_diameter" : "fine_grid")
            << " nozzle=" << single_nozzle << " reason=" << layering_reason
            << " independent_support=" << independent_support << " tower=" << tower_enabled;
    for (PrintObject *object : m_objects) {
        object->m_slicing_params.valid = false;
        object->update_slicing_parameters();
    }

    // Clearance depends on the final nozzle's skirt width. The check also assigns
    // the instance order consumed by skirt generation and sequential export.
    if (before_slicing && uses_per_object_layering() && num_object_instances() > 1 &&
        (uses_per_object_sequential_layering() || sort_object_instances_by_model_order(*this).size() != num_object_instances())) {
        if (auto error = sequential_print_clearance_valid(*this); !error.string.empty())
            throw SlicingError(error.string);
    }

    const auto incompatible_layer_height_error = [this](unsigned int filament, size_t nozzle,
                                                         double layer_height) {
        const double diameter = m_config.nozzle_diameter.get_at(nozzle);
        return Slic3r::format(
            L("Filament %d maps to nozzle %d: layer height %.2f mm is invalid; it must be positive and must not exceed nozzle diameter %.2f mm."),
            static_cast<int>(filament + 1), static_cast<int>(nozzle + 1), layer_height, diameter);
    };

    for (const PrintObject *object : m_objects) {
        std::vector<unsigned int> object_filaments;
        for (const PrintRegion &region : object->all_regions())
            region.collect_object_printing_extruders(*this, object_filaments);

        const ModelObject *model_object = object->model_object();
        if (active_texture_mapping_object_zone(*model_object, texture_mapping_manager()) == nullptr) {
            for (const ModelVolume *volume : model_object->volumes) {
                for (const int filament : volume->get_extruders()) {
                    if (filament > 0)
                        object_filaments.emplace_back(static_cast<unsigned int>(filament - 1));
                }
            }
            for (const auto &layer_range : model_object->layer_config_ranges) {
                if (layer_range.second.has("extruder")) {
                    const int filament = layer_range.second.option("extruder")->getInt();
                    if (filament > 0)
                        object_filaments.emplace_back(static_cast<unsigned int>(filament - 1));
                }
            }

        }

        const std::vector<unsigned int> model_filaments = object_filaments;
        if (object->has_support_material()) {
            const auto append_support_filament = [&object_filaments, &model_filaments](int filament) {
                if (filament > 0)
                    object_filaments.emplace_back(static_cast<unsigned int>(filament - 1));
                else
                    append(object_filaments, model_filaments);
            };
            append_support_filament(object->config().support_filament.value);
            append_support_filament(object->config().support_interface_filament.value);
        }
        sort_remove_duplicates(object_filaments);
        std::vector<unsigned int> object_filament_ids;
        object_filament_ids.reserve(object_filaments.size());
        for (const unsigned int filament : object_filaments)
            object_filament_ids.emplace_back(filament + 1);

        const ExpandedFilamentUsage object_usage =
            expand_print_filament_usage(*this, object_filament_ids);
        if (!object_usage.valid())
            throw Slic3r::SlicingError(L("Unable to resolve a mixed filament used by the current plate."));

        const auto profile = object->slicing_layer_height_profile();
        if (auto error = layer_range_height_error(*object, profile); !error.empty())
            throw SlicingError(error);
        for (const unsigned int physical_filament_id : object_usage.physical_filament_ids) {
            const unsigned int filament = physical_filament_id - 1;
            if (filament >= physical_effective_map.size())
                throw Slic3r::SlicingError(L("Filament nozzle mapping is incomplete."));
            const int mapped_nozzle = physical_effective_map[filament];
            if (mapped_nozzle < 1 || size_t(mapped_nozzle) > input.nozzle_count)
                throw Slic3r::SlicingError(L("Filament nozzle mapping points to an unavailable nozzle."));

            const size_t nozzle = size_t(mapped_nozzle - 1);
            // A support-only material gets its own real deposition heights from
            // SupportMergePlan; the model grid is not its printable-height demand.
            if (MultiDiameter::uses_support_merge_plan(*object) &&
                std::find(model_filaments.begin(), model_filaments.end(), filament) == model_filaments.end())
                continue;
            const double diameter = m_config.nozzle_diameter.get_at(nozzle);
            const double object_layer_height = multi_nozzle_diameter_mode_enabled(m_config) ?
                object->slicing_parameters().layer_height : object->config().layer_height.value;
            const double first_layer_height = multi_nozzle_diameter_mode_enabled(m_config) ?
                object->slicing_parameters().first_print_layer_height : m_config.initial_layer_print_height.value;
            if (!nozzle_supports_layer_heights(diameter, object_layer_height, object_layer_height))
                throw Slic3r::SlicingError(incompatible_layer_height_error(filament, nozzle, object_layer_height));
            if (!nozzle_supports_layer_heights(
                    diameter, first_layer_height,
                    first_layer_height))
                throw Slic3r::SlicingError(incompatible_layer_height_error(
                    filament, nozzle, first_layer_height));
            for (size_t profile_idx = 1; profile_idx < profile.size(); profile_idx += 2) {
                const double profile_layer_height = profile[profile_idx];
                if (!nozzle_supports_layer_heights(diameter, profile_layer_height, profile_layer_height))
                    throw Slic3r::SlicingError(incompatible_layer_height_error(
                        filament, nozzle, profile_layer_height));
            }
        }
    }

    const std::vector<int> physical_map_2 = build_filament_map_2(physical_effective_map);
    std::vector<int> physical_volume_map(physical_effective_map.size(), 0);
    if (has_nozzle_type_parameters(m_full_print_config)) {
        // The selected flow was checked against the final physical mapping above.
        // Retain it for the later compatibility checks instead of resetting it to Standard.
        physical_volume_map = previous.full_volume_map;
    }

    m_config.filament_map.values        = runtime_effective_map;
    m_config.filament_map_2.values      = physical_map_2;
    m_config.filament_volume_map.values = physical_volume_map;

    m_full_print_config.option<ConfigOptionInts>("filament_map", true)->values        = physical_effective_map;
    m_full_print_config.option<ConfigOptionInts>("filament_map_2", true)->values      = physical_map_2;
    m_full_print_config.option<ConfigOptionInts>("filament_volume_map", true)->values = physical_volume_map;
    m_full_print_config.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode", true)->value =
        m_config.filament_map_mode.value;

    // The backend may normalize or replace the configured map. Rebuild all
    // retraction values from the preserved Pn printer values and Tn filament
    // overrides so every runtime consumer sees one Tn-indexed config.
    const DynamicPrintConfig effective_retraction_config = materialize_filament_retraction_config(
        m_full_print_config, physical_effective_map, num_physical);
    m_config.apply(effective_retraction_config);
    m_placeholder_parser.apply_config(effective_retraction_config);

    restore_on_error.reset();
    return previous;
}

void Print::restore_filament_mapping(FilamentMappingState state)
{
    m_config.filament_map.values        = std::move(state.print_map);
    m_config.filament_map_2.values      = std::move(state.print_map_2);
    m_config.filament_volume_map.values = std::move(state.print_volume_map);

    m_full_print_config.option<ConfigOptionInts>("filament_map", true)->values = std::move(state.full_map);
    m_full_print_config.option<ConfigOptionInts>("filament_map_2", true)->values = std::move(state.full_map_2);
    m_full_print_config.option<ConfigOptionInts>("filament_volume_map", true)->values = std::move(state.full_volume_map);
    m_full_print_config.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode", true)->value = state.full_map_mode;
    m_config.apply(state.retraction_config);
    m_placeholder_parser.apply_config(state.retraction_config);
}

bool Print::uses_multi_diameter_execution() const
{
    if (!is_multi_diameter_execution_candidate(m_config) || is_BBL_printer() ||
        m_objects.empty() || m_single_diameter_layering_nozzle > EPSILON || uses_per_object_layering())
        return false;
    // Partial developer fixtures remain explicit overrides. Neither an absent
    // environment variable nor "0" disables the normal product route.
    if (const char *mode = boost::nowide::getenv("CREALITY_K3_EXECUTION_FIXTURE"))
        if (std::string(mode) == "basic" || std::string(mode) == "pause_resume")
            return false;
    // Unsupported combinations are rejected by shared preflight, not routed
    // back to the legacy mixed-diameter merger.
    return true;
}

// Resolve one common diameter before making any layers. This is a plate decision,
// not a count of configured tools: unused smaller nozzles do not force a fine grid.
bool Print::resolved_prime_tower_enabled(bool native_route_only) const
{
    if (!is_multi_diameter_execution_candidate(m_config))
        return m_config.enable_prime_tower.value;
    if (uses_per_object_layering())
        return false;
    const auto *authored = m_full_print_config.option<ConfigOptionBool>("enable_prime_tower");
    const bool enabled = authored ? authored->value : m_config.enable_prime_tower.value;
    if (!enabled || (!native_route_only && uses_multi_diameter_execution()) || m_config.timelapse_type.value == tlSmooth)
        return enabled;
    // Native single-diameter export and its templates read this flag directly.
    // Preserve the legacy normalization rule without changing project settings.
    return used_physical_extruders_count() != 1 &&
        !(m_config.print_sequence.value == PrintSequence::ByObject && m_objects.size() > 1);
}

bool Print::resolved_independent_support_layer_height() const
{
    if (!is_multi_diameter_execution_candidate(m_config))
        return m_config.independent_support_layer_height.value;
    const auto *authored = m_full_print_config.option<ConfigOptionBool>("independent_support_layer_height");
    const bool independent = authored ? authored->value : m_config.independent_support_layer_height.value;
    return independent && !resolved_prime_tower_enabled();
}

double Print::resolve_single_diameter_layering_nozzle(std::string *reason) const
{
    const auto keep_grid = [reason](const char *why) {
        if (reason) *reason = why;
        return 0.;
    };
    if (!has_nozzle_type_parameters(m_config) || !multi_nozzle_diameter_mode_enabled(m_config) ||
        this->is_BBL_printer() || m_objects.empty())
        return keep_grid("not_multi_diameter_plate");
    if (uses_per_object_vase_layering())
        return keep_grid("object_specific_vase_nozzles");
    if (uses_per_object_sequential_layering())
        return keep_grid("object_specific_nozzles");
    if (m_config.print_sequence.value != PrintSequence::ByLayer || m_config.spiral_mode.value ||
        std::any_of(m_objects.begin(), m_objects.end(), [](const PrintObject *object) { return object->belt(); }))
        return keep_grid("unsupported_layering_mode");

    if (const char *fixture = boost::nowide::getenv("CREALITY_K3_EXECUTION_FIXTURE"))
        if (std::string(fixture) == "basic" || std::string(fixture) == "pause_resume")
            return keep_grid("partial_execution_fixture");

    // apply() already holds state_mutex(). Select the grid from configured
    // runtime roles, before any perimeter paths for this revision exist.
    const auto object_filaments = physical_extruders_for_runtime(object_runtime_extruders());
    std::vector<unsigned int> filaments = object_filaments;
    for (const PrintObject *object : m_objects) {
        // Legacy support selection may have replaced an authored zero in the
        // runtime object. Re-read its source so the previous selection cannot
        // keep the old diameter alive after painting or changing a model part.
        const PrintObjectConfig authored = PrintObject::object_config_from_model_object(
            m_default_object_config, *object->model_object(), m_config.filament_diameter.size(),
            m_process_variant_source_indices, &m_process_variant_context);
        if (authored.enable_support.value || authored.raft_layers.value > 0 || authored.enforce_support_layers.value > 0) {
            for (const int id : {authored.support_filament.value, authored.support_interface_filament.value})
                if (id > 0) filaments.push_back(unsigned(id - 1));
            // Default support uses object materials, already present above.
        }
    }
    // Route selection must not read the previous run's derived tower flag.
    // Predict the native tower from authored settings with the very same rule
    // used to materialize the final flag. Do not recurse through the old route.
    const bool multi_diameter_candidate = is_multi_diameter_execution_candidate(m_config);
    const bool native_tower = multi_diameter_candidate ? resolved_prime_tower_enabled(true) : this->has_wipe_tower();
    const int tower_filament = multi_diameter_candidate ?
        (native_tower && m_machine_vender->is_firmwaresoft_mm_printer() ? m_config.wipe_tower_filament.value : 0) :
        this->creality_wipe_tower_filament();
    if (tower_filament > 0 && size_t(tower_filament) <= m_config.filament_diameter.size())
        filaments.push_back(unsigned(tower_filament - 1));
    sort_remove_duplicates(filaments);
    const auto common_diameter = [this](const std::vector<unsigned int> &ids) {
        double diameter = 0.;
        for (unsigned int id : ids) {
            // The existing mixed-material route keeps its own layering contract.
            if (id >= m_config.filament_diameter.size()) return 0.;
            const double current = get_physical_nozzle_diameter(m_config, id);
            if (!std::isfinite(current) || current <= EPSILON ||
                (diameter > EPSILON && std::abs(current - diameter) > EPSILON))
                return 0.;
            diameter = current;
        }
        return diameter;
    };
    const double diameter = common_diameter(filaments);
    if (diameter <= EPSILON)
        return keep_grid("multiple_or_unresolved_used_diameters");

    // Match this checkout's ToolOrdering gate (which also accepts tool changes
    // outside MultiAsSingle). Test changes against the actual sliced stack below:
    // a rounded final layer can be above the model's geometric bounding box.
    const size_t filament_count = m_mixed_filament_mgr.total_filaments(m_config.filament_diameter.size());
    const auto custom_changes = filament_count > 1 && object_filaments.size() == 1 ?
        CustomGCode::custom_tool_changes(m_model.get_curr_plate_custom_gcodes(), filament_count) :
        std::vector<std::pair<double, unsigned int>>();
    const bool shared_tower = m_objects.size() > 1 && native_tower;
    double max_print_z = 0.;
    double first_height = -1.;
    std::vector<coordf_t> tower_layers;
    for (const PrintObject *object : m_objects) {
        const SlicingParameters params = object->compute_slicing_parameters(diameter);
        if (first_height < 0.) first_height = params.first_print_layer_height;
        else if (std::abs(first_height - params.first_print_layer_height) > EPSILON)
            return keep_grid("objects_require_different_first_layers");
        const ModelObject &model = *object->model_object();
        std::vector<coordf_t> candidate_profile;
        if (model.has_custom_layering() || shared_tower || !custom_changes.empty())
            PrintObject::update_layer_height_profile(model, params, candidate_profile);
        if (model.has_custom_layering()) {
            for (size_t i = 1; i < candidate_profile.size(); i += 2) {
                const double height = candidate_profile[i];
                if (!std::isfinite(height) || height < params.min_layer_height - EPSILON || height > params.max_layer_height + EPSILON)
                    return keep_grid(model.layer_height_profile.empty() ? "custom_range_requires_fine_grid" : "custom_profile_requires_fine_grid");
            }
        }
        // The legacy tower needs the objects on the same Z series. Different
        // model heights are fine when the shorter series is a prefix.
        if (shared_tower || !custom_changes.empty()) {
            std::vector<coordf_t> layers = generate_object_layers(params, candidate_profile, object->config().precise_z_height.value);
            if (!layers.empty()) max_print_z = std::max(max_print_z, layers.back() + params.object_print_z_min);
            if (shared_tower) {
                if (tower_layers.size() < layers.size()) tower_layers.swap(layers);
                for (size_t i = 0; i < layers.size(); ++i)
                    if (std::abs(layers[i] - tower_layers[i]) > 0.5 * EPSILON)
                        return keep_grid("tower_requires_matching_object_layers");
            }
        }
    }
    for (const auto &change : custom_changes)
        if (change.second > 0 && std::isfinite(change.first) && change.first <= max_print_z + EPSILON)
            filaments.push_back(change.second - 1);
    if (common_diameter(filaments) <= EPSILON)
        return keep_grid("effective_custom_tool_change_uses_another_diameter");
    if (reason) *reason = "all_used_materials_share_diameter";
    return diameter;
}

namespace {

std::vector<unsigned int> expand_runtime_extruders_to_physical(
    const Print &print, const std::vector<unsigned int> &runtime_extruders_0based)
{
    const size_t num_physical = print.config().filament_diameter.values.size();
    VirtualFilamentResolver resolver(num_physical,
                                     print.mixed_filament_manager(),
                                     print.texture_mapping_manager());
    if (!resolver.ready())
        throw SlicingError(resolver.diagnostic().empty() ?
            "Virtual filament layout is unavailable." : resolver.diagnostic());

    std::vector<unsigned int> physical;
    for (const unsigned int runtime_id_0based : runtime_extruders_0based) {
        if (runtime_id_0based == std::numeric_limits<unsigned int>::max())
            throw SlicingError("Invalid zero-based filament ID.");
        const unsigned int runtime_id_1based = runtime_id_0based + 1;
        const ResolvedVirtualFilament resolved = resolver.resolve(runtime_id_1based);
        if (resolved.status != VirtualFilamentStatus::Ready)
            throw SlicingError("An unavailable virtual filament is referenced by the print.");

        // Resolver deliberately leaves FullSpectrum opaque. Ask its owning
        // manager for the conservative physical union; Texture candidates are
        // part of the generic resolver contract.
        const std::vector<unsigned int> physical_ids_1based =
            resolved.kind == VirtualFilamentKind::FullSpectrum ?
                print.mixed_filament_manager().potential_physical_filaments(
                    runtime_id_1based, num_physical) :
                resolved.potential_physical_ids_1based;
        if (physical_ids_1based.empty())
            throw SlicingError("A virtual filament has no available physical component.");
        for (const unsigned int physical_id_1based : physical_ids_1based) {
            if (physical_id_1based == 0 || physical_id_1based > num_physical)
                throw SlicingError("Virtual filament expansion produced an invalid physical tool.");
            physical.emplace_back(physical_id_1based - 1);
        }
    }
    sort_remove_duplicates(physical);
    return physical;
}

void append_texture_tool_override(int                        override_0based,
                                  size_t                     num_physical,
                                  std::vector<unsigned int> &physical_0based)
{
    if (override_0based < 0)
        return;
    const unsigned int physical_tool_0based = unsigned(override_0based);
    assert(physical_tool_0based < num_physical);
    if (physical_tool_0based >= num_physical)
        throw SlicingError("Texture Mapping path contains a non-physical tool override.");
    physical_0based.emplace_back(physical_tool_0based);
}

// Exception-only diagnostics for RTTI failures while inventorying Texture Mapping paths.
// Keep only copied metadata and addresses: reporting must not inspect a suspect entity.
struct TexturePathRttiContext {
    const Print                     *print;
    const PrintObject               *object;
    size_t                           object_id;
    size_t                           layer_id;
    double                           print_z;
    int                              region_id;
    const char                      *collection_kind;
    const ExtrusionEntityCollection *root_collection;
};

void log_texture_path_rtti_failure(const TexturePathRttiContext    &context,
                                   const ExtrusionEntityCollection *collection,
                                   const ExtrusionEntity           *entity,
                                   size_t                           depth,
                                   const std::exception            &error) noexcept
{
    try {
        std::ostringstream message;
        message << "[IMAGEMAP_RTTI_DIAG] site=append_texture_path_tools.dynamic_cast"
#ifdef CREALITY_RUNTIME_BUILD_METADATA
                << " build=" << CxBuildInfo::getBuildTime()
#else
                << " build=" << __DATE__ << ' ' << __TIME__
#endif
#ifdef _WIN32
                << " tid=" << GetCurrentThreadId()
#else
                << " tid=" << std::this_thread::get_id()
#endif
                << " print=" << context.print << " object=" << context.object
                << " print_object_id=" << context.object_id
                << " scanned_layer_id_0based=" << context.layer_id << " print_z=" << context.print_z
                << " region_id=" << context.region_id << " kind=" << context.collection_kind
                << " root=" << context.root_collection << " collection=" << collection
                << " entity=" << entity << " depth=" << depth << " what=" << error.what();
#ifdef _WIN32
        // This is the RTTI catch-site stack, not the original access-violation context.
        // Retain the matching DLL/PDB to resolve module-relative addresses offline.
        void *frames[24]{};
        const USHORT count = CaptureStackBackTrace(1, 24, frames, nullptr);
        for (USHORT i = 0; i < count; ++i) {
            HMODULE module = nullptr;
            char module_path[MAX_PATH]{};
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                      GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                  reinterpret_cast<LPCSTR>(frames[i]), &module))
                GetModuleFileNameA(module, module_path, MAX_PATH);
            module_path[MAX_PATH - 1] = '\0';
            const char *module_name = module_path;
            for (const char *p = module_path; *p != '\0'; ++p)
                if (*p == '\\' || *p == '/')
                    module_name = p + 1;
            message << "\n[IMAGEMAP_RTTI_DIAG] frame=" << i << " address=" << frames[i]
                    << " module=" << module_name << " base=" << static_cast<const void *>(module);
            if (module != nullptr)
                message << " rva=0x" << std::hex
                        << (reinterpret_cast<std::uintptr_t>(frames[i]) - reinterpret_cast<std::uintptr_t>(module))
                        << std::dec;
        }
#endif
        BOOST_LOG_TRIVIAL(error) << message.str();
    } catch (...) {
        // Diagnostic failures must never replace the original slicing exception.
    }
}

bool append_texture_path_tools(const ExtrusionEntityCollection &collection,
                               size_t                           num_physical,
                               std::vector<unsigned int>       &physical_0based,
                               const TexturePathRttiContext    &context,
                               size_t                           depth = 0)
{
    bool has_extrusion = false;
    for (const ExtrusionEntity *entity : collection.entities) {
        const ExtrusionEntityCollection *nested = nullptr;
        try {
            nested = dynamic_cast<const ExtrusionEntityCollection *>(entity);
        } catch (const std::exception &error) {
            log_texture_path_rtti_failure(context, &collection, entity, depth, error);
            throw;
        }
        // Keep recursion outside the catch so one failing cast produces one record.
        if (nested != nullptr)
            has_extrusion |= append_texture_path_tools(*nested, num_physical, physical_0based, context, depth + 1);
        else
            has_extrusion = true;
    }

    // Empty mapped collections are not executable usage. LayerRegion stamps
    // the root before it knows whether the perimeter generator emits a path.
    if (has_extrusion)
        append_texture_tool_override(collection.texture_mapping_extruder_override,
                                     num_physical,
                                     physical_0based);
    return has_extrusion;
}

void append_actual_texture_path_tools(const Print               &print,
                                      size_t                     num_physical,
                                      std::vector<unsigned int> &physical_0based)
{
    for (const PrintObject *object : print.objects())
        for (const Layer *layer : object->layers())
            for (const LayerRegion *region : layer->regions()) {
                const auto append_paths = [&](const ExtrusionEntityCollection &collection, const char *kind) {
                    const TexturePathRttiContext context{&print, object, object->id().id,
                        layer->id(), layer->print_z, region->region().print_region_id(), kind, &collection};
                    return append_texture_path_tools(collection, num_physical, physical_0based, context);
                };
                const bool has_mapped_perimeter_path = append_paths(region->perimeters, "perimeters");
                append_paths(region->thin_fills, "thin_fills");
                append_paths(region->fills, "fills");

                // A brim is generated after this inventory and inherits the
                // first-layer wall selection. Keep that executable future path
                // even when wall_loops == 0 left the perimeter collection empty.
                if (!has_mapped_perimeter_path && layer->id() == 0 && object->has_brim() &&
                    !region->raw_slices.empty())
                    append_texture_tool_override(
                        region->perimeters.texture_mapping_extruder_override,
                        num_physical,
                        physical_0based);
            }
}

std::vector<unsigned int> actual_object_path_extruders(
    const Print &print, const std::vector<unsigned int> &runtime_extruders_0based)
{
    const size_t num_physical = print.config().filament_diameter.values.size();
    VirtualFilamentResolver resolver(num_physical,
                                     print.mixed_filament_manager(),
                                     print.texture_mapping_manager());
    if (!resolver.ready())
        throw SlicingError(resolver.diagnostic().empty() ?
            "Virtual filament layout is unavailable." : resolver.diagnostic());

    // Physical and FullSpectrum retain their established conservative
    // expansion. Texture candidates are capacity metadata only; once paths
    // exist, their explicit collection overrides are the scheduling truth.
    std::vector<unsigned int> non_texture_runtime_0based;
    non_texture_runtime_0based.reserve(runtime_extruders_0based.size());
    for (const unsigned int runtime_id_0based : runtime_extruders_0based) {
        if (runtime_id_0based == std::numeric_limits<unsigned int>::max())
            throw SlicingError("Invalid zero-based filament ID.");
        const ResolvedVirtualFilament resolved = resolver.resolve(runtime_id_0based + 1);
        if (resolved.status != VirtualFilamentStatus::Ready)
            throw SlicingError("An unavailable virtual filament is referenced by the print.");
        if (resolved.kind != VirtualFilamentKind::TextureMappingZone)
            non_texture_runtime_0based.emplace_back(runtime_id_0based);
    }

    std::vector<unsigned int> physical_0based =
        expand_runtime_extruders_to_physical(print, non_texture_runtime_0based);
    append_actual_texture_path_tools(print, num_physical, physical_0based);
    sort_remove_duplicates(physical_0based);
    return physical_0based;
}

std::vector<unsigned int> support_physical_components(
    const Print &print, unsigned int runtime_id_1based)
{
    if (runtime_id_1based == 0)
        throw SlicingError("Support filament ID 0 has no fixed physical component.");

    const size_t num_physical = print.config().filament_diameter.values.size();
    VirtualFilamentResolver resolver(num_physical,
                                     print.mixed_filament_manager(),
                                     print.texture_mapping_manager());
    const ResolvedVirtualFilament resolved =
        resolver.resolve_with_physical_candidates(runtime_id_1based);
    if (resolved.status != VirtualFilamentStatus::Ready)
        throw SlicingError("An unavailable filament is assigned to a support role.");

    switch (resolved.kind) {
    case VirtualFilamentKind::Physical:
    case VirtualFilamentKind::FullSpectrum:
        break;
    case VirtualFilamentKind::TextureMappingZone:
        throw SlicingError("Texture Mapping filaments cannot be assigned to support roles.");
    case VirtualFilamentKind::NoAssignment:
    case VirtualFilamentKind::Invalid:
        throw SlicingError("An invalid filament is assigned to a support role.");
    }

    if (resolved.potential_physical_ids_1based.empty())
        throw SlicingError("A support filament has no available physical component.");

    std::vector<unsigned int> physical_0based;
    physical_0based.reserve(resolved.potential_physical_ids_1based.size());
    for (const unsigned int physical_id_1based : resolved.potential_physical_ids_1based) {
        if (physical_id_1based == 0 || size_t(physical_id_1based) > num_physical)
            throw SlicingError("Support filament expansion produced an invalid physical tool.");
        physical_0based.emplace_back(physical_id_1based - 1);
    }
    sort_remove_duplicates(physical_0based);
    return physical_0based;
}

} // namespace

std::vector<unsigned int> Print::physical_extruders_for_runtime(
    const std::vector<unsigned int> &runtime_extruders_0based) const
{
    return expand_runtime_extruders_to_physical(*this, runtime_extruders_0based);
}

std::vector<unsigned int> Print::physical_support_extruders_for_runtime(
    unsigned int runtime_id_1based,
    const std::vector<unsigned int> &automatic_physical_candidates_0based) const
{
    if (runtime_id_1based != 0)
        return support_physical_components(*this, runtime_id_1based);

    std::vector<unsigned int> physical_0based = automatic_physical_candidates_0based;
    const size_t num_physical = m_config.filament_diameter.values.size();
    for (const unsigned int physical_id_0based : physical_0based)
        if (size_t(physical_id_0based) >= num_physical)
            throw SlicingError("An automatic support filament references an invalid physical tool.");
    sort_remove_duplicates(physical_0based);
    if (physical_0based.empty())
        throw SlicingError("An automatic support filament has no physical tool candidate on its object.");
    return physical_0based;
}

bool Print::filament_is_soluble_for_runtime(unsigned int runtime_id_1based) const
{
    const std::vector<unsigned int> physical_0based =
        physical_support_extruders_for_runtime(runtime_id_1based, {});
    const auto &soluble = m_config.filament_soluble.values;

    std::optional<bool> common;
    for (const unsigned int physical_id_0based : physical_0based) {
        if (size_t(physical_id_0based) >= soluble.size())
            throw SlicingError("Support filament solubility metadata is incomplete.");
        const bool value = soluble[physical_id_0based];
        if (common && *common != value)
            throw SlicingError("A FullSpectrum support filament cannot combine soluble and non-soluble components.");
        common = value;
    }
    if (!common)
        throw SlicingError("A support filament has no solubility metadata.");
    return *common;
}

double Print::support_nozzle_diameter_for_runtime(
    unsigned int runtime_id_1based,
    const std::vector<unsigned int> &automatic_physical_candidates_0based) const
{
    return common_support_nozzle_diameter(
        m_config,
        this->physical_support_extruders_for_runtime(
            runtime_id_1based, automatic_physical_candidates_0based));
}

// Before perimeter generation, callers need the conservative component union
// for validation and sizing. Afterwards, Texture Mapping contributes only the
// physical overrides carried by generated paths; Physical and FullSpectrum
// retain their established expansion behavior.
std::vector<unsigned int> Print::object_extruders() const
{
    const std::vector<unsigned int> runtime_extruders = this->object_runtime_extruders();
    return this->is_step_done(posPerimeters) ?
        actual_object_path_extruders(*this, runtime_extruders) :
        this->physical_extruders_for_runtime(runtime_extruders);
}

// returns 0-based indices of physical tools potentially used by supports
std::vector<unsigned int> Print::support_material_extruders() const
{
    std::vector<unsigned int> physical;
    for (PrintObject *object : m_objects) {
        if (!object->has_support_material())
            continue;

        const std::vector<unsigned int> object_physical = object->object_extruders();
        append(physical, this->physical_support_extruders_for_runtime(
            static_cast<unsigned int>(object->config().support_filament.value),
            object_physical));
        append(physical, this->physical_support_extruders_for_runtime(
            static_cast<unsigned int>(object->config().support_interface_filament.value),
            object_physical));
    }

    sort_remove_duplicates(physical);
    return physical;
}

// Base 0-based physical tools, independent of whether a wipe tower is needed.
std::vector<unsigned int> Print::extruders_without_wipe_tower(bool conside_custom_gcode) const
{
    std::vector<unsigned int> extruders = this->object_extruders();
    append(extruders, this->support_material_extruders());

    if (conside_custom_gcode) {
        // Structured tool changes accept physical + FullSpectrum runtime IDs,
        // never Texture zones. Expand them before returning a machine-tool set.
        const int num_runtime_tools =
            int(m_mixed_filament_mgr.total_filaments(m_config.filament_diameter.size()));
        std::vector<unsigned int> custom_runtime_tools;
        const auto plate_gcodes = m_model.plates_custom_gcodes.find(m_model.curr_plate_index);
        if (plate_gcodes != m_model.plates_custom_gcodes.end()) {
            for (const CustomGCode::Item &item : plate_gcodes->second.gcodes) {
                if (item.type == CustomGCode::Type::ToolChange &&
                    item.extruder > 0 && item.extruder <= num_runtime_tools) {
                    custom_runtime_tools.emplace_back(unsigned(item.extruder - 1));
                }
            }
        }
        append(extruders,
               expand_runtime_extruders_to_physical(*this, custom_runtime_tools));
    }

    sort_remove_duplicates(extruders);
    return extruders;
}

// returns 0-based indices of used extruders, including an active tower wall tool
std::vector<unsigned int> Print::extruders(bool conside_custom_gcode) const
{
    std::vector<unsigned int> extruders = this->extruders_without_wipe_tower(conside_custom_gcode);
    if (const int filament = creality_wipe_tower_filament(); filament > 0)
        extruders.emplace_back(static_cast<unsigned int>(filament - 1));

    sort_remove_duplicates(extruders);
    return extruders;
}

std::vector<unsigned int> Print::multi_filament_check_extruders() const
{
    // filament_type and temperature arrays are physical arrays.
    return this->extruders(false);
}

unsigned int Print::num_object_instances() const
{
	unsigned int instances = 0;
    for (const PrintObject *print_object : m_objects)
        instances += (unsigned int)print_object->instances().size();
    return instances;
}

double Print::max_allowed_layer_height() const
{
    double nozzle_diameter_max = 0.;
    for (unsigned int extruder_id : this->extruders())
        nozzle_diameter_max = std::max(nozzle_diameter_max, get_physical_nozzle_diameter(m_config, extruder_id));
    return nozzle_diameter_max;
}

std::vector<ObjectID> Print::print_object_ids() const
{
    std::vector<ObjectID> out;
    // Reserve one more for the caller to append the ID of the Print itself.
    out.reserve(m_objects.size() + 1);
    for (const PrintObject *print_object : m_objects)
        out.emplace_back(print_object->id());
    return out;
}

bool Print::has_infinite_skirt() const
{
    // Orca: unclear why (m_config.ooze_prevention && this->extruders().size() > 1) logic is here, removed.
    // return (m_config.draft_shield == dsEnabled && m_config.skirt_loops > 0) || (m_config.ooze_prevention && this->extruders().size() > 1);

    return (m_config.draft_shield == dsEnabled && m_config.skirt_loops > 0);
}

bool Print::has_skirt() const
{
    return (m_config.skirt_height > 0 && m_config.skirt_loops > 0) || m_config.draft_shield != dsDisabled;
}

bool Print::has_brim() const
{
    return std::any_of(m_objects.begin(), m_objects.end(), [](PrintObject *object) { return object->has_brim(); });
}

const float* Print::lockedzag_skin_infill_depth(const LayerRegion& layer_region) const
{
    auto it = m_lockedzag_skin_infill_depths.find(&layer_region);
    return it == m_lockedzag_skin_infill_depths.end() ? nullptr : &it->second;
}

const float* Print::lockedzag_skin_infill_depth(const LayerRegion& layer_region, const Surface& surface) const
{
    auto it = m_lockedzag_surface_skin_infill_depths.find(&surface);
    return it == m_lockedzag_surface_skin_infill_depths.end() ? this->lockedzag_skin_infill_depth(layer_region) : &it->second;
}

const float* Print::layer_filament_wipe_packing_sparse_infill_density(const LayerRegion& layer_region, const Surface& surface) const
{
    if ((!m_config.enable_prime_tower.value &&
         !automatic_no_wipe_tower_model_receiving_enabled(*this, *layer_region.layer()->object())) ||
        (!no_wipe_tower_no_purge_mode_enabled(*this) && !flush_into_skeleton_packing_mode_enabled(*this)))
        return nullptr;
    auto it = m_layer_filament_wipe_packing_sparse_infill_densities.find(&surface);
    return it == m_layer_filament_wipe_packing_sparse_infill_densities.end() ? nullptr : &it->second;
}

bool Print::layer_filament_wipe_packing_force_plain_infill(const LayerRegion& layer_region, const Surface& surface) const
{
    return (m_config.enable_prime_tower.value ||
            automatic_no_wipe_tower_model_receiving_enabled(*this, *layer_region.layer()->object())) &&
           (no_wipe_tower_no_purge_mode_enabled(*this) || flush_into_skeleton_packing_mode_enabled(*this)) &&
           m_layer_filament_wipe_packing_plain_infill_surfaces.find(&surface) != m_layer_filament_wipe_packing_plain_infill_surfaces.end();
}

float Print::no_tower_thermal_purge_volume(coordf_t print_z, unsigned int old_extruder, unsigned int new_extruder) const
{
    if (m_no_tower_thermal_purge_volumes.empty())
        return 0.f;
    const auto key = FillTower::layer_filament_wipe_packing_transition_key(print_z, old_extruder, new_extruder);
    const auto it = m_no_tower_thermal_purge_volumes.find(key);
    return it == m_no_tower_thermal_purge_volumes.end() ? 0.f : it->second;
}

bool Print::layer_filament_wipe_packing_uses_infill(coordf_t print_z, unsigned int old_extruder, unsigned int new_extruder) const
{
    const FillTower::LayerFilamentWipePackingTransition key =
        FillTower::layer_filament_wipe_packing_transition_key(print_z, old_extruder, new_extruder);
    return m_layer_filament_wipe_packing_infill_transitions.find(key) != m_layer_filament_wipe_packing_infill_transitions.end();
}

const FillTower::LayerFilamentWipePackingTransitionRegionVolumes* Print::layer_filament_wipe_packing_transition_region_volumes(
    coordf_t print_z, unsigned int old_extruder, unsigned int new_extruder) const
{
    const FillTower::LayerFilamentWipePackingTransition key =
        FillTower::layer_filament_wipe_packing_transition_key(print_z, old_extruder, new_extruder);
    auto it = m_layer_filament_wipe_packing_transition_region_volumes.find(key);
    return it == m_layer_filament_wipe_packing_transition_region_volumes.end() ? nullptr : &it->second;
}

void Print::clear_lockedzag_skin_infill_depths()
{
    m_flush_receiver_density_targets.clear();
    m_lockedzag_skin_infill_depths.clear();
    m_lockedzag_surface_skin_infill_depths.clear();
    m_layer_filament_wipe_packing_sparse_infill_densities.clear();
    m_layer_filament_wipe_packing_plain_infill_surfaces.clear();
    m_layer_filament_wipe_packing_blocked_transitions.clear();
    m_layer_filament_wipe_packing_infill_transitions.clear();
    m_layer_filament_wipe_packing_transition_region_volumes.clear();
}
bool Print::update_lockedzag_skin_infill_depths_from_actual(const ToolOrdering& tool_ordering, bool perform_density_search)
{
    if (automatic_no_wipe_tower_mode_enabled(*this))
        return false;
    std::map<const LayerRegion*, float> resolved_depths;
    std::set<const Surface*>            plain_infill_surfaces;

    const bool skeleton_packing_mode = flush_into_skeleton_packing_mode_enabled(*this);

    const bool no_wipe_tower_no_purge_mode = no_wipe_tower_no_purge_mode_enabled(*this);
    BOOST_LOG_TRIVIAL(warning) << "[NO_WIPE_TRACE] update begin density_search=" << perform_density_search
                               << " layers=" << std::distance(tool_ordering.begin(), tool_ordering.end())
                               << " no_wipe=" << no_wipe_tower_no_purge_mode
                               << " skeleton_packing=" << skeleton_packing_mode;
    if (no_wipe_tower_no_purge_mode || skeleton_packing_mode) {
        const FillTower::LayerFilamentWipePackingPlan plan =
            FillTower::plan_layer_filament_wipe_packing(
                *this,
                tool_ordering,
                m_layer_filament_wipe_packing_blocked_transitions,
                true,
                perform_density_search);

        if (perform_density_search) {
            const bool changed =
                !m_lockedzag_skin_infill_depths.empty() ||
                plan.skin_depths != m_lockedzag_surface_skin_infill_depths ||
                plan.sparse_infill_densities != m_layer_filament_wipe_packing_sparse_infill_densities ||
                plan.plain_infill_surfaces != m_layer_filament_wipe_packing_plain_infill_surfaces ||
                !m_layer_filament_wipe_packing_infill_transitions.empty() ||
                !m_layer_filament_wipe_packing_transition_region_volumes.empty();

            m_lockedzag_skin_infill_depths.clear();
            m_lockedzag_surface_skin_infill_depths = plan.skin_depths;
            m_layer_filament_wipe_packing_sparse_infill_densities = plan.sparse_infill_densities;
            m_layer_filament_wipe_packing_plain_infill_surfaces = plan.plain_infill_surfaces;
            m_layer_filament_wipe_packing_infill_transitions.clear();
            m_layer_filament_wipe_packing_transition_region_volumes.clear();
            BOOST_LOG_TRIVIAL(warning) << "[NO_WIPE_TRACE] density result skin=" << m_lockedzag_surface_skin_infill_depths.size()
                                       << " densities=" << m_layer_filament_wipe_packing_sparse_infill_densities.size()
                                       << " transitions=0 region_volumes=0 changed=" << changed;
            return changed;
        }

        // No-tower skin is an exact assignment/UI/host-color result, including
        // zero. An older positive value must not survive confirmation.
        std::map<const Surface*, float> merged_skin_depths = no_wipe_tower_no_purge_mode ?
            plan.skin_depths : m_lockedzag_surface_skin_infill_depths;
        if (!no_wipe_tower_no_purge_mode) {
            for (const auto& entry : plan.skin_depths) {
                if (entry.first == nullptr || entry.second <= EPSILON)
                    continue;
                auto existing = merged_skin_depths.find(entry.first);
                if (existing == merged_skin_depths.end())
                    merged_skin_depths.emplace(entry.first, entry.second);
                else
                    existing->second = std::max(existing->second, entry.second);
            }
        }

        const bool skin_depths_changed =
            !m_lockedzag_skin_infill_depths.empty() ||
            merged_skin_depths != m_lockedzag_surface_skin_infill_depths;
        const bool density_plan_changed = no_wipe_tower_no_purge_mode &&
            (plan.sparse_infill_densities != m_layer_filament_wipe_packing_sparse_infill_densities ||
             plan.plain_infill_surfaces != m_layer_filament_wipe_packing_plain_infill_surfaces);
        m_layer_filament_wipe_packing_blocked_transitions = plan.external_flush_transitions;
        m_lockedzag_skin_infill_depths.clear();
        m_lockedzag_surface_skin_infill_depths = std::move(merged_skin_depths);
        if (no_wipe_tower_no_purge_mode) {
            // Freeze the densities of confirmed receivers, but release trial
            // densification and restore ordinary infill in unused regions.
            m_layer_filament_wipe_packing_sparse_infill_densities = plan.sparse_infill_densities;
            m_layer_filament_wipe_packing_plain_infill_surfaces = plan.plain_infill_surfaces;
        } else {
            m_layer_filament_wipe_packing_sparse_infill_densities.clear();
            m_layer_filament_wipe_packing_plain_infill_surfaces.clear();
        }
        m_layer_filament_wipe_packing_infill_transitions = plan.infill_transitions;
        m_layer_filament_wipe_packing_transition_region_volumes = plan.transition_region_volumes;
        BOOST_LOG_TRIVIAL(warning) << "[NO_WIPE_TRACE] confirmation result skin=" << m_lockedzag_surface_skin_infill_depths.size()
                                   << " densities=" << m_layer_filament_wipe_packing_sparse_infill_densities.size()
                                   << " transitions=" << m_layer_filament_wipe_packing_infill_transitions.size()
                                   << " region_volumes=" << m_layer_filament_wipe_packing_transition_region_volumes.size()
                                   << " skin_changed=" << skin_depths_changed;
        return skin_depths_changed || density_plan_changed;
    }
    auto required_flush_volume = [&](unsigned int old_extruder, unsigned int new_extruder) {
        return flush_volume_from_matrix(this->config(),
                                        old_extruder,
                                        new_extruder);
    };

    auto layer_entry_old_extruder = [&](const LayerTools& layer_tools) {
        unsigned int previous_last_extruder = (unsigned int)-1;
        for (auto it = tool_ordering.begin(); it != tool_ordering.end(); ++it) {
            if (std::abs(it->print_z - layer_tools.print_z) < EPSILON)
                return previous_last_extruder;
            if (!it->extruders.empty())
                previous_last_extruder = it->extruders.back();
        }
        return (unsigned int)-1;
    };

    auto mark_plain_infill = [&](const LayerRegion* layerm) {
        for (const Surface& surface : layerm->fill_surfaces.surfaces)
            if (surface.surface_type == stInternal)
                plain_infill_surfaces.insert(&surface);
    };

    auto has_internal_surface = [](const LayerRegion* layerm) {
        for (const Surface& surface : layerm->fill_surfaces.surfaces)
            if (surface.surface_type == stInternal)
                return true;
        return false;
    };

    auto was_plain_infill = [&](const LayerRegion* layerm) {
        for (const Surface& surface : layerm->fill_surfaces.surfaces)
            if (surface.surface_type == stInternal &&
                m_layer_filament_wipe_packing_plain_infill_surfaces.find(&surface) != m_layer_filament_wipe_packing_plain_infill_surfaces.end())
                return true;
        return false;
    };

    const auto& tm = this->config().transmittance_matrix.values;
    const size_t sz = tm.size();
    const int N = static_cast<int>(std::lround(std::sqrt(static_cast<double>(sz))));
    const bool valid_matrix = sz > 0 && static_cast<size_t>(N) * static_cast<size_t>(N) == sz;
    auto matrix_skin_mm = [&](unsigned int from_filament_1based, unsigned int to_filament_1based, float& out_mm) -> bool {
        if (!valid_matrix || from_filament_1based == 0 || to_filament_1based == 0 || from_filament_1based == to_filament_1based)
            return false;

        const int row = static_cast<int>(from_filament_1based) - 1;
        const int col = static_cast<int>(to_filament_1based) - 1;
        if (row < 0 || row >= N || col < 0 || col >= N)
            return false;

        const float v = static_cast<float>(tm[static_cast<size_t>(row) * N + col]);
        if (v <= 0.f)
            return false;

        out_mm = v;
        return true;
    };

    for (const PrintObject* object : m_objects) {
        for (const Layer* layer : object->layers()) {
            const LayerTools& layer_tools = tool_ordering.tools_for_layer(layer->print_z);
            const WipingExtrusions& wiping_extrusions = layer_tools.wiping_extrusions();

            if (no_wipe_tower_no_purge_mode || skeleton_packing_mode) {
                std::map<unsigned int, float> required_flush_by_new_extruder;
                auto add_transition_pair = [&](unsigned int old_extruder, unsigned int new_extruder) {
                    if (old_extruder == (unsigned int)-1 || new_extruder == (unsigned int)-1 || old_extruder == new_extruder)
                        return;
                    const float required_volume = required_flush_volume(old_extruder, new_extruder);
                    if (required_volume > EPSILON)
                        required_flush_by_new_extruder[new_extruder] += required_volume;
                };

                if (!layer_tools.extruders.empty())
                    add_transition_pair(layer_entry_old_extruder(layer_tools), layer_tools.extruders.front());
                for (size_t extruder_idx = 0; extruder_idx + 1 < layer_tools.extruders.size(); ++extruder_idx)
                    add_transition_pair(layer_tools.extruders[extruder_idx], layer_tools.extruders[extruder_idx + 1]);

                struct NoWipeCandidate
                {
                    const LayerRegion* layerm = nullptr;
                    float              volume = 0.f;
                };

                std::vector<const LayerRegion*> printable_layerms;
                std::map<unsigned int, std::vector<NoWipeCandidate>> candidates_by_extruder;

                for (const LayerRegion* candidate_layerm : layer->regions()) {
                    const PrintRegionConfig& candidate_region_config = candidate_layerm->region().config();
                    if (candidate_region_config.sparse_infill_filament.value == 0 ||
                        candidate_region_config.sparse_infill_density.value <= 0 ||
                        !has_internal_surface(candidate_layerm))
                        continue;

                    printable_layerms.emplace_back(candidate_layerm);

                    const unsigned int region_extruder_id = layer_tools.sparse_infill_filament(*candidate_layerm);
                    if (!layer_tools.has_extruder(region_extruder_id) ||
                        required_flush_by_new_extruder.find(region_extruder_id) == required_flush_by_new_extruder.end() ||
                        was_plain_infill(candidate_layerm))
                        continue;

                    float available_volume = 0.f;
                    for (const ExtrusionEntity* ee : candidate_layerm->fills.entities) {
                        const auto* fill = dynamic_cast<const ExtrusionEntityCollection*>(ee);
                        if (fill == nullptr || fill->entities.empty() || fill->role() != erInternalInfill)
                            continue;

                        const int correct_extruder_id = static_cast<int>(layer_tools.extruder(*fill, candidate_layerm->region()));
                        if (correct_extruder_id < 0 || static_cast<unsigned int>(correct_extruder_id) != region_extruder_id)
                            continue;

                        available_volume += skeleton_wipe_volume(*this, candidate_layerm->region(), region_extruder_id, *fill);
                    }

                    if (available_volume > EPSILON)
                        candidates_by_extruder[region_extruder_id].push_back(NoWipeCandidate{ candidate_layerm, available_volume });
                }

                std::set<const LayerRegion*> keep_skeleton_layerms;
                for (auto& required_entry : required_flush_by_new_extruder) {
                    std::vector<NoWipeCandidate>& candidates = candidates_by_extruder[required_entry.first];
                    float total_available_volume = 0.f;
                    for (const NoWipeCandidate& candidate : candidates)
                        total_available_volume += candidate.volume;

                    if (total_available_volume + EPSILON < required_entry.second)
                        continue;

                    std::stable_sort(candidates.begin(), candidates.end(), [](const NoWipeCandidate& lhs, const NoWipeCandidate& rhs) {
                        return lhs.volume > rhs.volume;
                    });

                    float remaining_volume = required_entry.second;
                    for (const NoWipeCandidate& candidate : candidates) {
                        if (remaining_volume <= EPSILON)
                            break;
                        keep_skeleton_layerms.insert(candidate.layerm);
                        remaining_volume -= candidate.volume;
                    }
                }

                for (const LayerRegion* candidate_layerm : printable_layerms) {
                    if (keep_skeleton_layerms.find(candidate_layerm) == keep_skeleton_layerms.end()) {
                        mark_plain_infill(candidate_layerm);
                        continue;
                    }

                    const float skin_mm = static_cast<float>(candidate_layerm->region().config().skin_infill_depth);
                    resolved_depths[candidate_layerm] = std::max(resolved_depths[candidate_layerm], skin_mm);
                }

                continue;
            }

            for (const LayerRegion* layerm : layer->regions()) {
                const PrintRegionConfig& region_config = layerm->region().config();
                const bool solid_skeleton_mode = this->has_prime_volume_solid_skeleton();
                const bool skeleton_flush_mode =
                    solid_skeleton_mode ||
                    (with_tower_skeleton_capability(m_config) &&
                     object->config().flush_into_skeleton.value);
                if ((region_config.sparse_infill_pattern.value != ipLockedZag && !solid_skeleton_mode) || !skeleton_flush_mode)
                    continue;

                if (solid_skeleton_mode) {
                    const auto solid_skeleton_plan =
                        plan_no_wipe_tower_flush_into_skeleton(*layerm);
                    if (solid_skeleton_plan && solid_skeleton_plan->skeleton_volume_mm3 > EPSILON)
                        resolved_depths[layerm] = float(solid_skeleton_plan->skin_depth_mm);
                    continue;
                }

                const size_t num_copies = object->instances().size();
                std::vector<std::vector<unsigned int>> wall_filaments_by_copy(num_copies);
                std::vector<std::vector<unsigned int>> skeleton_filaments_by_copy(num_copies);
                std::vector<std::vector<std::pair<unsigned int, unsigned int>>> skeleton_flush_pairs_by_copy(num_copies);

                for (const ExtrusionEntity* ee : layerm->fills.entities) {
                    const auto* fill = dynamic_cast<const ExtrusionEntityCollection*>(ee);
                    if (fill == nullptr || fill->entities.empty())
                        continue;

                    const ExtrusionRole role = fill->role();
                    if (role != erSkinInfill && role != erInternalInfill)
                        continue;

                    int correct_extruder_id = static_cast<int>(layer_tools.extruder(*fill, layerm->region()));
                    if (!layer_tools.has_extruder(static_cast<unsigned int>(correct_extruder_id))) {
                        if (layer_tools.extruders.empty())
                            continue;
                        correct_extruder_id = static_cast<int>(layer_tools.extruders.back());
                    }

                    const auto actual_extruders = wiping_extrusions.resolved_extruder_overrides(
                        fill,
                        *object,
                        correct_extruder_id,
                        num_copies);

                    for (size_t copy_id = 0; copy_id < actual_extruders.size(); ++copy_id) {
                        const unsigned int actual_extruder = static_cast<unsigned int>(actual_extruders[copy_id]);
                        // resolved_extruder_overrides now returns 1-based filament IDs
                        // (matching the convention used by lt.extruders and by_extruder).
                        const unsigned int actual_filament = actual_extruder;
                        if (role == erSkinInfill) {
                            wall_filaments_by_copy[copy_id].emplace_back(actual_filament);
                        } else {
                            skeleton_filaments_by_copy[copy_id].emplace_back(actual_filament);
                            for (size_t extruder_idx = 0; extruder_idx + 1 < layer_tools.extruders.size(); ++extruder_idx) {
                                const unsigned int old_extruder = layer_tools.extruders[extruder_idx];
                                const unsigned int new_extruder = layer_tools.extruders[extruder_idx + 1];
                                if (old_extruder == actual_extruder &&
                                    wiping_extrusions.is_skeleton_flush_target(object, static_cast<unsigned int>(copy_id), old_extruder, new_extruder))
                                    // old_extruder / new_extruder are already 1-based (from lt.extruders),
                                    // no +1 offset is needed.
                                    skeleton_flush_pairs_by_copy[copy_id].emplace_back(old_extruder, new_extruder);
                            }
                        }
                    }
                }

                float resolved_skin_mm = 0.f;
                bool  found_pair = false;
                for (size_t copy_id = 0; copy_id < num_copies; ++copy_id) {
                    for (const auto& flush_pair : skeleton_flush_pairs_by_copy[copy_id]) {
                        float skin_mm = 0.f;
                        if (matrix_skin_mm(flush_pair.first, flush_pair.second, skin_mm)) {
                            resolved_skin_mm = std::max(resolved_skin_mm, skin_mm);
                            found_pair = true;
                        }
                    }

                    if (skeleton_flush_mode) {
                        std::vector<unsigned int> flush_source_filaments = wall_filaments_by_copy[copy_id];
                        append(flush_source_filaments, skeleton_filaments_by_copy[copy_id]);
                        if (flush_source_filaments.empty() && region_config.sparse_infill_filament.value > 0)
                            flush_source_filaments.emplace_back(static_cast<unsigned int>(region_config.sparse_infill_filament.value));
                        if (flush_source_filaments.empty()) {
                            if (region_config.wall_filament.value > 0)
                                flush_source_filaments.emplace_back(static_cast<unsigned int>(region_config.wall_filament.value));
                        }
                        sort_remove_duplicates(flush_source_filaments);

                        std::vector<std::pair<unsigned int, unsigned int>> planned_flush_pairs;
                        for (unsigned int source_filament : flush_source_filaments) {
                            if (source_filament == 0)
                                continue;
                            const unsigned int source_extruder = source_filament - 1;
                            for (size_t extruder_idx = 0; extruder_idx + 1 < layer_tools.extruders.size(); ++extruder_idx) {
                                if (layer_tools.extruders[extruder_idx] == source_extruder)
                                    planned_flush_pairs.emplace_back(source_filament, layer_tools.extruders[extruder_idx + 1] + 1);
                            }
                        }
                        sort_remove_duplicates(planned_flush_pairs);

                        for (const auto& flush_pair : planned_flush_pairs) {
                            float skin_mm = 0.f;
                            if (matrix_skin_mm(flush_pair.first, flush_pair.second, skin_mm)) {
                                resolved_skin_mm = std::max(resolved_skin_mm, skin_mm);
                                found_pair = true;
                            }
                        }
                    }

                }

                if (!found_pair || resolved_skin_mm <= 0.f)
                    continue;

                resolved_depths[layerm] = resolved_skin_mm;
            }
        }
    }

    const bool changed = resolved_depths != m_lockedzag_skin_infill_depths ||
                         !m_lockedzag_surface_skin_infill_depths.empty() ||
                         !m_layer_filament_wipe_packing_sparse_infill_densities.empty() ||
                         !m_layer_filament_wipe_packing_plain_infill_surfaces.empty() ||
                         !m_layer_filament_wipe_packing_infill_transitions.empty();
    m_lockedzag_skin_infill_depths = std::move(resolved_depths);
    m_lockedzag_surface_skin_infill_depths.clear();
    m_layer_filament_wipe_packing_sparse_infill_densities.clear();
    m_layer_filament_wipe_packing_plain_infill_surfaces.clear();
    m_layer_filament_wipe_packing_infill_transitions.clear();
    return changed;
}
void Print::rebuild_lockedzag_infill_after_skin_replan()
{
    const bool simplify_rebuilt_infill = no_wipe_tower_no_purge_mode_enabled(*this) ||
                                         flush_into_skeleton_packing_mode_enabled(*this);
    for (PrintObject* object : m_objects) {
        object->rebuild_lockedzag_infill_after_skin_replan();
        // Rebuilt infill bypasses the completed simplification step. Simplify
        // these new paths before the next skeleton purge allocation.
        if (simplify_rebuilt_infill)
            for (Layer* layer : object->layers())
                layer->simplify_infill_extrusion_path();
    }
}

//BBS
std::vector<size_t> Print::layers_sorted_for_object(float start, float end, std::vector<LayerPtrs> &layers_of_objects, std::vector<BoundingBox> &boundingBox_for_objects, std::vector<Points> &objects_instances_shift)
{
    std::vector<size_t> idx_of_object_sorted;
    size_t              idx = 0;
    for (const auto &object : m_objects) {
        idx_of_object_sorted.push_back(idx++);
        object->get_certain_layers(start, end, layers_of_objects, boundingBox_for_objects);
    }
    std::sort(idx_of_object_sorted.begin(), idx_of_object_sorted.end(),
              [boundingBox_for_objects](auto left, auto right) { return boundingBox_for_objects[left].area() > boundingBox_for_objects[right].area(); });

    objects_instances_shift.clear();
    objects_instances_shift.reserve(m_objects.size());
    for (const auto& object : m_objects)
        objects_instances_shift.emplace_back(object->get_instances_shift_without_plate_offset());

    return idx_of_object_sorted;
};

StringObjectException Print::sequential_print_clearance_valid(const Print &print, Polygons *polygons, std::vector<std::pair<Polygon, float>>* height_polygons)
{
    StringObjectException single_object_exception;
    auto print_config = print.config();
    Pointfs excluse_area_points = print_config.bed_exclude_area.values;
    Polygons exclude_polys;
    Polygon exclude_poly;
    const Vec3d print_origin = print.get_plate_origin();
    for (int i = 0; i < excluse_area_points.size(); i++) {
        auto pt = excluse_area_points[i];
        exclude_poly.points.emplace_back(scale_(pt.x() + print_origin.x()), scale_(pt.y() + print_origin.y()));
        if (i % 4 == 3) {  // exclude areas are always rectangle
            exclude_polys.push_back(exclude_poly);
            exclude_poly.points.clear();
        }
    }

    std::map<ObjectID, Polygon> map_model_object_to_convex_hull;
    struct print_instance_info
    {
        const PrintInstance *print_instance;
        BoundingBox    bounding_box;
        Polygon        hull_polygon;
        int                  object_index;
        double         arrange_score;
        double               height;
    };
    auto find_object_index = [](const Model& model, const ModelObject* obj) {
        for (int index = 0; index < model.objects.size(); index++)
        {
            if (model.objects[index] == obj)
                return index;
        }
        return -1;
    };

    auto [object_skirt_offset, _] = print.object_skirt_offset();
    std::vector<struct print_instance_info> print_instance_with_bounding_box;
    {
        // sequential_print_horizontal_clearance_valid
        Polygons convex_hulls_other;
        if (polygons != nullptr)
            polygons->clear();
        std::vector<size_t> intersecting_idxs;

        // Scaled model coordinates truncate to integers. A model exactly as
        // high as the nozzle must not round down into the short-object case.
        const double nozzle_height = scale_(print.config().nozzle_height.value);
        const auto below_nozzle = [nozzle_height](const PrintObject *object) {
            return std::max<double>(object->max_z(), object->height()) + SCALED_EPSILON < nozzle_height;
        };
        const bool all_objects_are_short = std::all_of(print.objects().begin(), print.objects().end(), below_nozzle);
        const float tip_distance = scale_(std::max(0.5f * MAX_OUTER_NOZZLE_DIAMETER, object_skirt_offset) - 0.1);
        // Per-object skirts, brims and generated support can extend outside the model hull.
        // Keep full clearance where the model alone cannot describe the footprint.
        const bool check_tips = !all_objects_are_short && nozzle_height > 0 &&
            print.config().print_sequence == PrintSequence::ByObject &&
            !(print.config().skirt_loops > 0 && print.config().skirt_type == stPerObject);
        Polygons tip_hulls;
        // Shrink the extruder_clearance_radius a tiny bit, so that if the object arrangement algorithm placed the objects
        // exactly by satisfying the extruder_clearance_radius, this test will not trigger collision.
        const float obj_distance = all_objects_are_short ? tip_distance : scale_(0.5 * print.config().extruder_clearance_radius.value + object_skirt_offset - 0.1);

        for (const PrintObject *print_object : print.objects()) {
            assert(! print_object->model_object()->instances.empty());
            assert(! print_object->instances().empty());
            ObjectID model_object_id = print_object->model_object()->id();
            auto it_convex_hull = map_model_object_to_convex_hull.find(model_object_id);
            // Get convex hull of all printable volumes assigned to this print object.
            ModelInstance *model_instance0 = print_object->model_object()->instances.front();
            if (it_convex_hull == map_model_object_to_convex_hull.end()) {
                // Calculate the convex hull of a printable object.
                // Grow convex hull with the clearance margin.
                // FIXME: Arrangement has different parameters for offsetting (jtMiter, limit 2)
                // which causes that the warning will be showed after arrangement with the
                // appropriate object distance. Even if I set this to jtMiter the warning still shows up.
                it_convex_hull = map_model_object_to_convex_hull.emplace_hint(it_convex_hull, model_object_id,
                            print_object->model_object()->convex_hull_2d(Geometry::assemble_transform(
                            { 0.0, 0.0, model_instance0->get_offset().z() }, model_instance0->get_rotation(), model_instance0->get_scaling_factor(), model_instance0->get_mirror())));
            }
            // Make a copy, so it may be rotated for instances.
            Polygon convex_hull0 = it_convex_hull->second;
            const double z_diff = Geometry::rotation_diff_z(model_instance0->get_rotation(), print_object->instances().front().model_instance->get_rotation());
            if (std::abs(z_diff) > EPSILON)
                convex_hull0.rotate(z_diff);
            const int object_index = find_object_index(print.model(), print_object->model_object());
            Polygons tip_offset;
            if (check_tips && object_index >= 0 && !print_object->has_brim() && !print_object->has_support_material())
                tip_offset = offset(convex_hull0, tip_distance, jtRound, scale_(0.1));
            // Now we check that no instance of convex_hull intersects any of the previously checked object instances.
            for (const PrintInstance &instance : print_object->instances()) {
                Polygon convex_hull_no_offset = convex_hull0, convex_hull;
                auto tmp = offset(convex_hull_no_offset, obj_distance, jtRound, scale_(0.1));
                if (!tmp.empty()) { // tmp may be empty due to clipper's bug, see STUDIO-2452
                    convex_hull = tmp.front();
                    // instance.shift is a position of a centered object, while model object may not be centered.
                    // Convert the shift from the PrintObject's coordinates into ModelObject's coordinates by removing the centering offset.
                    convex_hull.translate(instance.shift - print_object->center_offset());
                }
                convex_hull_no_offset.translate(instance.shift - print_object->center_offset());
                //juedge the exclude area
                if (!intersection(exclude_polys, convex_hull_no_offset).empty()) {
                    if (single_object_exception.string.empty()) {
                        single_object_exception.string = (boost::format(L("%1% is too close to exclusion area, there may be collisions when printing.")) %instance.model_instance->get_object()->name).str();
                        single_object_exception.object = instance.model_instance->get_object();
                    }
                    else {
                        single_object_exception.string += "\n"+(boost::format(L("%1% is too close to exclusion area, there may be collisions when printing.")) %instance.model_instance->get_object()->name).str();
                        single_object_exception.object = nullptr;
                    }
                    //if (polygons) {
                    //    intersecting_idxs.emplace_back(convex_hulls_other.size());
                    //}
                }

                if (check_tips) {
                    Polygon &tip = tip_hulls.emplace_back();
                    if (tip_offset.size() == 1) {
                        tip = tip_offset.front();
                        tip.translate(instance.shift - print_object->center_offset());
                    }
                }
                // if output needed, collect indices (inside convex_hulls_other) of intersecting hulls
                for (size_t i = 0; i < convex_hulls_other.size(); ++i) {
                    if (! intersection(convex_hulls_other[i], convex_hull).empty()) {
                        // Use the model order assigned to arrange_order below, not traversal order.
                        // Equal indices do not establish the order of two instances.
                        const auto &other = print_instance_with_bounding_box[i];
                        if (check_tips && other.object_index != object_index &&
                            !tip_hulls[i].empty() && !tip_hulls.back().empty()) {
                            const PrintObject *earlier = other.object_index < object_index ?
                                other.print_instance->print_object : print_object;
                            if (below_nozzle(earlier) &&
                                intersection(tip_hulls[i], tip_hulls.back()).empty())
                                continue;
                        }
                        bool has_exception = false;
                        if (single_object_exception.string.empty()) {
                            single_object_exception.string = (boost::format(L("%1% is too close to others, and collisions may be caused.")) %instance.model_instance->get_object()->name).str();
                            single_object_exception.object = instance.model_instance->get_object();
                            single_object_exception.type   = STRING_EXCEPT_TOO_CLOSE_TO_OTHERS;
                            has_exception                  = true;
                        }
                        else {
                            single_object_exception.string += "\n"+(boost::format(L("%1% is too close to others, and collisions may be caused.")) %instance.model_instance->get_object()->name).str();
                            single_object_exception.object = nullptr;
                            single_object_exception.type   = STRING_EXCEPT_TOO_CLOSE_TO_OTHERS; 
                            has_exception                  = true;
                        }

                        if (polygons) {
                            intersecting_idxs.emplace_back(i);
                            intersecting_idxs.emplace_back(convex_hulls_other.size());
                        }

                        if (has_exception) break;
                    }
                }
                struct print_instance_info print_info {&instance, convex_hull.bounding_box(), convex_hull};
                print_info.height = instance.print_object->height();
                print_info.object_index = object_index;
                print_instance_with_bounding_box.push_back(std::move(print_info));
                convex_hulls_other.emplace_back(std::move(convex_hull));
            }
        }
        if (!intersecting_idxs.empty()) {
            // use collected indices (inside convex_hulls_other) to update output
            std::sort(intersecting_idxs.begin(), intersecting_idxs.end());
            intersecting_idxs.erase(std::unique(intersecting_idxs.begin(), intersecting_idxs.end()), intersecting_idxs.end());
            for (size_t i : intersecting_idxs) {
                polygons->emplace_back(std::move(convex_hulls_other[i]));
            }
        }
    }

    // calc sort order
    double hc1              = scale_(print.config().extruder_clearance_height_to_lid); // height to lid
    double hc2              = scale_(print.config().extruder_clearance_height_to_rod); // height to rod
    double printable_height = scale_(print.config().printable_height);

#if 0 //do not sort anymore, use the order in object list
    auto bed_points = get_bed_shape(print_config);
    float bed_width = bed_points[1].x() - bed_points[0].x();
    // ???????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????
    float unsafe_dist = scale_(print_config.extruder_clearance_max_radius.value - print_config.extruder_clearance_radius.value);
    struct VecHash
    {
        size_t operator()(const Vec2i32 &n1) const
        {
            return std::hash<coord_t>()(int(n1(0) * 100 + 100)) + std::hash<coord_t>()(int(n1(1) * 100 + 100)) * 101;
        }
    };
    std::unordered_set<Vec2i32, VecHash> left_right_pair; // pairs in this vector must strictly obey the left-right order
    for (size_t i = 0; i < print_instance_with_bounding_box.size();i++) {
        auto &inst         = print_instance_with_bounding_box[i];
        inst.index         = i;
        Point pt           = inst.bounding_box.center();
        inst.arrange_score = pt.x() / 2 + pt.y(); // we prefer print row-by-row, so cost on x-direction is smaller
    }
    for (size_t i = 0; i < print_instance_with_bounding_box.size(); i++) {
        auto &inst         = print_instance_with_bounding_box[i];
        auto &l            = print_instance_with_bounding_box[i];
        for (size_t j = 0; j < print_instance_with_bounding_box.size(); j++) {
            if (j != i) {
                auto &r        = print_instance_with_bounding_box[j];
                auto ly1       = l.bounding_box.min.y();
                auto ly2       = l.bounding_box.max.y();
                auto ry1       = r.bounding_box.min.y();
                auto ry2       = r.bounding_box.max.y();
                auto lx1       = l.bounding_box.min.x();
                auto rx1       = r.bounding_box.min.x();
                auto lx2       = l.bounding_box.max.x();
                auto rx2       = r.bounding_box.max.x();
                auto inter_min = std::max(ly1, ry1);
                auto inter_max = std::min(ly2, ry2);
                auto inter_y   = inter_max - inter_min;

                // ??????y???????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????x?????????
                if (inter_y > scale_(0.5 * print.config().extruder_clearance_radius.value)) {
                    if (std::max(rx1 - lx2, lx1 - rx2) < unsafe_dist) {
                        if (lx1 > rx1) {
                            left_right_pair.insert({j, i});
                            BOOST_LOG_TRIVIAL(debug) << "in-a-row, print_instance " << r.print_instance->model_instance->get_object()->name << "(" << r.arrange_score << ")"
                                                     << " -> " << l.print_instance->model_instance->get_object()->name << "(" << l.arrange_score << ")";
                        } else {
                            left_right_pair.insert({i, j});
                            BOOST_LOG_TRIVIAL(debug) << "in-a-row, print_instance " << l.print_instance->model_instance->get_object()->name << "(" << l.arrange_score << ")"
                                                     << " -> " << r.print_instance->model_instance->get_object()->name << "(" << r.arrange_score << ")";
                        }
                    }
                }
                if (l.height > hc1 && r.height < hc1) {
                    // ????????????????????????????????????????????????
                    left_right_pair.insert({j, i});
                    BOOST_LOG_TRIVIAL(debug) << "height>hc1, print_instance " << r.print_instance->model_instance->get_object()->name << "(" << r.arrange_score << ")"
                                             << " -> " << l.print_instance->model_instance->get_object()->name << "(" << l.arrange_score << ")";
                }
                else if (l.height > hc2 && l.height > r.height && l.arrange_score<r.arrange_score) {
                    // ????????????????????????????????????????????????r???????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????
                    if (l.arrange_score < r.arrange_score)
                        l.arrange_score = r.arrange_score + 10;
                    BOOST_LOG_TRIVIAL(debug) << "height>hc2, print_instance " << inst.print_instance->model_instance->get_object()->name
                                             << ", right=" << r.print_instance->model_instance->get_object()->name << ", l.score: " << l.arrange_score
                                             << ", r.score: " << r.arrange_score;
                }
            }
        }
    }
    // ??????????????????????????????????????????????????????????????????
    // TODO ????????????????????????????????????????????????????????????????????????????????????????????????
    for (int k=0;k<5;k++)
    for (auto p : left_right_pair) {
        auto &l = print_instance_with_bounding_box[p(0)];
        auto &r = print_instance_with_bounding_box[p(1)];
        if(r.arrange_score<l.arrange_score)
            r.arrange_score = l.arrange_score + 10;
    }

    BOOST_LOG_TRIVIAL(debug) << "bed width: " << unscale_(bed_width) << ", unsafe_dist:" << unscale_(unsafe_dist) << ", height_to_lid: " << unscale_(hc1) << ", height_to_rod:" << unscale_(hc2) << ", final dependency:";
    for (auto p : left_right_pair) {
        auto &l         = print_instance_with_bounding_box[p(0)];
        auto &r         = print_instance_with_bounding_box[p(1)];
        BOOST_LOG_TRIVIAL(debug) << "print_instance " << I18N::translate(l.print_instance->model_instance->get_object()->name) << "(" << l.arrange_score << ")"
                                 << " -> " << I18N::translate(r.print_instance->model_instance->get_object()->name) << "(" << r.arrange_score << ")";
    }
    // sort the print instance
    std::sort(print_instance_with_bounding_box.begin(), print_instance_with_bounding_box.end(),
        [](print_instance_info& l, print_instance_info& r) {return l.arrange_score < r.arrange_score;});

    for (auto &inst : print_instance_with_bounding_box)
        BOOST_LOG_TRIVIAL(debug) << "after sorting print_instance " << inst.print_instance->model_instance->get_object()->name << ", score: " << inst.arrange_score
                                 << ", height:"<< inst.height;
#else
    // sort the print instance
    std::sort(print_instance_with_bounding_box.begin(), print_instance_with_bounding_box.end(),
        [](print_instance_info& l, print_instance_info& r) {return l.object_index < r.object_index;});

    for (auto &inst : print_instance_with_bounding_box)
        BOOST_LOG_TRIVIAL(debug) << "after sorting print_instance " << inst.print_instance->model_instance->get_object()->name << ", object_index: " << inst.object_index
                                 << ", height:"<< inst.height;

#endif
    // sequential_print_vertical_clearance_valid
    {
        // Ignore the last instance printed.
        //print_instance_with_bounding_box.pop_back();
        /*bool has_interlaced_objects = false;
        for (int k = 0; k < print_instance_count; k++)
        {
            auto inst = print_instance_with_bounding_box[k].print_instance;
            auto bbox = print_instance_with_bounding_box[k].bounding_box;
            auto iy1 = bbox.min.y();
            auto iy2 = bbox.max.y();

            for (int i = 0; i < k; i++)
            {
                auto& p = print_instance_with_bounding_box[i].print_instance;
                auto bbox2 = print_instance_with_bounding_box[i].bounding_box;
                auto py1 = bbox2.min.y();
                auto py2 = bbox2.max.y();
                auto inter_min = std::max(iy1, py1); // min y of intersection
                auto inter_max = std::min(iy2, py2); // max y of intersection. length=max_y-min_y>0 means intersection exists
                if (inter_max - inter_min > 0) {
                    has_interlaced_objects = true;
                    break;
                }
            }
            if (has_interlaced_objects)
                break;
        }*/

        // if objects are not overlapped on y-axis, they will not collide even if they are taller than extruder_clearance_height_to_rod
        int print_instance_count = print_instance_with_bounding_box.size();
        std::map<const PrintInstance*, std::pair<Polygon, float>> too_tall_instances;
        for (int k = 0; k < print_instance_count; k++)
        {
            auto inst = print_instance_with_bounding_box[k].print_instance;
            // ????????????????????????????????????????????????????????????????????????????????????????????????
            auto bbox = print_instance_with_bounding_box[k].bounding_box.inflated(-scale_(0.5 * print.config().extruder_clearance_radius.value));
            auto iy1 = bbox.min.y();
            auto iy2 = bbox.max.y();
            (const_cast<ModelInstance*>(inst->model_instance))->arrange_order = k+1;
            double height = (k == (print_instance_count - 1))?printable_height:hc1;
            /*if (has_interlaced_objects) {
                if ((k < (print_instance_count - 1)) && (inst->print_object->height() > hc2)) {
                    too_tall_instances[inst] = std::make_pair(print_instance_with_bounding_box[k].hull_polygon, unscaled<double>(hc2));
                }
            }
            else {
                if ((k < (print_instance_count - 1)) && (inst->print_object->height() > hc1)) {
                    too_tall_instances[inst] = std::make_pair(print_instance_with_bounding_box[k].hull_polygon, unscaled<double>(hc1));
                }
            }*/

            for (int i = k+1; i < print_instance_count; i++)
            {
                auto& p = print_instance_with_bounding_box[i].print_instance;
                auto bbox2 = print_instance_with_bounding_box[i].bounding_box;
                auto py1 = bbox2.min.y();
                auto py2 = bbox2.max.y();
                auto inter_min = std::max(iy1, py1); // min y of intersection
                auto inter_max = std::min(iy2, py2); // max y of intersection. length=max_y-min_y>0 means intersection exists
                if (inter_max - inter_min > 0) {
                    height = hc2;
                    break;
                }
            }
            if (height < inst->print_object->max_z())
                too_tall_instances[inst] = std::make_pair(print_instance_with_bounding_box[k].hull_polygon, unscaled<double>(height));
        }

        if (too_tall_instances.size() > 0) {
            //return {, inst->model_instance->get_object()};
            for (auto& iter: too_tall_instances) {
                if (single_object_exception.string.empty()) {
                    single_object_exception.string = (boost::format(L("%1% is too tall, and collisions will be caused.")) %iter.first->model_instance->get_object()->name).str();
                    single_object_exception.object = iter.first->model_instance->get_object();
                    single_object_exception.type   = STRING_EXCEPT_SEQ_PRINT_TOO_TALL;
                }
                else {
                    single_object_exception.string += "\n" + (boost::format(L("%1% is too tall, and collisions will be caused.")) %iter.first->model_instance->get_object()->name).str();
                    single_object_exception.object = nullptr;
                    single_object_exception.type   = STRING_EXCEPT_SEQ_PRINT_TOO_TALL;
                }
                if (height_polygons)
                    height_polygons->emplace_back(std::move(iter.second));
            }
        }
    }

    return single_object_exception;
}

// The mixed planner has already placed each deposited wall on the bed. Store
// plate-local meshes about the tower anchor so dragging and rotating stay editable.
std::shared_ptr<const WipeTowerPreview> MultiDiameter::execution_tower_preview(
    const TowerLayout& layout, const MultiDiameterTowerPlan& plan)
{
    WipeTowerPreview preview;
    preview.source = WipeTowerPreview::Source::Actual;
    preview.body_width = layout.width;
    preview.common_shell = plan.shell_slot != invalid_index;
    const Point translation = -scaled(layout.origin);
    const double angle = -Geometry::deg2rad(layout.rotation_degrees);
    preview.projected_area = plan.footprint;
    translate(preview.projected_area, translation);
    expolygons_rotate(preview.projected_area, angle);
    preview.deposited_footprint = Geometry::convex_hull(plan.footprint);
    preview.deposited_footprint.translate(translation);
    preview.deposited_footprint.rotate(angle);

    // Independent slots can have different wall heights. Build each wall stack
    // separately; a shared shell has a single stack around all the interior lanes.
    std::map<size_t, std::map<float, ExPolygons>> stacks;
    for (const TowerBand& band : plan.bands) {
        if (band.kind != TowerBandKind::OuterWall)
            continue;
        ExPolygons slice;
        if (band.brim_volume > 0.) {
            // Keep the first-layer adhesion mesh separate from the wall stack.
            // Filling its holes here would join independent slots and hide gaps.
            Polygons body, brim;
            for (const auto& part : band.paths)
                part.path.polygons_covered_by_width(part.kind == MultiDiameter::TowerPathKind::Brim ? brim : body, 0.f);
            slice = union_ex(body);
            auto adhesion = union_ex(brim);
            translate(adhesion, translation);
            expolygons_rotate(adhesion, angle);
            preview.brim_mesh.merge(TriangleMesh(slices_to_mesh({adhesion}, 0., {float(band.span.top_z)})));
            preview.brim_width = std::max(preview.brim_width, band.brim_width);
        } else {
            slice = band.area;
        }
        for (ExPolygon& shape : slice)
            shape.holes.clear();
        translate(slice, translation);
        expolygons_rotate(slice, angle);
        stacks[band.slot].emplace(float(band.span.top_z), std::move(slice));
    }
    for (auto& stack : stacks) {
        std::vector<float> grid;
        std::vector<ExPolygons> slices;
        for (auto& [z, slice] : stack.second) {
            grid.push_back(z);
            slices.emplace_back(std::move(slice));
        }
        preview.tower_mesh.merge(TriangleMesh(slices_to_mesh(slices, 0., grid)));
    }
    if (!preview.tower_mesh.empty()) {
        const auto bounds = preview.tower_mesh.bounding_box();
        preview.offset = bounds.min.head<2>();
        preview.size = bounds.size();
    }
    return std::make_shared<WipeTowerPreview>(std::move(preview));
}

void Print::update_execution_tower_preview(const MultiDiameter::PreparedExecutionInput* input)
{
    std::shared_ptr<const WipeTowerPreview> preview;
    if (input && input->has_model_plan()) {
        if (!input->tower_plan || input->tower_plan->bands.empty())
            preview = std::make_shared<WipeTowerPreview>();
        else if (input->tower_input)
            preview = MultiDiameter::execution_tower_preview(input->tower_input->layout, *input->tower_plan);
    }
    std::lock_guard<std::mutex> lock(state_mutex());
    m_outside_bed_tower_preview.reset();
    m_moved_tower_preview.reset();
    m_execution_tower_preview = std::move(preview);
}

std::shared_ptr<const WipeTowerPreview> Print::sliced_execution_tower_preview() const
{
    std::lock_guard<std::mutex> lock(state_mutex());
    return is_step_done_unguarded(psGCodeExport) ? m_execution_tower_preview : nullptr;
}

std::shared_ptr<const WipeTowerPreview> Print::measured_tower_preview() const
{
    std::lock_guard<std::mutex> lock(state_mutex());
    if (m_outside_bed_tower_preview) return m_outside_bed_tower_preview;
    return is_step_done_unguarded(psGCodeExport) ? m_execution_tower_preview : m_moved_tower_preview;
}

// Read after apply or worker completion. Keep the UI on the same layering decision
// as the slicer, including support roles, the wall filament and custom tool changes.
WipeTowerPolicy::Plate Print::wipe_tower_policy(bool mapping_pending) const
{
    using WipeTowerPolicy::Route;
    if (!is_multi_diameter_execution_candidate(m_config) || is_BBL_printer())
        return {};
    if (mapping_pending || m_objects.empty())
        return {Route::Pending};

    const bool mixed = uses_multi_diameter_execution();
    if (mixed) {
        if (const auto actual = measured_tower_preview()) {
            if (actual->body_width <= 0.)
                return {Route::NoTower};
            return {Route::Mixed, actual->common_shell};
        }
    }

    const auto *map = m_full_print_config.option<ConfigOptionInts>("filament_map");
    if (!map || !validate_complete_filament_map(map->values, m_config.filament_diameter.size(),
                                                m_config.nozzle_diameter.size()).empty())
        return {Route::Pending};
    if (!m_config.enable_prime_tower.value)
        return {Route::NoTower};
    if (!mixed)
        return {Route::Native};

    const auto physical = used_physical_extruders();
    if (physical.size() < 2 && !m_config.single_extruder_multi_material_priming.value)
        return {Route::NoTower};
    std::vector<unsigned> tools;
    for (unsigned id : physical) {
        if (id == 0 || id > map->size())
            return {Route::Pending};
        tools.push_back(id - 1);
    }
    return {Route::Mixed, MultiDiameter::common_tower_shell_category(m_config, std::move(tools)).has_value()};
}

std::shared_ptr<const WipeTowerPreview> Print::outside_bed_tower_preview() const
{
    std::lock_guard<std::mutex> lock(state_mutex());
    return m_outside_bed_tower_preview;
}

void Print::set_outside_bed_tower_preview(std::shared_ptr<const WipeTowerPreview> preview) const
{
    std::lock_guard<std::mutex> lock(state_mutex());
    if (!preview || !canceled())
        m_outside_bed_tower_preview = std::move(preview);
}

static Polygon placed_tower_footprint(const Print& print, const TriangleMesh& tower, const TriangleMesh& brim)
{
    Points points = tower.convex_hull().points;
    append(points, brim.convex_hull().points);
    Polygon footprint = Geometry::convex_hull(std::move(points));
    const PrintConfig& config = print.config();
    const int plate_index = print.get_plate_index();
    footprint.rotate(Geometry::deg2rad(config.wipe_tower_rotation_angle.value));
    footprint.translate(Point::new_scale(config.wipe_tower_x.get_at(plate_index), config.wipe_tower_y.get_at(plate_index)));
    return footprint;
}

static std::string prime_tower_outside_plate_message()
{
    return _u8L("The prime tower extends outside the printable area. Move it inside the plate or reduce its size.");
}

StringObjectException Print::validate_tower_on_plate(const Polygon& footprint) const
{
    if (footprint.empty() || diff(footprint, Polygon::new_scale(m_config.printable_area.values)).empty())
        return {};
    if (is_step_done(psWipeTower) && !m_wipe_tower_data.tool_changes.empty()) {
        // The native generator has already built its tower, including the brim.
        auto preview = std::make_shared<WipeTowerPreview>();
        preview->source = WipeTowerPreview::Source::Actual;
        const auto &mesh = m_wipe_tower_data.wipe_tower_mesh_data;
        if (mesh && !mesh->real_wipe_tower_mesh.empty()) {
            preview->tower_mesh = mesh->real_wipe_tower_mesh;
            preview->brim_mesh = mesh->real_brim_mesh;
        }
        preview->deposited_footprint = footprint;
        preview->deposited_footprint.translate(-Point::new_scale(m_config.wipe_tower_x.get_at(m_plate_index),
                                                                  m_config.wipe_tower_y.get_at(m_plate_index)));
        preview->deposited_footprint.rotate(-Geometry::deg2rad(m_config.wipe_tower_rotation_angle.value));
        if (preview->tower_mesh.empty() && !preview->deposited_footprint.empty())
            preview->tower_mesh = TriangleMesh(slices_to_mesh({{ExPolygon(preview->deposited_footprint)}}, 0.,
                {float(m_wipe_tower_data.height)}));
        if (!preview->tower_mesh.empty()) {
            const auto bounds = preview->tower_mesh.bounding_box();
            preview->offset = bounds.min.head<2>();
            preview->size = bounds.size();
            set_outside_bed_tower_preview(std::move(preview));
        }
    }
    return {prime_tower_outside_plate_message(), nullptr, "", STRING_EXCEPT_PRIME_TOWER_OUTSIDE_PLATE};
}

static bool plate_needs_tower_check(const Print& print)
{
    return (print.has_wipe_tower() || print.needs_timelapse_tower() ||
            (print.is_step_done(psWipeTower) && print.wipe_tower_data().single_color_time_flush)) &&
        (print.config().print_sequence != PrintSequence::ByObject || print.num_object_instances() == 1);
}

static WipeTowerPreviewInput applied_tower_preview_input(const Print& print)
{
    const PrintConfig& config = print.config();
    const int plate_index = print.get_plate_index();
    double height = 0., layer_height = std::numeric_limits<double>::max(), max_layer_height = 0.;
    const auto physical_set = print.used_physical_extruders();
    std::vector<unsigned> mixed_slots;
    const std::vector<unsigned int> physical_ids(physical_set.begin(), physical_set.end());
    std::vector<const ModelInstance*> stack_candidates;
    bool simple_stack = print.uses_multi_diameter_execution();
    std::map<unsigned int, double> physical_max_z;
    auto include_layer_height = [&](double value) {
        if (std::isfinite(value) && value > EPSILON) {
            layer_height = std::min(layer_height, value);
            max_layer_height = std::max(max_layer_height, value);
        }
    };
    for (const PrintObject* object : print.objects()) {
        if (object->has_support_material()) simple_stack = false;
        if (simple_stack)
            for (const auto& instance : object->instances())
                stack_candidates.push_back(instance.model_instance);
        const double object_height = unscaled<double>(object->max_z());
        height = std::max(height, object_height);
        include_layer_height(object->config().layer_height.value);
        std::vector<unsigned int> extruders = object->object_extruders();
        for (const PrintRegion& region : object->all_regions())
            region.collect_object_printing_extruders(print, extruders);
        for (const auto& range : object->model_object()->layer_config_ranges) {
            if (const auto* option = range.second.option("extruder"))
                if (option->getInt() > 0)
                    extruders.push_back(unsigned(option->getInt() - 1));
            if (const auto* option = range.second.option("layer_height"))
                include_layer_height(option->getFloat());
        }
        const auto& profile = object->model_object()->layer_height_profile.get();
        for (size_t i = 1; i < profile.size(); i += 2)
            include_layer_height(profile[i]);
        if (object->has_support_material()) {
            for (int id : {object->config().support_filament.value, object->config().support_interface_filament.value})
                if (id > 0)
                    extruders.push_back(unsigned(id - 1));
        }
        for (unsigned int& id : extruders) {
            ++id;
            if (id > config.filament_diameter.size())
                mixed_slots.push_back(id);
        }
        for (unsigned int id : expand_print_filament_usage(print, extruders).physical_filament_ids)
            physical_max_z[id] = std::max(physical_max_z[id], object_height);
    }
    include_layer_height(config.initial_layer_print_height.value);
    bool custom_toolchanges = false;
    const auto custom = print.model().plates_custom_gcodes.find(plate_index);
    if (custom != print.model().plates_custom_gcodes.end())
        for (const auto& item : custom->second.gcodes)
            custom_toolchanges |= item.type == CustomGCode::Type::ToolChange;
    if (!simple_stack) stack_candidates.clear();
    WipeTowerPreviewInput input{config, physical_ids.size(), layer_height, height, physical_ids};
    input.prepare_for_plate(print.full_print_config(), physical_max_z, max_layer_height, custom_toolchanges, stack_candidates, &print);
    input.set_mixed_sublayer_groups(print.full_print_config(), print.mixed_filament_manager(), mixed_slots);
    return input;
}

static std::shared_ptr<const WipeTowerPreview> estimated_tower_for_validation(const Print& print, const WipeTowerPreviewLookup& lookup)
{
    auto input = applied_tower_preview_input(print);
    return lookup ? lookup(std::move(input)) : std::make_shared<WipeTowerPreview>(input.estimate());
}

static std::optional<Polygon> wipe_tower_validation_footprint(const Print& print, const WipeTowerPreviewLookup& lookup = {})
{
    if (!plate_needs_tower_check(print) || print.uses_multi_diameter_execution())
        return Polygon{};
    if (print.is_step_done(psWipeTower)) {
        const auto& tower_data = print.wipe_tower_data();
        if (tower_data.tool_changes.empty())
            return Polygon{};
        if (tower_data.wipe_tower_mesh_data) {
            const auto& mesh = *tower_data.wipe_tower_mesh_data;
            return placed_tower_footprint(print, mesh.real_wipe_tower_mesh, mesh.real_brim_mesh);
        }
        // The legacy generators report the sliced brim corners in scene coordinates.
        Polygon footprint(print.first_layer_wipe_tower_corners(false));
        const Vec3d origin = print.get_plate_origin();
        footprint.translate(Point::new_scale(-origin.x(), -origin.y()));
        return footprint;
    }
    auto preview = estimated_tower_for_validation(print, lookup);
    if (!preview)
        return std::nullopt;
    return placed_tower_footprint(print, preview->tower_mesh, preview->brim_mesh);
}

std::string WipeTowerBedCheck::message() const
{
    if (state == State::Pending)
        return _u8L("Prime tower placement is awaiting confirmation.");
    if (state != State::Risk && state != State::Outside) return {};
    const auto mm = [](double value) { return Slic3r::format(value < 0.001 ? "%.6f" : "%.3f", value); };
    if (boundary == Boundary::Outline || boundary == Boundary::Exclusion) {
        const auto where = boundary == Boundary::Exclusion ? _u8L("an excluded area") : _u8L("a cutout in the plate");
        return Slic3r::format(state == State::Outside ?
            _u8L("The actual prime tower paths overlap %1% (X %2% mm, Y %3% mm). Move the tower.") :
            _u8L("The estimated prime tower may overlap %1% (X %2% mm, Y %3% mm). Slicing can continue."),
            where, mm(overlap_mm.x()), mm(overlap_mm.y()));
    }
    const auto edge = boundary == Boundary::Right ? _u8L("right edge (+X)") :
                      boundary == Boundary::Left  ? _u8L("left edge (-X)") :
                      boundary == Boundary::Back  ? _u8L("back edge (+Y)") : _u8L("front edge (-Y)");
    if (basis == Basis::Minimum) {
        // Never round a guaranteed lower bound upwards.
        const double scale = distance_mm < 0.001 ? 1.e6 : 1.e3;
        return Slic3r::format(_u8L("The minimum required prime tower extends past the %1% by at least %2% mm. Move the tower."),
                             edge, mm(std::floor(distance_mm * scale) / scale));
    }
    if (basis == Basis::Actual)
        return Slic3r::format(_u8L("The actual prime tower paths extend past the %1% by %2% mm. Move the tower."),
                             edge, mm(distance_mm));
    return Slic3r::format(basis == Basis::Expansion ?
        _u8L("After a tool change the prime tower may grow past the %1% by %2% mm. Slicing can continue.") :
        _u8L("The estimated prime tower may extend past the %1% by %2% mm. Slicing can continue."),
        edge, mm(distance_mm));
}

static Polygons tower_bed_exclusions(const Pointfs& points)
{
    Polygons exclusions;
    for (size_t i = 0; i + 4 <= points.size(); i += 4)
        exclusions.push_back(Polygon::new_scale({points[i], points[i + 1], points[i + 2], points[i + 3]}));
    return exclusions;
}

WipeTowerBedCheck WipeTowerPreview::check_bed(const PrintConfig& config, int plate) const
{
    using State = WipeTowerBedCheck::State;
    using Basis = WipeTowerBedCheck::Basis;
    using Boundary = WipeTowerBedCheck::Boundary;
    using MultiDiameter::TowerPlanning::meaningful_bed_overlap;
    if (source == Source::Empty) return {};
    if (source == Source::Pending || plate < 0 || config.wipe_tower_x.values.empty() ||
        config.wipe_tower_y.values.empty() || config.printable_area.values.size() < 3)
        return {State::Pending};
    // Both the bed and the configured anchor are plate-local. Do not apply the
    // scene origin, the arrangement margin or an extra brim here.
    const Vec2d anchor(config.wipe_tower_x.get_at(plate), config.wipe_tower_y.get_at(plate));
    const double angle = config.wipe_tower_rotation_angle.value;
    if (!anchor.allFinite() || !std::isfinite(angle)) return {State::Pending};
    const Polygon bed = Polygon::new_scale(config.printable_area.values);
    const BoundingBox bounds = get_extents(bed);
    const auto& points = config.bed_exclude_area.values;
    if (points.size() % 4 != 0 && !(points.size() == 1 && points.front().isZero())) return {State::Pending};
    const Polygons exclusions = tower_bed_exclusions(points);

    auto overrun = [&](const Polygon& hull, Basis basis) {
        const auto box = get_extents(hull);
        WipeTowerBedCheck check{basis == Basis::Minimum || basis == Basis::Actual ? State::Outside : State::Risk, basis};
        auto consider = [&](Boundary side, double distance) {
            if (distance > check.distance_mm) {
                check.boundary = side;
                check.distance_mm = distance;
            }
        };
        consider(Boundary::Left,  unscaled<double>(bounds.min.x() - box.min.x()));
        consider(Boundary::Right, unscaled<double>(box.max.x() - bounds.max.x()));
        consider(Boundary::Front, unscaled<double>(bounds.min.y() - box.min.y()));
        consider(Boundary::Back,  unscaled<double>(box.max.y() - bounds.max.y()));
        return check;
    };
    if (source == Source::MixedEstimate && !minimum_hull.empty()) {
        Polygon required = minimum_hull;
        required.rotate(Geometry::deg2rad(angle));
        required.translate(scaled(anchor));
        const auto check = overrun(required, Basis::Minimum);
        // A hull proves an extreme along an axis, never deposition in a recess.
        if (check.distance_mm > EPSILON) return check;
    }

    auto inspect = [&](const Polygon& hull, const ExPolygons& local, Basis basis) -> WipeTowerBedCheck {
        if (hull.empty()) return {State::Pending};
        const bool check_outline = !diff(hull, bed).empty();
        const bool check_exclusions = !exclusions.empty() && !intersection(Polygons{hull}, exclusions).empty();
        if (!check_outline && !check_exclusions) return {State::Fits, basis};

        // Only an ambiguous hull reaches the polygon operations on the deposited paths.
        ExPolygons area = local;
        if (area.empty()) {
            area = tower_mesh.horizontal_projection();
            if (!brim_mesh.empty()) append(area, brim_mesh.horizontal_projection());
        }
        if (area.empty()) return {State::Pending};
        expolygons_rotate(area, Geometry::deg2rad(angle));
        translate(area, scaled(anchor));
        WipeTowerBedCheck check = overrun(hull, basis);
        ExPolygons overlap;
        if (check_outline) overlap = diff_ex(area, ExPolygons{ExPolygon(bed)});
        if (!meaningful_bed_overlap(overlap)) {
            if (!check_exclusions) return {State::Fits, basis};
            overlap = intersection_ex(area, union_ex(exclusions));
            if (!meaningful_bed_overlap(overlap)) return {State::Fits, basis};
            check.boundary = Boundary::Exclusion;
            check.distance_mm = 0.;
        }
        check.overlap_mm = unscale(get_extents(overlap).size());
        return check;
    };

    const auto primary = inspect(footprint(angle, anchor), projected_area,
                                 source == Source::Actual ? Basis::Actual : Basis::Estimate);
    if (primary.state != State::Fits || source != Source::MixedEstimate || potential_area.empty()) return primary;
    return inspect(potential_footprint(angle, anchor), potential_area, Basis::Expansion);
}

std::shared_ptr<const WipeTowerRelocation> WipeTowerRelocation::find(const PrintConfig& config, int plate,
    const Vec3d& origin, const std::shared_ptr<const WipeTowerPreview>& actual, const Obstacles& obstacles)
{
    if (!actual || actual->source != WipeTowerPreview::Source::Actual || actual->projected_area.empty() ||
        !obstacles || actual->check_bed(config, plate).state != WipeTowerBedCheck::State::Outside)
        return {};

    const Vec2d from(config.wipe_tower_x.get_at(plate), config.wipe_tower_y.get_at(plate));
    const double angle = config.wipe_tower_rotation_angle.value;
    const Polygon hull = actual->footprint(angle);
    const Polygon bed = Polygon::new_scale(config.printable_area.values);
    Polygons blocked = tower_bed_exclusions(config.bed_exclude_area.values);
    const ExPolygons printable = diff_ex(Polygons{bed}, blocked);
    ExPolygons rotated = actual->projected_area;
    expolygons_rotate(rotated, Geometry::deg2rad(angle));

    // Most overruns need only a small translation. Project nearby source paths
    // on demand and exclude any blockers before asking for another position.
    const Point anchor = scaled(from);
    constexpr unsigned max_candidates = 4;
    for (unsigned attempt = 0; attempt < max_candidates; ++attempt) {
        const auto position = nearest_wipe_tower_position(hull, bed, blocked, anchor);
        if (!position || *position == anchor) return {};
        ExPolygons placed = rotated;
        translate(placed, *position);
        if (MultiDiameter::TowerPlanning::meaningful_bed_overlap(diff_ex(placed, printable))) return {};
        ExPolygons nearby;
        if (!obstacles(get_extents(placed), nearby)) return {};
        if (nearby.empty() || intersection_ex(placed, nearby).empty()) {
            Vec2d to = unscale(*position);
            if (position->x() == anchor.x()) to.x() = from.x();
            if (position->y() == anchor.y()) to.y() = from.y();
            return std::make_shared<WipeTowerRelocation>(WipeTowerRelocation{actual, plate, origin, angle, from, to});
        }
        for (const auto& obstacle : nearby)
            blocked.push_back(Geometry::convex_hull(obstacle.contour.points));
    }
    return {};
}

bool WipeTowerRelocation::matches(const Print& print) const
{
    const auto actual = preview.lock();
    const auto& config = print.config();
    return actual && actual == print.outside_bed_tower_preview() &&
        plate_index == print.get_plate_index() && plate_origin == print.get_plate_origin() &&
        rotation == config.wipe_tower_rotation_angle.value &&
        !config.wipe_tower_x.values.empty() && !config.wipe_tower_y.values.empty() &&
        from == Vec2d(config.wipe_tower_x.get_at(plate_index), config.wipe_tower_y.get_at(plate_index));
}

//BBS
static StringObjectException layered_print_cleareance_valid(const Print &print, StringObjectException *warning, Polygon tower_footprint)
{
    std::vector<const PrintInstance*> print_instances_ordered = sort_object_instances_by_model_order(print, true);
    if (print_instances_ordered.size() < 1)
        return {};

    auto print_config = print.config();
    Pointfs excluse_area_points = print_config.bed_exclude_area.values;
    Polygons exclude_polys;
    Polygon exclude_poly;
    const Vec3d print_origin = print.get_plate_origin();
    for (int i = 0; i < excluse_area_points.size(); i++) {
        auto pt = excluse_area_points[i];
        exclude_poly.points.emplace_back(scale_(pt.x() + print_origin.x()), scale_(pt.y() + print_origin.y()));
        if (i % 4 == 3) {  // exclude areas are always rectangle
            exclude_polys.push_back(exclude_poly);
            exclude_poly.points.clear();
        }
    }

    std::map<const PrintInstance*, Polygon> map_model_object_to_convex_hull;
    // sequential_print_horizontal_clearance_valid
    Polygons convex_hulls_other;
    const bool belt_machine = print.config().machine_is_belt;
    for (int k = 0; k < print_instances_ordered.size(); k++)
    {
        auto& inst = print_instances_ordered[k];
        auto it_convex_hull = map_model_object_to_convex_hull.find(inst);
        // Get convex hull of all printable volumes assigned to this print object.
        const ModelInstance* model_instance0 = inst->model_instance;
        if (it_convex_hull == map_model_object_to_convex_hull.end()) {
            // Calculate the convex hull of a printable object.
            auto convex_hull0 = inst->print_object->model_object()->convex_hull_2d(
                Geometry::assemble_transform(Vec3d::Zero(), model_instance0->get_rotation(), model_instance0->get_scaling_factor(), model_instance0->get_mirror()));

            double z_diff = Geometry::rotation_diff_z(model_instance0->get_rotation(), inst->model_instance->get_rotation());
            if (std::abs(z_diff) > EPSILON)
                convex_hull0.rotate(z_diff);

            // instance.shift is a position of a centered object, while model object may not be centered.
            // Conver the shift from the PrintObject's coordinates into ModelObject's coordinates by removing the centering offset.
            convex_hull0.translate(inst->shift - inst->print_object->center_offset());

            it_convex_hull = map_model_object_to_convex_hull.emplace_hint(it_convex_hull, inst, convex_hull0);
        }
        Polygon& convex_hull = it_convex_hull->second;
        Polygons convex_hulls_temp;
        convex_hulls_temp.push_back(convex_hull);
        if (!belt_machine && !intersection(convex_hulls_other, convex_hulls_temp).empty()) {
            if (warning) {
                warning->string = inst->model_instance->get_object()->name + L(" is too close to others, there may be collisions when printing.") + "\n";
                warning->object = inst->model_instance->get_object();
                warning->type   = STRING_EXCEPT_TOO_CLOSE_TO_OTHERS; 
            }
        }
        if (!intersection(exclude_polys, convex_hull).empty()) {
            StringObjectException exception;
            exception.string = inst->model_instance->get_object()->name + L(" is too close to exclusion area, there may be collisions when printing.") + "\n";
            exception.object = inst->model_instance->get_object();
            exception.type   = STRING_EXCEPT_SEQ_PRINT_EXCLUSION_AREA_CONFLICT;
            return exception;
        }
        convex_hulls_other.emplace_back(convex_hull);
    }

    Polygons convex_hulls_temp;
    if (!tower_footprint.empty()) {
        tower_footprint.translate(Point::new_scale(print_origin.x(), print_origin.y()));
        convex_hulls_temp.push_back(std::move(tower_footprint));
    }
    if (!intersection(convex_hulls_other, convex_hulls_temp).empty()) {
        if (warning) {
            warning->string += L("Prime Tower") + L(" is too close to others, and collisions may be caused.\n");
            warning->type = STRING_EXCEPT_TOO_CLOSE_TO_OTHERS;
        }
    }
    if (!intersection(exclude_polys, convex_hulls_temp).empty()) {
        /*if (warning) {
            warning->string += L("Prime Tower is too close to exclusion area, there may be collisions when printing.\n");
        }*/
        return {L("Prime Tower") + L(" is too close to exclusion area, and collisions will be caused.\n")};
    }

    return {};
}

//BBS: this function is used to check whether multi filament can be printed
StringObjectException Print::check_multi_filament_valid(const Print& print)
{
    const PrintConfig& print_config = print.config();
    const auto check_extruders = [&print_config](const std::vector<unsigned int>& extruders) {
        std::vector<std::string> filament_types;
        filament_types.reserve(extruders.size());
        for (const unsigned int extruder_idx : extruders)
            filament_types.push_back(print_config.filament_type.get_at(extruder_idx));
        return creality::Filament::check_multi_filaments_compatibility(filament_types);
    };

    bool compatible = true;
    if (print_config.print_sequence == PrintSequence::ByObject) {
        const size_t filament_count = print.mixed_filament_manager().total_filaments(print_config.filament_diameter.size());
        for (const PrintObject* object : print.objects()) {
            std::vector<unsigned int> extruders = object->object_extruders();
            for (const PrintRegion& region : object->all_regions())
                region.collect_object_printing_extruders(print, extruders);

            const ModelObject* model_object = object->model_object();
            for (const auto& layer_range : model_object->layer_config_ranges) {
                if (layer_range.second.has("extruder")) {
                    const int extruder = layer_range.second.option("extruder")->getInt();
                    if (extruder > 0 && size_t(extruder) <= filament_count)
                        extruders.emplace_back(static_cast<unsigned int>(extruder - 1));
                }
            }

            if (object->has_support_material()) {
                const auto append_support_extruder = [&extruders, filament_count](int extruder) {
                    if (extruder > 0 && size_t(extruder) <= filament_count)
                        extruders.emplace_back(static_cast<unsigned int>(extruder - 1));
                };
                append_support_extruder(object->config().support_filament.value);
                append_support_extruder(object->config().support_interface_filament.value);
            }

            sort_remove_duplicates(extruders);
            if (extruders.size() > 1 && !check_extruders(extruders)) {
                compatible = false;
                break;
            }
        }
    } else {
        // Creality: only check filaments used by the current plate.
        const std::vector<unsigned int> extruders = print.multi_filament_check_extruders();
        compatible = extruders.size() <= 1 || check_extruders(extruders);
    }

    if (!compatible)
        return { L("Can not print multiple filaments which have large difference of temperature together. Otherwise, the extruder and nozzle may be blocked or damaged during printing"), nullptr, "filament_type" };

    return {std::string()};
}

// Orca: this g92e0 regex is used copied from PrusaSlicer
// Matches "G92 E0" with various forms of writing the zero and with an optional comment.
boost::regex regex_g92e0 { "^[ \\t]*[gG]92[ \\t]*[eE](0(\\.0*)?|\\.0+)[ \\t]*(;.*)?$" };

// Precondition: Print::validate() requires the Print::apply() to be called its invocation.
//BBS: refine seq-print validation logic
StringObjectException Print::validate(StringObjectException *warning, Polygons* collison_polygons, std::vector<std::pair<Polygon, float>>* height_polygons) const
{
    return validate(warning, collison_polygons, height_polygons, false);
}

StringObjectException Print::validate(StringObjectException *warning, Polygons* collison_polygons,
                                     std::vector<std::pair<Polygon, float>>* height_polygons,
                                     bool before_filament_mapping) const
{
    return *try_validate(warning, collison_polygons, height_polygons, before_filament_mapping, {});
}

std::optional<StringObjectException> Print::try_validate(StringObjectException *warning, Polygons* collison_polygons,
                                     std::vector<std::pair<Polygon, float>>* height_polygons,
                                     bool before_filament_mapping, const WipeTowerPreviewLookup& lookup,
                                     WipeTowerBedCheck* tower_check) const
{
    bool tower_pending = false;
    WipeTowerBedCheck check;
    auto result = validate_impl(warning, collison_polygons, height_polygons, before_filament_mapping, lookup, tower_pending, check);
    if (tower_check) *tower_check = check;
    if (tower_pending) return std::nullopt;
    // The GUI has a dedicated notification. Synchronous clients, including
    // the CLI, receive the advisory alongside any unrelated validation warning.
    if (!tower_check && warning && result.string.empty() && check.state == WipeTowerBedCheck::State::Risk) {
        if (!warning->string.empty()) warning->string += "\n";
        warning->string += check.message();
    }
    return result;
}

StringObjectException Print::validate_impl(StringObjectException* warning, Polygons* collison_polygons,
    std::vector<std::pair<Polygon, float>>* height_polygons, bool before_filament_mapping,
    const WipeTowerPreviewLookup& lookup, bool& tower_pending, WipeTowerBedCheck& tower_check) const
{
    if (uses_per_object_sequential_layering())
        if (auto error = validate_sequential_tools(*this); !error.string.empty())
            return error;
    if (!before_filament_mapping && uses_multi_diameter_execution())
        if (auto error = MultiDiameter::validate_model_execution_mode(*this))
            return {L("Multi-diameter") + ": " + error->message};
    const size_t num_physical_filaments = m_config.filament_diameter.size();
    if (requires_double_wall_wall_loops(m_default_region_config.wall_loops.value,
                                       num_physical_filaments, m_mixed_filament_mgr))
        return {L(kDoubleWallWallLoopsValidationMessage), nullptr, "wall_loops", STRING_EXCEPT_PROCESS_PARAMETER_MUTEX};

    const bool has_double_wall_filament = has_public_double_wall_filament(num_physical_filaments, m_mixed_filament_mgr);
    if (has_double_wall_filament && m_default_object_config.wall_generator.value == PerimeterGeneratorType::Arachne)
        return {L(kDoubleWallWallGeneratorValidationMessage), nullptr, "wall_generator", STRING_EXCEPT_PROCESS_PARAMETER_MUTEX};

    const auto has_insufficient_double_wall_loops = [this, num_physical_filaments](const PrintRegion* region) {
        if (region == nullptr || region->config().wall_loops.value >= 2)
            return false;
        const MixedFilament* mixed = m_mixed_filament_mgr.mixed_filament_from_id(
            region->config().wall_filament.value, num_physical_filaments);
        const size_t total_filaments = m_mixed_filament_mgr.total_filaments(num_physical_filaments);
        return mixed != nullptr && !mixed->internal && mixed->is_available(num_physical_filaments) &&
            std::any_of(mixed->inner_wall_filaments.begin(), mixed->inner_wall_filaments.end(),
                        [total_filaments](unsigned int id) { return id >= 1 && id <= total_filaments; });
    };

    const ConfigOptionBool* mixed_sublayer =
        full_print_config().option<ConfigOptionBool>("enable_mixed_color_sublayer");
    const bool mixed_sublayer_enabled = mixed_sublayer != nullptr && mixed_sublayer->value && !uses_multi_diameter_execution();
    const double process_nozzle = is_multi_diameter_execution_candidate(m_config) ?
        primary_nozzle_diameter(m_full_print_config) : 0.;
    const bool skeleton_available = with_tower_skeleton_capability(m_config);
    for (const PrintObject* object : m_objects) {
        if (object == nullptr)
            continue;

        // Check authored heights before subdivision, even when all used nozzles are larger.
        // The final physical mapping and variable-height checks below still apply.
        if (process_nozzle > 0.) {
            const auto valid_height = [process_nozzle](double height) {
                return std::isfinite(height) && height > 0. && height <= process_nozzle + EPSILON;
            };
            const bool valid_first = valid_height(m_config.initial_layer_print_height.value);
            if (!valid_first || !valid_height(object->config().layer_height.value))
                return {Slic3r::format(_u8L("In multi-diameter mode, layer height and first layer height must both be greater than 0 and no more than %.2f mm."),
                                       process_nozzle), object, valid_first ? "layer_height" : "initial_layer_print_height"};
        }

        if (skeleton_available && object->config().flush_into_infill.value && object->config().flush_into_skeleton.value)
            return {L("Flush into infill and flush into skeleton cannot be enabled at the same time. Disable one of them before slicing."),
                    object->model_object(), "flush_into_skeleton", STRING_EXCEPT_PROCESS_PARAMETER_MUTEX};

        if (has_double_wall_filament && object->config().wall_generator.value == PerimeterGeneratorType::Arachne)
            return {L(kDoubleWallWallGeneratorValidationMessage), object->model_object(),
                    "wall_generator", STRING_EXCEPT_PROCESS_PARAMETER_MUTEX};

        if (const PrintObjectRegions* regions = object->shared_regions()) {
            for (const auto& range : regions->layer_ranges) {
                // Explicit volume/modifier roles remain relevant without paint.
                for (const auto& volume_region : range.volume_regions)
                    if (has_insufficient_double_wall_loops(volume_region.region))
                        return {L(kDoubleWallWallLoopsValidationMessage), object->model_object(),
                                "wall_loops", STRING_EXCEPT_PROCESS_PARAMETER_MUTEX};

                // Painted regions are generated for every color/parent pair.
                // Only inspect a pair whose source model part actually uses that
                // color; a different part may legitimately retain one wall.
                for (const auto& painted_region : range.painted_regions) {
                    if (!has_insufficient_double_wall_loops(painted_region.region))
                        continue;
                    int parent = painted_region.parent;
                    for (size_t depth = 0; depth < range.volume_regions.size() &&
                         parent >= 0 && size_t(parent) < range.volume_regions.size(); ++depth) {
                        const auto& source = range.volume_regions[size_t(parent)];
                        if (source.model_volume == nullptr)
                            break;
                        if (source.model_volume->is_model_part()) {
                            const auto& states = source.model_volume->mmu_segmentation_facets.get_data().used_states;
                            if (painted_region.extruder_id < states.size() && states[painted_region.extruder_id])
                                return {L(kDoubleWallWallLoopsValidationMessage), object->model_object(),
                                        "wall_loops", STRING_EXCEPT_PROCESS_PARAMETER_MUTEX};
                            break;
                        }
                        if (!source.model_volume->is_modifier())
                            break;
                        parent = source.parent;
                    }
                }
            }
        }

        bool scarf_enabled = false;
        for (const PrintRegion& region : object->all_regions()) {
            // Inspect effective region settings, including object/volume/layer
            // overrides, before either GUI or CLI slicing reaches G-code export.
            if (m_config.enable_arc_fitting.value && region.config().smooth_speed_discontinuity_area.value)
                return {L("Arc fitting and smooth speed discontinuity area cannot be enabled at the same time. Disable one of them before slicing."),
                        object->model_object(), "smooth_speed_discontinuity_area", STRING_EXCEPT_PROCESS_PARAMETER_MUTEX};
            scarf_enabled |= region.config().seam_slope_type.value != SeamScarfType::None;
        }

        std::vector<std::string> active_modes;
        if (m_config.spiral_mode.value)
            active_modes.emplace_back(L("Spiral vase"));
        if (object->config().zaa_enabled.value)
            active_modes.emplace_back(L("Z contouring"));
        if (scarf_enabled)
            active_modes.emplace_back(L("Scarf joint seam (beta)"));
        if (mixed_sublayer_enabled)
            active_modes.emplace_back(L("Mixed color sublayer"));
        if (active_modes.size() <= 1)
            continue;

        std::string modes_text;
        for (const std::string& mode : active_modes) {
            if (!modes_text.empty())
                modes_text += ", ";
            modes_text += mode;
        }
        return {L("The following process modes cannot be enabled together for the same object: ") + modes_text,
                object->model_object(), "", STRING_EXCEPT_PROCESS_PARAMETER_MUTEX};
    }

    std::vector<std::string> physical_filament_types;
    physical_filament_types.reserve(num_physical_filaments);
    for (size_t index = 0; index < num_physical_filaments; ++index)
        physical_filament_types.emplace_back(m_config.filament_type.get_at(index));

    auto validate_mixed = [this, num_physical_filaments, &physical_filament_types]
                          (unsigned int filament_id, const ModelObject *model_object = nullptr) {
        const MixedFilament *mixed = m_mixed_filament_mgr.mixed_filament_from_id(filament_id, num_physical_filaments);
        if (mixed == nullptr)
            return StringObjectException{};
        if (!m_mixed_filament_mgr.is_available(filament_id, num_physical_filaments))
            return StringObjectException{MixedFilament::unavailable_message(), model_object};
        if (mixed->has_type_mismatch(physical_filament_types))
            return StringObjectException{
                L("Filaments of different types cannot be mixed for printing. Please handle the mixed filaments marked with ! in the filament list on the right."),
                model_object};
        return StringObjectException{};
    };

    // Validate retained virtual IDs before any tool collection or geometry
    // processing. This covers object/volume/layer-role assignments and custom
    // tool changes collected by object_used_extruders().
    for (const unsigned int extruder_id : this->object_used_extruders()) {
        StringObjectException error = validate_mixed(extruder_id + 1);
        if (!error.string.empty())
            return error;
    }

    // Painted facet states are persistent model data and may reference a
    // retained missing slot even when no region config currently selects it.
    for (const PrintObject *object : m_objects) {
        if (active_texture_mapping_object_zone(*object->model_object(), texture_mapping_manager()) != nullptr)
            continue; // Target color availability was checked by Print::apply.
        for (const ModelVolume *volume : object->model_object()->volumes) {
            const std::vector<bool> &used_states = volume->mmu_segmentation_facets.get_data().used_states;
            for (size_t filament_id = 1; filament_id < used_states.size(); ++filament_id) {
                if (!used_states[filament_id])
                    continue;
                StringObjectException error = validate_mixed(unsigned(filament_id), object->model_object());
                if (!error.string.empty())
                    return error;
            }
        }
    }

    std::vector<unsigned int> extruders = this->extruders();

    if (m_objects.empty())
        return {std::string()};

    if (extruders.empty())
        return { L("No extrusions under current settings.") };

    if (extruders.size() > 1) {
        auto ret = check_multi_filament_valid(*this);
        if (!ret.string.empty())
        {
            ret.type = STRING_EXCEPT_FILAMENTS_DIFFERENT_TEMP;
            return ret;
        }
    }

    // Imported projects and non-UI callers must obey the same compatibility rules.
    if (m_config.timelapse_type == TimelapseType::tlSmooth) {
        if (m_config.spiral_mode.value)
            return {L("Smooth timelapse is not compatible with spiral vase mode. Please switch timelapse to traditional mode or disable spiral vase mode."),
                    nullptr, "timelapse_type"};
        if (m_config.wipe_tower_no_sparse_layers.value)
            return {L("Smooth timelapse needs a prime tower on every layer. Please disable \"No sparse layers\" or switch timelapse to traditional mode."),
                    nullptr, "wipe_tower_no_sparse_layers"};
    }

    Polygon tower_footprint;
    if (uses_multi_diameter_execution()) {
        const bool needs_check = plate_needs_tower_check(*this);
        if (needs_check && before_filament_mapping) {
            tower_check.state = WipeTowerBedCheck::State::Pending;
        } else if (needs_check) {
            auto preview = measured_tower_preview();
            if (!preview) preview = estimated_tower_for_validation(*this, lookup);
            if (!preview) {
                tower_check.state = WipeTowerBedCheck::State::Pending;
                tower_pending = true;
                return {};
            }
            tower_check = preview->check_bed(m_config, get_plate_index());
            if (tower_check.state == WipeTowerBedCheck::State::Outside)
                return {tower_check.message(), nullptr, "", STRING_EXCEPT_PRIME_TOWER_OUTSIDE_PLATE};
        }
    } else {
        auto footprint = wipe_tower_validation_footprint(*this, lookup);
        if (!footprint) {
            tower_pending = true;
            return {};
        }
        tower_footprint = std::move(*footprint);
        auto tower_error = validate_tower_on_plate(tower_footprint);
        if (!tower_error.string.empty())
            return tower_error;
    }

    if (m_config.print_sequence == PrintSequence::ByObject) {
        if (m_config.timelapse_type == TimelapseType::tlSmooth) {
            StringObjectException except;
            except.string  = L("Smooth mode of timelapse is not supported when \"by object\" sequence is enabled.");
            except.opt_key = "timelapse_type";
            except.type   = STRING_EXCEPT_TIMELAPSE_SMOOTH_WITH_BY_OBJECT;
            return except;
        }

        //BBS: refine seq-print validation logic
        auto ret = sequential_print_clearance_valid(*this, collison_polygons, height_polygons);
        if (!ret.string.empty()) {
            ret.type = STRING_EXCEPT_OBJECT_COLLISION_IN_SEQ_PRINT;
            return ret;
        }
    }
    else {
        //BBS
        auto ret = layered_print_cleareance_valid(*this, warning, std::move(tower_footprint));
        if (!ret.string.empty()) {
            ret.type = STRING_EXCEPT_OBJECT_COLLISION_IN_LAYER_PRINT;
            return ret;
        }
    }

    if (m_config.spiral_mode) {
        if (auto error = validate_spiral_vase(*this); !error.string.empty())
            return error;
    }

    // Cache of layer height profiles for checking:
    // 1) Whether all layers are synchronized if printing with wipe tower and / or unsynchronized supports.
    // 2) Whether layer height is constant for Organic supports.
    // 3) Whether build volume Z is not violated.
    std::vector<std::vector<coordf_t>> layer_height_profiles;
    auto layer_height_profile = [this, &layer_height_profiles](const size_t print_object_idx) -> const std::vector<coordf_t>& {
        const PrintObject       &print_object = *m_objects[print_object_idx];
        if (layer_height_profiles.empty())
            layer_height_profiles.assign(m_objects.size(), std::vector<coordf_t>());
        std::vector<coordf_t>   &profile      = layer_height_profiles[print_object_idx];
        if (profile.empty())
            profile = print_object.slicing_layer_height_profile();
        return profile;
    };

    // Checks that the print does not exceed the max print height
    for (size_t print_object_idx = 0; print_object_idx < m_objects.size(); ++ print_object_idx) {
        const PrintObject &print_object = *m_objects[print_object_idx];
        //FIXME It is quite expensive to generate object layers just to get the print height!
        const auto &profile = layer_height_profile(print_object_idx);
        if (auto error = layer_range_height_error(print_object, profile); !error.empty())
            return {error, print_object.model_object(), "layer_height"};
        if (auto layers = generate_object_layers(print_object.slicing_parameters(), profile, print_object.config().precise_z_height.value);
            !layers.empty() && layers.back() > this->config().printable_height + EPSILON && this->config().machine_is_belt == false) {
            StringObjectException except;
            const bool object_exceeds_height =
                0.5 * (layers[layers.size() - 2] + layers.back()) > this->config().printable_height + EPSILON;
            except.string = object_exceeds_height ?
                Slic3r::format(_u8L("The object %1% exceeds the maximum build volume height."), print_object.model_object()->name) :
                Slic3r::format(_u8L("While the object %1% itself fits the build volume, its last layer exceeds the maximum build volume height."), print_object.model_object()->name) +
                " " + _u8L("You might want to reduce the size of your model or change current print settings and retry.");
            except.object = print_object.model_object();
            except.type   = object_exceeds_height ? STRING_EXCEPT_BUILD_VOLUME_HEIGHT_EXCEEDED : STRING_EXCEPT_LAST_LAYER_EXCEEDS_BUILD_VOLUME;
            return except;
        }
    }

    // Some of the objects has variable layer height applied by painting or by a table.
    bool has_custom_layering = std::find_if(m_objects.begin(), m_objects.end(), 
        [](const PrintObject *object) { return object->model_object()->has_custom_layering(); }) 
        != m_objects.end();

    // Custom layering is not allowed for tree supports as of now.
    for (size_t print_object_idx = 0; print_object_idx < m_objects.size(); ++print_object_idx) {
        PrintObject& print_object               = *m_objects[print_object_idx];
        print_object.has_variable_layer_heights = false;
        // use TreeHybrid as default
        if (print_object.has_support_material() && is_tree(print_object.config().support_type.value) &&
             print_object.model_object()->has_custom_layering()) {
            if (const std::vector<coordf_t>& layers = layer_height_profile(print_object_idx); !layers.empty())
                if (!check_object_layers_fixed(print_object.slicing_parameters(), layers)) {
                    print_object.has_variable_layer_heights = true;
                    BOOST_LOG_TRIVIAL(warning) << "print_object: " << print_object.model_object()->name
                                               << " has_variable_layer_heights: " << print_object.has_variable_layer_heights;
                    if (print_object.config().support_style.value == smsTreeOrganic) {
                        StringObjectException except;
                        except.string  = _u8L("Variable layer height is not supported with Organic supports.");
                        except.opt_key = "support_style";
                        except.object = print_object.model_object();
                        except.type   = STRING_EXCEPT_ORGANIC_SUPPORT_VARIABLE_LAYER_UNSUPPORTED;
                        return except;
                    }
                }
        }
    }

    for (size_t print_object_idx = 0; print_object_idx < m_objects.size(); ++print_object_idx)
        if (const PrintObject& print_object = *m_objects[print_object_idx];
            // use TreeHybrid as default
            print_object.has_support_material() && is_tree(print_object.config().support_type.value) &&
            (print_object.config().support_style.value == smsTreeOrganic) && print_object.config().overhang_optimization.value) {
            if (const std::vector<coordf_t>& layers = layer_height_profile(print_object_idx); !layers.empty())
                {
                    StringObjectException except;
                    except.string  = _u8L("Overhang Optimization is not supported with Organic supports.");
                    except.opt_key = "overhang_optimization";
                    except.object = print_object.model_object();
                    except.type   = STRING_EXCEPT_ORGANIC_SUPPORT_OVERHANG_OPT_UNSUPPORTED;
                    return except;
                }
        }

    // Prepared execution validates independent tower bands against actual Z.
    // Legacy tower checks remain scoped to the legacy output route.
    const bool planned_tower = MultiDiameter::uses_adhesion_plan(*this);
    const bool supports_mixed_nozzle_tower = planned_tower || (!is_BBL_printer() &&
        m_machine_vender->is_firmwaresoft_mm_printer() && m_config.support_filament_nozzle_mapping.value &&
        !m_config.single_extruder_multi_material_priming.value);

    if (!planned_tower && this->has_wipe_tower() && !m_objects.empty()) {
        // Make sure all extruders use same diameter filament and have the same nozzle diameter
        // EPSILON comparison is used for nozzles and 10 % tolerance is used for filaments
        double first_nozzle_diam        = get_physical_nozzle_diameter(m_config, extruders.front());
        double first_filament_diam      = m_config.filament_diameter.get_at(extruders.front());
        bool   mixed_nozzle_or_filament = false;
        for (const auto& extruder_idx : extruders) {
            double nozzle_diam   = get_physical_nozzle_diameter(m_config, extruder_idx);
            double filament_diam = m_config.filament_diameter.get_at(extruder_idx);
            bool   nozzle_diff   = nozzle_diam - EPSILON > first_nozzle_diam || nozzle_diam + EPSILON < first_nozzle_diam;
            bool   filament_diff = std::abs((filament_diam - first_filament_diam) / first_filament_diam) > 0.1;
            mixed_nozzle_or_filament |= ((!supports_mixed_nozzle_tower && nozzle_diff) || filament_diff);
        }
        if (mixed_nozzle_or_filament && warning) {
            warning->string  = L("Wipe towers with different specifications are an experimental feature. Use with caution.");
            warning->opt_key = "enable_prime_tower";
            // A warning must not skip the remaining layer-height and extrusion checks.
        }

        if (! m_config.use_relative_e_distances) {
            StringObjectException except;
            except.string  = L("The Wipe Tower is currently only supported with the relative extruder addressing (use_relative_e_distances=1).");
            except.opt_key = "use_relative_e_distances";
            except.type   = STRING_EXCEPT_WIPE_TOWER_RELATIVE_ADDRESSING_REQUIRED;
            return except;
        }

        if (m_config.ooze_prevention && m_config.single_extruder_multi_material) {
            StringObjectException except;
            except.string  = L("Ooze prevention is only supported with the wipe tower when 'single_extruder_multi_material' is off.");
            except.opt_key = "single_extruder_multi_material";
            except.type   = STRING_EXCEPT_WIPE_TOWER_OOZE_PREVENTION_UNSUPPORTED;
            return except;
        }
            
#if 0
        if (m_config.gcode_flavor != gcfRepRapSprinter && m_config.gcode_flavor != gcfRepRapFirmware &&
            m_config.gcode_flavor != gcfRepetier && m_config.gcode_flavor != gcfMarlinLegacy && m_config.gcode_flavor != gcfMarlinFirmware)
            return { L("The prime tower is currently only supported for the Marlin, RepRap/Sprinter, RepRapFirmware and Repetier G-code flavors.")};

        if ((m_config.print_sequence == PrintSequence::ByObject) && extruders.size() > 1)
            return { L("The prime tower is not supported in \"By object\" print."), nullptr, "enable_prime_tower" };

        // BBS: When prime tower is on, object layer and support layer must be aligned. So support gap should be multiple of object layer height.
        for (size_t i = 0; i < m_objects.size(); i++) {
            const PrintObject* object = m_objects[i];
            const SlicingParameters& slicing_params = object->slicing_parameters();
            if (object->config().adaptive_layer_height) {
                return  { L("The prime tower is not supported when adaptive layer height is on. It requires that all objects have the same layer height."), object, "adaptive_layer_height" };
            }

            if (!object->config().enable_support)
                continue;

            double gap_layers = slicing_params.gap_object_support / slicing_params.layer_height;
            if (gap_layers - (int)gap_layers > EPSILON) {
                return  { L("The prime tower requires \"support gap\" to be multiple of layer height"), object };
            }
        }
#endif

        if (m_objects.size() > 1) {
            const SlicingParameters &slicing_params0 = m_objects.front()->slicing_parameters();
            size_t                  tallest_object_idx = 0;
            for (size_t i = 1; i < m_objects.size(); ++ i) {
                const PrintObject       *object         = m_objects[i];
                const SlicingParameters &slicing_params = object->slicing_parameters();
                if (std::abs(slicing_params.first_print_layer_height - slicing_params0.first_print_layer_height) > EPSILON ||
                    std::abs(slicing_params.layer_height             - slicing_params0.layer_height            ) > EPSILON) {
                    StringObjectException except;
                    except.string  = L("The prime tower requires that all objects have the same layer heights");
                    except.object  = object;
                    except.opt_key = "initial_layer_print_height";
                    except.type    = STRING_EXCEPT_PRIME_TOWER_LAYER_HEIGHT_MISMATCH;
                    return except;
                }
                if (slicing_params.raft_layers() != slicing_params0.raft_layers()) {
                    StringObjectException except;
                    except.string  = L("The prime tower requires that all objects are printed over the same number of raft layers");
                    except.object  = object;
                    except.opt_key = "raft_layers";
                    except.type    = STRING_EXCEPT_PRIME_TOWER_RAFT_LAYER_MISMATCH;
                    return except;
                }
                // BBS: support gap can be multiple of object layer height, remove _L()
#if 0
                if (slicing_params0.gap_object_support != slicing_params.gap_object_support ||
                    slicing_params0.gap_support_object != slicing_params.gap_support_object)
                    return  {("The prime tower is only supported for multiple objects if they are printed with the same support_top_z_distance"), object};
#endif
                if (!equal_layering(slicing_params, slicing_params0, !supports_mixed_nozzle_tower)) {
                    StringObjectException except;
                    except.string  = L("The prime tower requires that all objects are sliced with the same layer heights.");
                    except.opt_key = "layer_height";
                    except.object = object;
                    except.type   = STRING_EXCEPT_PRIME_TOWER_LAYER_HEIGHT_MISMATCH;
                    return except;
                }
                if (has_custom_layering) {
                    auto &lh         = layer_height_profile(i);
                    auto &lh_tallest = layer_height_profile(tallest_object_idx);
                    if (*(lh.end() - 2) > *(lh_tallest.end() - 2))
                        tallest_object_idx = i;
                }
            }

            // BBS: remove obsolete logics and _L()
            if (has_custom_layering) {
                std::vector<std::vector<coordf_t>> layer_z_series;
                layer_z_series.assign(m_objects.size(), std::vector<coordf_t>());
               
                for (size_t idx_object = 0; idx_object < m_objects.size(); ++idx_object) {
                    layer_z_series[idx_object] = generate_object_layers(m_objects[idx_object]->slicing_parameters(), layer_height_profiles[idx_object], m_objects[idx_object]->config().precise_z_height.value);
                }

                for (size_t idx_object = 0; idx_object < m_objects.size(); ++idx_object) {
                    if (idx_object == tallest_object_idx) continue;
                    // Check that the layer height profiles are equal. This will happen when one object is
                    // a copy of another, or when a layer height modifier is used the same way on both objects.
                    // The latter case might create a floating point inaccuracy mismatch, so compare
                    // element-wise using an epsilon check.
                    size_t         i   = 0;
                    const coordf_t eps = 0.5 * EPSILON; // layers closer than EPSILON will be merged later. Let's make
                    // this check a bit more sensitive to make sure we never consider two different layers as one.
                    while (i < layer_z_series[idx_object].size() && i < layer_z_series[tallest_object_idx].size()) {
                        // BBS: remove the break condition, because a variable layer height object and a new object will not be checked when slicing
                        //if (i % 2 == 0 && layer_height_profiles[tallest_object_idx][i] > layer_height_profiles[idx_object][layer_height_profiles[idx_object].size() - 2])
                        //    break;
                        if (std::abs(layer_z_series[idx_object][i] - layer_z_series[tallest_object_idx][i]) > eps)
                            {
                                StringObjectException except;
                                except.string = L("The prime tower is only supported if all objects have the same variable layer height");
                                except.type   = STRING_EXCEPT_PRIME_TOWER_VARIABLE_LAYER_MISMATCH;
                                return except;
                            }
                        ++i;
                    }
                }
            }
        }
    }

	{
		// Find the smallest used nozzle diameter and the number of unique nozzle diameters.
		double min_nozzle_diameter = std::numeric_limits<double>::max();
		double max_nozzle_diameter = 0;
		for (unsigned int extruder_id : extruders) {
            // TODO: ??????????????????????????????????????????????????????????????????????????????
			double dmr = get_physical_nozzle_diameter(m_config, extruder_id);
			min_nozzle_diameter = std::min(min_nozzle_diameter, dmr);
			max_nozzle_diameter = std::max(max_nozzle_diameter, dmr);
		}

        const bool mixed_nozzle_diameters = max_nozzle_diameter - min_nozzle_diameter > EPSILON;
        if (!before_filament_mapping && mixed_nozzle_diameters && this->has_wipe_tower() && !supports_mixed_nozzle_tower) {
            return {L("The prime tower does not yet support mixed nozzle diameters. Disable the prime tower or use matching nozzles.")};
        }

        // BBS: remove L()
#if 0
        // We currently allow one to assign extruders with a higher index than the number
        // of physical extruders the machine is equipped with, as the Printer::apply() clamps them.
        unsigned int total_extruders_count = m_config.nozzle_diameter.size();
        for (const auto& extruder_idx : extruders)
            if ( extruder_idx >= total_extruders_count )
                return ("One or more object were assigned an extruder that the printer does not have.");
#endif

        auto validate_width = [](const FlowWidthConfig &input, double height, const PrintObject *object) -> StringObjectException {
            switch (input.validate(height)) {
            case FlowWidthError::TooSmall: return {L("Too small line width"), object, input.source_key};
            case FlowWidthError::TooLarge: return {L("Too large line width"), object, input.source_key};
            default: return {};
            }
        };
        for (PrintObject *object : m_objects) {
            if (object->has_support_material()) {
                // GUI preflight may still replace the mapping in the grouping dialog.
                if (!before_filament_mapping && mixed_nozzle_diameters &&
                    !MultiDiameter::uses_support_merge_plan(*object) &&
                    (object->config().support_filament == 0 || object->config().support_interface_filament == 0)) {
                    return {L("Support filament must be assigned to an explicit nozzle when mixed nozzle diameters are used."),
                            object, "support_filament"};
                }
                // BBS: remove useless logics and L()
#if 0
				if ((object->config().support_filament == 0 || object->config().support_interface_filament == 0) && max_nozzle_diameter - min_nozzle_diameter > EPSILON) {
                    // The object has some form of support and either support_filament or support_interface_filament
                    // will be printed with the current tool without a forced tool change. Play safe, assert that all object nozzles
                    // are of the same diameter.
                    return {("Printing with multiple extruders of differing nozzle diameters. "
                           "If support is to be printed with the current filament (support_filament == 0 or support_interface_filament == 0), "
                           "all nozzles have to be of the same diameter."), object, "support_filament"};
                }
#endif

                // BBS
#if 0
                if (this->has_wipe_tower() && object->config().independent_support_layer_height) {
                    return {L("The prime tower requires that support has the same layer height with object."), object, "support_filament"};
                }
#endif

                // Prusa: Fixing crashes with invalid tip diameter or branch diameter
                // https://github.com/prusa3d/PrusaSlicer/commit/96b3ae85013ac363cd1c3e98ec6b7938aeacf46d
                // use TreeHybrid as default
                if (is_tree(object->config().support_type.value) && (object->config().support_style == smsTreeOrganic)) {
                    // Flow widths depend on the final physical-nozzle mapping.
                    if (!before_filament_mapping) {
                        float extrusion_width;
                        try {
                            extrusion_width = std::min(support_material_flow(object).width(),
                                                       support_material_interface_flow(object).width());
                        } catch (const SlicingError &error) {
                            return {error.what(), object};
                        }
                        if (object->config().tree_support_tip_diameter < extrusion_width - EPSILON)
                            return { L("Organic support tree tip diameter must not be smaller than support material extrusion width."), object, "tree_support_tip_diameter" };
                        if (object->config().tree_support_branch_diameter_organic < 2. * extrusion_width - EPSILON)
                            return { L("Organic support branch diameter must not be smaller than 2x support material extrusion width."), object, "tree_support_branch_diameter_organic" };
                    }
                    if (object->config().tree_support_branch_diameter_organic < object->config().tree_support_tip_diameter)
                        return { L("Organic support branch diameter must not be smaller than support tree tip diameter."), object, "tree_support_branch_diameter_organic" };
                }
            }

            // Do we have custom support data that would not be used?
            // Notify the user in that case.
            if (! object->has_support() && warning) {
                for (const ModelVolume* mv : object->model_object()->volumes) {
                    bool has_enforcers = mv->is_support_enforcer() ||
                        (mv->is_model_part() && mv->supported_facets.has_facets(*mv, EnforcerBlockerType::ENFORCER));
                    if (has_enforcers) {
                        warning->string  = L("Support enforcers are used but support is not enabled. Please enable support.");
                        warning->opt_key = "enable_support";
                        warning->object = object;
                        warning->type   = STRING_EXCEPT_SUPPORT_ENFORCER_WITHOUT_SUPPORT;
                        break;
                    }
                }
            }

            if (warning != nullptr && warning->string.empty() &&
                object->has_support() &&
                object->config().support_style.value == smsTreeOrganic &&
                object->model_object()->is_fdm_support_painted()) {
                warning->object = object;
                warning->string = L("This model contains painted support data. With organic supports, excessive painted "
                                    "support data may slow support generation.");
                warning->opt_key = "support_style";
            }

            // Until grouping is confirmed, neither explicit nor automatic filament IDs
            // determine a final nozzle. Defer all nozzle-dependent geometry checks together:
            // layer heights and model/support Flow widths, including first-layer/raft Flow.
            // Full validation always runs before a slicing task may start.
            if (before_filament_mapping)
                continue;

            // Validate only the nozzles used by this object, including explicit support.
            std::vector<unsigned int> object_filaments = object->object_extruders();
            for (const PrintRegion &region : object->all_regions())
                region.collect_object_printing_extruders(*this, object_filaments);
            for (const auto &range : object->model_object()->layer_config_ranges) {
                if (range.second.has("extruder") && range.second.option("extruder")->getInt() > 0)
                    object_filaments.push_back(range.second.option("extruder")->getInt() - 1);
            }
            if (object->has_support_material()) {
                if (object->config().support_filament.value > 0)
                    object_filaments.push_back(object->config().support_filament.value - 1);
                if (object->config().support_interface_filament.value > 0)
                    object_filaments.push_back(object->config().support_interface_filament.value - 1);
            }
            sort_remove_duplicates(object_filaments);
            std::vector<unsigned int> object_filament_ids;
            for (const unsigned int filament : object_filaments)
                object_filament_ids.push_back(filament + 1);
            const ExpandedFilamentUsage object_usage = expand_print_filament_usage(*this, object_filament_ids);
            if (!object_usage.valid())
                return {L("Unable to resolve a mixed filament used by the current plate."), object};
            const bool auto_limits = multi_nozzle_diameter_mode_enabled(m_config);
            double object_min_nozzle_diameter = std::numeric_limits<double>::max();
            for (const unsigned int filament_id : object_usage.physical_filament_ids) {
                const size_t nozzle = get_physical_nozzle_index(m_config, filament_id - 1);
                const double diameter = m_config.nozzle_diameter.get_at(nozzle);
                object_min_nozzle_diameter = std::min(object_min_nozzle_diameter, diameter);
                // The fine grid is merged into nozzle-specific bands later. Only direct layering
                // has physical layer heights here. Keep the hard limits below on both routes.
                if (warning != nullptr && warning->string.empty() && !uses_multi_diameter_execution() &&
                    !is_nozzle_compatible_with_layer_heights(diameter,
                        auto_limits ? multi_nozzle_min_layer_height(diameter, m_config.min_layer_height.get_at(nozzle)) : m_config.min_layer_height.get_at(nozzle),
                        auto_limits ? multi_nozzle_max_layer_height(diameter, m_config.max_layer_height.get_at(nozzle)) : m_config.max_layer_height.get_at(nozzle),
                        multi_nozzle_diameter_mode_enabled(m_config) ? object->slicing_parameters().layer_height : object->config().layer_height.value,
                        multi_nozzle_diameter_mode_enabled(m_config) ? object->slicing_parameters().first_print_layer_height : m_config.initial_layer_print_height.value)) {
                    warning->string = Slic3r::format(L("Nozzle %d: the layer height or initial layer height is outside the recommended layer height limits. Printing quality may be affected; slicing can continue."),
                                                     static_cast<int>(nozzle + 1));
                    warning->object = object;
                    warning->opt_key = "layer_height";
                }
            }

            double initial_layer_print_height = multi_nozzle_diameter_mode_enabled(m_config) ?
                object->slicing_parameters().first_print_layer_height : m_config.initial_layer_print_height.value;
            double first_layer_min_nozzle_diameter;
            if (object->has_raft()) {
                // if we have raft layers, only support material extruder is used on first layer
                const unsigned int first_layer_runtime_id =
                    object->config().raft_layers == 1 ?
                        static_cast<unsigned int>(object->config().support_interface_filament.value) :
                        static_cast<unsigned int>(object->config().support_filament.value);
                first_layer_min_nozzle_diameter =
                    this->support_nozzle_diameter_for_runtime(
                        first_layer_runtime_id, object->object_extruders());
            } else {
                // if we don't have raft layers, any nozzle diameter is potentially used in first layer
                first_layer_min_nozzle_diameter = object_min_nozzle_diameter;
            }
            if (initial_layer_print_height > first_layer_min_nozzle_diameter)
                return  {L("Layer height cannot exceed nozzle diameter"), object, "initial_layer_print_height"};

            // validate layer_height
            double layer_height = multi_nozzle_diameter_mode_enabled(m_config) ?
                object->slicing_parameters().layer_height : object->config().layer_height.value;
            if (layer_height > object_min_nozzle_diameter)
                return  {L("Layer height cannot exceed nozzle diameter"), object, "layer_height"};

            // Resolve by role, using exactly the inputs consumed by model/support Flow.
            try {
                for (const PrintRegion &region : object->all_regions()) {
                    const PrintRegionConfig &config = region.config();
                    std::vector<FlowRole> roles;
                    if (config.wall_loops.value > 0) {
                        roles.push_back(frExternalPerimeter);
                        // Inner-wall flow is also used for infill anchoring/spacing.
                        roles.push_back(frPerimeter);
                    }
                    if (config.sparse_infill_density.value > 0.)
                        roles.push_back(frInfill);
                    if (config.top_shell_layers.value > 0 || config.bottom_shell_layers.value > 0)
                        roles.push_back(frSolidInfill);
                    if (config.top_shell_layers.value > 0)
                        roles.push_back(frTopSolidInfill);
                    for (FlowRole role : roles) {
                        for (bool first_layer : {false, true}) {
                            // A bottom shell replaces sparse infill on the first layer.
                            // Top flow uses first-layer width only on a one-layer object.
                            if (first_layer &&
                                ((role == frInfill && config.bottom_shell_layers.value > 0) ||
                                 (role == frSolidInfill && config.bottom_shell_layers.value == 0) ||
                                 (role == frTopSolidInfill && object->height() > scale_(initial_layer_print_height))))
                                continue;
                            const FlowWidthConfig input = resolve_model_flow_width(*object, region, role, first_layer);
                            const auto error = validate_width(input, first_layer ? initial_layer_print_height : layer_height, object);
                            if (!error.string.empty())
                                return error;
                        }
                    }
                    if (config.sparse_infill_density.value > 0. && config.sparse_infill_pattern.value == ipLockedZag) {
                        for (bool skin : {false, true}) {
                            const auto error = validate_width(resolve_infill_detail_flow_width(*object, region, frInfill, skin), layer_height, object);
                            if (!error.string.empty())
                                return error;
                        }
                    }
                }
                if ((object->has_support() || object->has_raft()) &&
                    !MultiDiameter::uses_support_merge_plan(*object)) {
                    for (bool is_interface : {false, true}) {
                        // SupportParameters replaces interface Flow with base Flow
                        // when interface layers are disabled (except raft geometry).
                        if (is_interface && object->config().support_interface_top_layers.value == 0 && !object->has_raft())
                            continue;
                        const auto error = validate_width(resolve_support_flow_width(*object, is_interface), layer_height, object);
                        if (!error.string.empty())
                            return error;
                    }
                    const auto error = validate_width(resolve_support_flow_width(*object, false, true), initial_layer_print_height, object);
                    if (!error.string.empty())
                        return error;
                }
            } catch (const SlicingError &error) {
                return {error.what(), object};
            }
        }
        try {
            if (!before_filament_mapping && !MultiDiameter::uses_adhesion_plan(*this)) {
                const bool sequential = uses_per_object_sequential_layering();
                for (const PrintObject *object : m_objects) {
                    const double height = sequential ? object->slicing_parameters().first_print_layer_height : skirt_first_layer_height();
                    if (has_skirt()) {
                        const auto error = validate_width(resolve_skirt_flow_width(*this, object), height, object);
                        if (!error.string.empty())
                            return error;
                    }
                    if (sequential ? object->has_brim() : has_brim()) {
                        const auto error = validate_width(resolve_brim_flow_width(*this, object), height, object);
                        if (!error.string.empty())
                            return error;
                    }
                    if (!sequential)
                        break;
                }
            }
        } catch (const SlicingError &error) {
            return {error.what()};
        }
    }

    // Orca: G92 E0 is not supported when using absolute extruder addressing
    // This check is copied from PrusaSlicer, the original author is Vojtech Bubnik
    if(!is_BBL_printer()) {
        bool before_layer_gcode_resets_extruder =
            boost::regex_search(m_config.before_layer_change_gcode.value, regex_g92e0);
        bool layer_gcode_resets_extruder = boost::regex_search(m_config.layer_change_gcode.value, regex_g92e0);
        if (m_config.use_relative_e_distances) {
            // See GH issues #6336 #5073
            if ((m_config.gcode_flavor == gcfMarlinLegacy || m_config.gcode_flavor == gcfMarlinFirmware) &&
                !before_layer_gcode_resets_extruder && !layer_gcode_resets_extruder) {
                StringObjectException except;
                except.string  = L("Relative extruder addressing requires resetting the extruder position at each layer to "
                                   "prevent loss of floating point accuracy. Add \"G92 E0\" to layer_gcode.");
                except.opt_key = "before_layer_change_gcode";
                except.type    = STRING_EXCEPT_G92E0_ADDRESSING_CONFLICT;
                return except;
            }
        } else if (before_layer_gcode_resets_extruder) {
            StringObjectException except;
            except.string  = L("\"G92 E0\" was found in before_layer_gcode, which is incompatible with absolute extruder "
                               "addressing.");
            except.opt_key = "before_layer_change_gcode";
            except.type    = STRING_EXCEPT_G92E0_ADDRESSING_CONFLICT;
            return except;
        }
        else if (layer_gcode_resets_extruder) {
            StringObjectException except;
            except.string  = L("\"G92 E0\" was found in layer_gcode, which is incompatible with absolute extruder addressing.");
            except.opt_key = "layer_change_gcode";
            except.type    = STRING_EXCEPT_G92E0_ADDRESSING_CONFLICT;
            return except;
        }
    }

    const ConfigOptionDef* bed_type_def = print_config_def.get("curr_bed_type");
    assert(bed_type_def != nullptr);

	    //if (is_BBL_printer()) {
	    const t_config_enum_values* bed_type_keys_map = bed_type_def->enum_keys_map;
	    for (unsigned int extruder_id : extruders) {
	        const ConfigOptionInts* bed_temp_opt = m_config.option<ConfigOptionInts>(get_bed_temp_key(m_config.curr_bed_type));
	        for (unsigned int extruder_id : extruders) {
	            int curr_bed_temp = bed_temp_opt->get_at(extruder_id);
	            if (curr_bed_temp == 0 && bed_type_keys_map != nullptr) {
	                std::string bed_type_name;
	                for (auto item : *bed_type_keys_map) {
	                    if (item.second == m_config.curr_bed_type) {
	                        bed_type_name = item.first;
	                        break;
	                    }
	                }

	                StringObjectException except;
	                except.string = Slic3r::format(L("Plate %d: %s does not support filament %s"), this->get_plate_index() + 1, L(bed_type_name), extruder_id + 1);
	                except.string += "\n";
	                except.type   = STRING_EXCEPT_FILAMENT_NOT_MATCH_BED_TYPE;
	                except.params.push_back(std::to_string(this->get_plate_index() + 1));
	                except.params.push_back(L(bed_type_name));
	                except.params.push_back(std::to_string(extruder_id+1));
	                except.object  = nullptr;
	                except.opt_key = get_bed_temp_key(m_config.curr_bed_type);
	                return except;
	           }
            }
        }
    //}

    // check if print speed/accel/jerk is higher than the maximum speed of the printer
    if (warning) {
        try {
            const bool shared_motion_parameters = has_nozzle_type_parameters(m_full_print_config);
            const auto motion_limit = [&](const ConfigOptionFloats& limits, size_t nozzle) {
                return limits.get_at(nozzle_machine_limit_index(m_config, nozzle));
            };
            const auto has_motion_limit = [&](const ConfigOptionFloats& limits) {
                for (size_t nozzle = 0; nozzle < m_config.nozzle_diameter.size(); ++nozzle)
                    if (motion_limit(limits, nozzle) > 0)
                        return true;
                return false;
            };
            auto check_motion_ability_object_setting = [&](const std::vector<std::string>& keys_to_check, double limit) -> std::string {
                std::string warning_key;
                for (const auto& key : keys_to_check) {
                    if (m_default_object_config.get_abs_value(key) > limit) {
                        warning_key = key;
                        break;
                    }
                }
                return warning_key;
            };
            auto check_motion_ability_region_setting = [&](const std::vector<std::string>& keys_to_check, double limit) -> std::string {
                std::string warning_key;
                for (const auto& key : keys_to_check) {
                    if (m_default_region_config.get_abs_value(key) > limit) {
                        warning_key = key;
                        break;
                    }
                }
                return warning_key;
            };
            std::string warning_key;
            // check flush flush_multiplier
            if (this->has_wipe_tower() && warning_key.empty() && m_config.flush_multiplier > 0) {
                const auto flush_multiplier = m_config.flush_multiplier;
                bool is_cx_vendor = getCrealityCFS();
                float default_flush = m_config.default_flush_multiplier;
                //float mini_flush_multiplier = is_cx_vendor ? 1.3 : 1.0;
                float mini_flush_multiplier = is_cx_vendor ? default_flush : 1.0;
                const double EPSILON = 1e-4;
                if (m_config.flush_multiplier < mini_flush_multiplier - EPSILON) {
                    warning_key = "flush_multiplier";
                    warning->string = Slic3r::format(L("The flush multiplier setting is too low, value is %.2f"),m_config.flush_multiplier.value);
                }
                
                warning->opt_key = warning_key;
            }
            // check jerk
           
            
            if (m_default_object_config.default_jerk == 1 || m_default_object_config.outer_wall_jerk == 1 ||
                m_default_object_config.inner_wall_jerk == 1) {
               warning->string = L("Setting the jerk speed too low could lead to artifacts on curved surfaces");
               if (m_default_object_config.outer_wall_jerk == 1)
                    warning_key = "outer_wall_jerk";
               else if (m_default_object_config.inner_wall_jerk == 1)
                    warning_key = "inner_wall_jerk";
               else
                    warning_key = "default_jerk";

               warning->opt_key = warning_key;
            }
           
            if (warning_key.empty() && m_default_object_config.default_jerk > 0) {
               std::vector<std::string> jerk_to_check = {"default_jerk",     "outer_wall_jerk",    "inner_wall_jerk", "infill_jerk",
                                                         "top_surface_jerk", "initial_layer_jerk", "travel_jerk"};
               warning_key.clear();
               for (const unsigned int filament_id : extruders) {
                    const size_t nozzle = get_physical_nozzle_index(m_config, filament_id);
                    const double max_jerk = std::min(motion_limit(m_config.machine_max_jerk_x, nozzle),
                                                     motion_limit(m_config.machine_max_jerk_y, nozzle));
                    if (shared_motion_parameters && max_jerk <= 0)
                        continue;
                    warning_key = check_motion_ability_object_setting(jerk_to_check, max_jerk);
                    if (!warning_key.empty())
                        break;
               }
               if (!warning_key.empty()) {
                    warning->string = L(
                        "The jerk setting exceeds the printer's maximum jerk (machine_max_jerk_x/machine_max_jerk_y).\nCrealityPrint will "
                        "automatically cap the jerk speed to ensure it doesn't surpass the printer's capabilities.\nYou can adjust the "
                        "maximum jerk setting in your printer's configuration to get higher speeds.");
                    warning->opt_key = warning_key;
               }
            }
            
            // Resolve both the acceleration and its percentage base for each used nozzle.
            auto check_acceleration_setting = [&](const PrintObjectConfig& cfg, const std::vector<std::string>& keys,
                                                  const ConfigOptionFloats& limits, const std::vector<unsigned int>& used_filaments) -> std::string {
                for (const unsigned int filament_id : used_filaments) {
                    const size_t nozzle_idx = get_physical_nozzle_index(m_config, filament_id);
                    const double limit = motion_limit(limits, nozzle_idx);
                    if (limit <= 0 || cfg.default_acceleration.get_at(nozzle_idx) <= 0)
                        continue;
                    for (const auto& key : keys)
                        if (cfg.get_abs_value_at(key, nozzle_idx) > limit)
                            return key;
                }
                return std::string();
            };

            // check acceleration
       
            
            const auto& max_accel = m_config.machine_max_acceleration_extruding;
            if (warning_key.empty() && has_motion_limit(max_accel)) {
               const bool support_travel_acc = (m_config.gcode_flavor == gcfRepetier || m_config.gcode_flavor == gcfMarlinFirmware ||
                                                m_config.gcode_flavor == gcfRepRapFirmware);

               std::vector<std::string> accel_to_check;
               if (!support_travel_acc)
                    accel_to_check = {
                        "default_acceleration",
                        "inner_wall_acceleration",
                        "outer_wall_acceleration",
                        "bridge_acceleration",
                        "initial_layer_acceleration",
                        "sparse_infill_acceleration",
                        "internal_solid_infill_acceleration",
                        "top_surface_acceleration",
                        "travel_acceleration",
                    };
               else
                    accel_to_check = {
                        "default_acceleration",
                        "inner_wall_acceleration",
                        "outer_wall_acceleration",
                        "bridge_acceleration",
                        "initial_layer_acceleration",
                        "sparse_infill_acceleration",
                        "internal_solid_infill_acceleration",
                        "top_surface_acceleration",
                    };
               warning_key = check_acceleration_setting(m_default_object_config, accel_to_check, max_accel, extruders);
               if (!warning_key.empty()) {
                    warning->string  = L("The acceleration setting exceeds the printer's maximum acceleration "
                                          "(machine_max_acceleration_extruding).\nCrealityPrint will "
                                          "automatically cap the acceleration speed to ensure it doesn't surpass the printer's "
                                          "capabilities.\nYou can adjust the "
                                          "machine_max_acceleration_extruding value in your printer's configuration to get higher speeds.");
                    warning->opt_key = warning_key;
               }
               if (support_travel_acc) {
                    const auto& max_travel = m_config.machine_max_acceleration_travel;
                    if (has_motion_limit(max_travel)) {
                        accel_to_check = {
                            "travel_acceleration",
                        };
                        warning_key = check_acceleration_setting(m_default_object_config, accel_to_check, max_travel, extruders);
                        if (!warning_key.empty()) {
                            warning->string = L(
                                "The travel acceleration setting exceeds the printer's maximum travel acceleration "
                                "(machine_max_acceleration_travel).\nCrealityPrint will "
                                "automatically cap the travel acceleration speed to ensure it doesn't surpass the printer's "
                                "capabilities.\nYou can adjust the "
                                "machine_max_acceleration_travel value in your printer's configuration to get higher speeds.");
                            warning->opt_key = warning_key;
                        }
                    }
               }
            }

            //fix:[11440]In the process parameters, when the acceleration value exceeds the limit, a warning is displayed for the global process, but the object-level process lacks this warning.
            // Also check object-specific acceleration overrides to provide per-object warnings.
            if (warning != nullptr && warning->string.empty()) {
                const auto& limit_extruding = m_config.machine_max_acceleration_extruding;
                const bool   support_travel_acc_obj = (m_config.gcode_flavor == gcfRepetier || m_config.gcode_flavor == gcfMarlinFirmware ||
                                                       m_config.gcode_flavor == gcfRepRapFirmware);
                std::vector<std::string> keys_common = {
                    "default_acceleration",
                    "inner_wall_acceleration",
                    "outer_wall_acceleration",
                    "bridge_acceleration",
                    "initial_layer_acceleration",
                    "sparse_infill_acceleration",
                    "internal_solid_infill_acceleration",
                    "top_surface_acceleration",
                };
                if (has_motion_limit(limit_extruding)) {
                    for (const PrintObject* pobj : m_objects) {
                        const PrintObjectConfig& ocfg = pobj->config();
                        std::vector<unsigned int> object_filaments = pobj->object_extruders();
                        if (pobj->has_support_material()) {
                            const unsigned int filament_count = (unsigned int)m_mixed_filament_mgr.total_filaments(m_config.filament_diameter.size());
                            for (const int support_filament : {ocfg.support_filament.value, ocfg.support_interface_filament.value}) {
                                if (support_filament > 0) {
                                    const unsigned int filament_id = (unsigned int)support_filament - 1;
                                    object_filaments.emplace_back(filament_id < filament_count ? filament_id : 0);
                                } else {
                                    // Support using the current tool may use any object tool on the plate.
                                    append(object_filaments, this->object_extruders());
                                }
                            }
                        }
                        std::string over_key = check_acceleration_setting(ocfg, keys_common, limit_extruding, object_filaments);
                        if (over_key.empty() && !support_travel_acc_obj) {
                            over_key = check_acceleration_setting(ocfg, {"travel_acceleration"}, limit_extruding, object_filaments);
                        }
                        if (!over_key.empty()) {
                            warning->string  = L("The acceleration setting exceeds the printer's maximum acceleration "
                                                  "(machine_max_acceleration_extruding).\nCrealityPrint will "
                                                  "automatically cap the acceleration speed to ensure it doesn't surpass the printer's "
                                                  "capabilities.\nYou can adjust the "
                                                  "machine_max_acceleration_extruding value in your printer's configuration to get higher speeds.");
                            warning->opt_key = over_key;
                            warning->object  = pobj;
                            break;
                        }
                        if (support_travel_acc_obj) {
                            const auto& limit_travel = m_config.machine_max_acceleration_travel;
                            if (has_motion_limit(limit_travel) && !check_acceleration_setting(ocfg, {"travel_acceleration"}, limit_travel, object_filaments).empty()) {
                                warning->string  = L(
                                    "The travel acceleration setting exceeds the printer's maximum travel acceleration "
                                    "(machine_max_acceleration_travel).\nCrealityPrint will "
                                    "automatically cap the travel acceleration speed to ensure it doesn't surpass the printer's "
                                    "capabilities.\nYou can adjust the "
                                    "machine_max_acceleration_travel value in your printer's configuration to get higher speeds.");
                                warning->opt_key = "travel_acceleration";
                                warning->object  = pobj;
                                break;
                            }
                        }
                    }
                }
            }

            // check speed
            // Orca: disable the speed check for now as we don't cap the speed
            // if (warning_key.empty()) {
            //    auto       speed_to_check = {"inner_wall_speed",  "outer_wall_speed", "sparse_infill_speed",   "internal_solid_infill_speed",
            //                                 "top_surface_speed", "bridge_speed",     "internal_bridge_speed", "gap_infill_speed"};
            //    const auto max_speed      = std::min(m_config.machine_max_speed_x.values[0], m_config.machine_max_speed_y.values[0]);
            //    warning_key.clear();
            //    warning_key = check_motion_ability_region_setting(speed_to_check, max_speed);
            //    if (warning_key.empty() && m_config.travel_speed > max_speed)
            //         warning_key = "travel_speed";
            //    if (!warning_key.empty()) {
            //         warning->string = L(
            //             "The speed setting exceeds the printer's maximum speed (machine_max_speed_x/machine_max_speed_y).\nCrealityPrint will "
            //             "automatically cap the print speed to ensure it doesn't surpass the printer's capabilities.\nYou can adjust the "
            //             "maximum speed setting in your printer's configuration to get higher speeds.");
            //         warning->opt_key = warning_key;
            //    }
            // }

        } catch (std::exception& e) {
            BOOST_LOG_TRIVIAL(warning) << "Orca: validate motion ability failed: " << e.what() << std::endl;
        }
    }
    if (!this->has_same_shrinkage_compensations()){
        warning->string = L("Filament shrinkage will not be used because filament shrinkage for the used filaments differs significantly.");
        warning->opt_key = "filament_shrink";
    }
    return {};
}

#if 0
// the bounding box of objects placed in copies position
// (without taking skirt/brim/support material into account)
BoundingBox Print::bounding_box() const
{
    BoundingBox bb;
    for (const PrintObject *object : m_objects)
        for (const PrintInstance &instance : object->instances()) {
        	BoundingBox bb2(object->bounding_box());
        	bb.merge(bb2.min + instance.shift);
        	bb.merge(bb2.max + instance.shift);
        }
    return bb;
}

// the total bounding box of extrusions, including skirt/brim/support material
// this methods needs to be called even when no steps were processed, so it should
// only use configuration values
BoundingBox Print::total_bounding_box() const
{
    // get objects bounding box
    BoundingBox bb = this->bounding_box();

    // we need to offset the objects bounding box by at least half the perimeters extrusion width
    Flow perimeter_flow = m_objects.front()->get_layer(0)->get_region(0)->flow(frPerimeter);
    double extra = perimeter_flow.width/2;

    // consider support material
    if (this->has_support_material()) {
        extra = std::max(extra, SUPPORT_MATERIAL_MARGIN);
    }

    // consider brim and skirt
    if (m_config.brim_width.value > 0) {
        Flow brim_flow = this->brim_flow();
        extra = std::max(extra, m_config.brim_width.value + brim_flow.width/2);
    }
    if (this->has_skirt()) {
        int skirts = m_config.skirt_loops.value;
        if (skirts == 0 && this->has_infinite_skirt()) skirts = 1;
        Flow skirt_flow = this->skirt_flow();
        extra = std::max(
            extra,
            m_config.brim_width.value
                + m_config.skirt_distance.value
                + skirts * skirt_flow.spacing()
                + skirt_flow.width/2
        );
    }

    if (extra > 0)
        bb.offset(scale_(extra));

    return bb;
}
#endif

double Print::skirt_first_layer_height() const
{
    // Brim/skirt extrude on the same first grid layer as the objects.
    if (multi_nozzle_diameter_mode_enabled(m_config) && !m_objects.empty())
        return m_objects.front()->slicing_parameters().first_print_layer_height;
    return m_config.initial_layer_print_height.value;
}

Flow Print::brim_flow(const PrintObject *object) const
{
    const double height = object && sequential_filament(*object) ?
        object->slicing_parameters().first_print_layer_height : skirt_first_layer_height();
    return resolve_brim_flow_width(*this, object).flow(float(height));
}

Flow Print::skirt_flow(const PrintObject *object) const
{
    const double height = object && sequential_filament(*object) ?
        object->slicing_parameters().first_print_layer_height : skirt_first_layer_height();
    return resolve_skirt_flow_width(*this, object).flow(float(height));
}

bool Print::has_support_material() const
{
    for (const PrintObject *object : m_objects)
        if (object->has_support_material())
            return true;
    return false;
}

/*  This method assigns extruders to the volumes having a material
    but not having extruders set in the volume config. */
void Print::auto_assign_extruders(ModelObject* model_object) const
{
    // only assign extruders if object has more than one volume
    if (model_object->volumes.size() < 2)
        return;

//    size_t extruders = m_config.nozzle_diameter.values.size();
    for (size_t volume_id = 0; volume_id < model_object->volumes.size(); ++ volume_id) {
        ModelVolume *volume = model_object->volumes[volume_id];
        //FIXME Vojtech: This assigns an extruder ID even to a modifier volume, if it has a material assigned.
        if ((volume->is_model_part() || volume->is_modifier()) && ! volume->material_id().empty() && ! volume->config.has("extruder"))
            volume->config.set("extruder", int(volume_id + 1));
    }
}

void  PrintObject::set_shared_object(PrintObject *object)
{
    // Drop any layers owned by the follower before m_shared_object changes their ownership semantics.
    this->clear_support_layers();
    this->clear_layers();
    // Cached Layer pointers, if any, belonged to the follower's old storage.
    m_zaa_layer_geometry_index_by_layer.clear();
    m_shared_object = object;
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": this=%1%, found shared object from %2%")%this%m_shared_object;
}

void PrintObject::set_shared_support_object(PrintObject* object)
{
    assert(m_shared_object == nullptr && object != nullptr && object != this &&
           object->get_shared_support_object() == nullptr);
    this->clear_support_layers();
    m_shared_support_object = object;
    this->invalidate_steps_without_cancel({posSupportMaterial, posSimplifySupportPath});
}

void PrintObject::copy_support_layers_from_shared_object()
{
    if (m_shared_support_object != nullptr) {
        assert(m_shared_support_object->is_step_done(posSupportMaterial));
        m_support_layers = m_shared_support_object->support_layers();
        if (this->set_started(posSupportMaterial)) this->set_done(posSupportMaterial);
    }
}

void PrintObject::clear_shared_object()
{
    std::scoped_lock<std::mutex> lock(PrintObjectBase::state_mutex(m_print));
    this->clear_shared_object_unguarded();
}

void PrintObject::clear_shared_object_unguarded()
{
    if (m_shared_support_object != nullptr) {
        // Detach every follower before any representative can free its roots.
        m_support_layers.clear();
        m_shared_support_object = nullptr;
        const std::initializer_list<PrintObjectStep> steps{posSupportMaterial, posSimplifySupportPath};
        this->invalidate_steps_without_cancel_unguarded(steps);
    }
    if (m_shared_object) {
        m_independent_island_analysis.reset();
        m_support_risk_analysis.reset();
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": this=%1%, clear previous shared object data %2%")%this %m_shared_object;
        m_layers.clear();
        m_support_layers.clear();

        m_shared_object = nullptr;
        this->reset_zaa_slice_state();

        invalidate_all_steps_without_cancel();
    }
}

void  PrintObject::copy_layers_from_shared_object()
{
    if (m_shared_object) {
        m_layers.clear();
        m_support_layers.clear();

        firstLayerObjSliceByVolume.clear();
        firstLayerObjSliceByGroups.clear();

        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": this=%1%, copied layers from object %2%")%this%m_shared_object;
        m_layers = m_shared_object->layers();
        m_independent_island_analysis = m_config.enable_island_detection.value ? m_shared_object->m_independent_island_analysis : nullptr;
        m_support_risk_analysis.reset();
        m_support_layers = m_shared_object->support_layers();

        firstLayerObjSliceByVolume = m_shared_object->firstLayerObjSlice();
        firstLayerObjSliceByGroups = m_shared_object->firstLayerObjGroups();
    }
}

void PrintObject::copy_sliced_layers_and_perimeters(const PrintObject& source)
{
    // Called before infill preparation. Collections deep-copy their extrusion
    // entities; regions and surfaces must have independent addresses for packing.
    assert(m_shared_object == nullptr && !source.m_typed_slices);
    this->clear_support_layers();
    this->clear_layers();
    m_layers.reserve(source.m_layers.size());
    for (const Layer* source_layer : source.m_layers) {
        Layer* layer = new Layer(*source_layer);
        layer->m_regions.clear();
        layer->m_object = this;
        layer->lower_layer = m_layers.empty() ? nullptr : m_layers.back();
        layer->upper_layer = nullptr;
        if (layer->lower_layer != nullptr)
            layer->lower_layer->upper_layer = layer;
        m_layers.push_back(layer);
        for (size_t i = 0; i < source_layer->regions().size(); ++i) {
            LayerRegion* region = layer->add_region(&this->printing_region(i));
            *region = *source_layer->regions()[i];
            region->m_layer = layer;
            region->m_region = &this->printing_region(i);
            region->fills.clear();
            region->skeleton_flush_density_replaced = false;
        }
    }
    m_typed_slices = false;
    firstLayerObjSliceByVolume = source.firstLayerObjSliceByVolume;
    m_independent_island_analysis = m_config.enable_island_detection.value ? source.m_independent_island_analysis : nullptr;
    if (!m_independent_island_analysis)
        this->analyze_independent_islands();
    firstLayerObjSliceByGroups = source.firstLayerObjSliceByGroups;
    this->update_slicing_parameters();
    if (this->set_started(posSlice)) {
        this->publish_slice_warnings();
        this->set_done(posSlice);
    }
    if (this->set_started(posPerimeters))
        this->set_done(posPerimeters);
    BOOST_LOG_TRIVIAL(warning) << "[NO_WIPE_TRACE] copied walls with independent fill regions"
                               << " source=" << source.id().id << " object=" << this->id().id;
}

void  PrintObject::copy_layers_overhang_from_shared_object()
{
    if (m_shared_object) {
        for (size_t index = 0; index <  m_layers.size() && index <  m_shared_object->m_layers.size(); index++)
        {
            Layer* layer_src = m_layers[index];
            layer_src->loverhangs = m_shared_object->m_layers[index]->loverhangs;
            layer_src->loverhangs_bbox = m_shared_object->m_layers[index]->loverhangs_bbox;
        }
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": this=%1%, copied layer overhang from object %2%")%this%m_shared_object;
    }
}


// BBS
BoundingBox PrintObject::get_first_layer_bbox(float& a, float& layer_height, std::string& name)
{
    BoundingBox bbox;
    a = 0;
    name = this->model_object()->name;
    if (layer_count() > 0) {
        auto layer = get_layer(0);
        layer_height = layer->height;
        // only work for object with single instance
        auto shift = instances()[0].shift_without_plate_offset();
        for (auto bb : layer->lslices_bboxes)
        {
            bb.translate(shift.x(), shift.y());
            bbox.merge(bb);
        }
        for (auto slice : layer->lslices) {
            a += area(slice);
        }
    }
    if (has_brim())
        bbox = firstLayerObjectBrimBoundingBox;
    return bbox;
}

// BBS: map print object with its first layer's first extruder
std::map<ObjectID, unsigned int> getObjectExtruderMap(const Print& print) {
    std::map<ObjectID, unsigned int> objectExtruderMap;
    for (const PrintObject* object : print.objects()) {
        // BBS
        if (object->object_first_layer_wall_extruders.empty()){
            unsigned int objectFirstLayerFirstExtruder = print.config().filament_diameter.size();
            auto firstLayerRegions = object->layers().front()->regions();
            if (!firstLayerRegions.empty()) {
                for (const LayerRegion* regionPtr : firstLayerRegions) {
                    if (!regionPtr->has_extrusions())
                        continue;
                    const int texture_tool_0based =
                        regionPtr->perimeters.texture_mapping_extruder_override;
                    if (texture_tool_0based >= 0 &&
                        size_t(texture_tool_0based) >= print.config().filament_diameter.size())
                        throw SlicingError("Texture Mapping first-layer wall contains a non-physical tool override.");
                    const unsigned int wall_filament_1based = texture_tool_0based >= 0 ?
                        unsigned(texture_tool_0based + 1) :
                        regionPtr->region().extruder(frExternalPerimeter);
                    objectFirstLayerFirstExtruder = std::min(objectFirstLayerFirstExtruder,
                                                             wall_filament_1based);
                }
            }
            objectExtruderMap.insert(std::make_pair(object->id(), objectFirstLayerFirstExtruder));
        }
        else {
            objectExtruderMap.insert(std::make_pair(object->id(), object->object_first_layer_wall_extruders.front()));
        }
    }
    return objectExtruderMap;
}

// PreSlice for select is need support

bool Print::PreSliceForDetermineSupport(long long* time_cost_with_cache, bool use_cache) {

    return false;
}

// ???????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????
// Print::process ??? Parallel slicing pipeline
//
// Layer structure:
//   Layer 1 (serial)  : A  make_perimeters() + estimate_curled_extrusions()
//                            + prepare_infill() [populates fill_surfaces for support]
//   Layer 2 (parallel): B  infill()  ||  C  generate_support_material()
//   Layer 3 (parallel): D  ironing() || E  detect_overhangs_for_lift()
//   Layer 4 (serial)  : I  simplify_extrusion_path() -> F  wipe_tower()
//                        (simplify reads+modifies fills, wipe_tower reads fills)
//   Layer 5 (serial)  : G  SkirtBrim
//   Layer 6 (serial)  : conflict_check + toolpath_outside_check
//
// Fallback to serial when:
//   - overhang_optimization == true (temporarily mutates shared region config)
//
// Correctness verification: after each barrier, key output sizes are
// logged so they can be compared against the serial path.
// ???????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????
void Print::process(long long *time_cost_with_cache, bool use_cache)
{
    m_no_tower_thermal_purge_volumes.clear();
    process_with_layer_schedules(time_cost_with_cache, use_cache, false);
}

bool Print::process_with_layer_schedules(long long *time_cost_with_cache, bool use_cache, bool contact_retry,
                                         FillTower::IdlePurgeDensityCache* density_cache, const NoTowerPurgePlan* previous)
{
    auto performance_scope = Diagnostics::performance("path.slice.process", *this);

    BOOST_LOG_TRIVIAL(warning) << "[PARALLEL] Print::process enter"
        << " use_cache=" << use_cache
        << " objects=" << m_objects.size();

    // ?????? Timing helpers (same format as process() so logs are comparable) ??????
#ifndef PERF_START
#define PERF_START(label) \
    auto _perf_t0_##label = std::chrono::high_resolution_clock::now();
#define PERF_END(label) \
    { auto _perf_t1 = std::chrono::high_resolution_clock::now(); \
      double _perf_ms = std::chrono::duration<double,std::milli>(_perf_t1-_perf_t0_##label).count(); \
      BOOST_LOG_TRIVIAL(warning) << "[PERF][PARALLEL] " #label " cost " << _perf_ms << " ms"; }
#endif

    // ?????? Total wall-clock timer ??????
    auto _par_total_t0 = std::chrono::high_resolution_clock::now();

    BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " start memory info " << log_memory_info();
    system_memory_stats(__FUNCTION__);

    if (time_cost_with_cache)
        *time_cost_with_cache = 0;

    name_tbb_thread_pool_threads_set_locale();

    BOOST_LOG_TRIVIAL(error) << __FUNCTION__
        << boost::format(": this=%1%, enter, use_cache=%2%, object size=%3%")
           % this % use_cache % m_objects.size();
    if (m_objects.empty())
        return false;

    m_filament_compatibility_cache = {};
    bool compatibility_task_completed = false;
    ScopeGuard compatibility_task_guard([this, &compatibility_task_completed]() {
        if (!compatibility_task_completed)
            m_filament_compatibility_cache = {};
    });
    const bool requested_cached_input = use_cache;
    FilamentMappingState filament_mapping_state = this->resolve_filament_mapping(true);
    const bool nozzle_changed = filament_mapping_state.layering_changed;
    if (nozzle_changed)
        use_cache = false;
    ScopeGuard restore_filament_mapping_guard([this, state = std::move(filament_mapping_state)]() mutable {
        this->restore_filament_mapping(std::move(state));
    });

    const bool planned_execution = uses_multi_diameter_execution();
    if (planned_execution)
        if (auto error = MultiDiameter::validate_model_execution_mode(*this))
            throw SlicingError(L("Multi-diameter") + ": " + error->message);
    auto no_tower_mode_scope = cache_no_tower_purge_mode();
    // Only synchronous corrections of this export can reuse finalized paths.
    // A failed preflight or a changed tool sequence takes the normal rebuild.
    const bool local_replan = previous && density_cache && !planned_execution && !contact_retry && !nozzle_changed &&
                              replan_idle_purge_layers(*previous, *density_cache);
    if (local_replan)
        this->ensure_final_filament_nozzle_compatibility();
    else {
        if (density_cache && (planned_execution || contact_retry || nozzle_changed))
            density_cache->clear();
        process_geometry(time_cost_with_cache, use_cache, requested_cached_input, planned_execution, contact_retry, density_cache);
    }

    if (automatic_no_wipe_tower_mode_enabled(*this)) {
        // Reconcile speculative density goals with FINAL executable sources.
        // A miss keeps its genuine remaining external budget; it never creates
        // credit, repairs a claim, or changes the frozen tool sequence.
        std::map<FlushReceiver::DensityEventKey, const FlushReceiver::TransitionPlan*> actual;
        for (const LayerTools& tools : m_tool_ordering)
            for (const auto& transition : tools.wiping_extrusions().flush_receiver_plan().transitions)
                actual.emplace(FlushReceiver::make_density_event_key(transition.print_z,
                    transition.old_filament_id, transition.new_filament_id, transition.occurrence), &transition);
        for (auto& target : m_flush_receiver_density_targets) {
            target.actual_matched = target.actual_covered = false;
            target.actual_credit_mm3 = target.actual_support_credit_mm3 =
                target.actual_model_credit_mm3 = target.actual_external_mm3 = 0.;
            const auto found = actual.find(target.key);
            if (found != actual.end()) {
                const auto& transition = *found->second;
                target.actual_matched = std::abs(target.expected_required_mm3 - transition.required_mm3) <= 1e-5 &&
                    std::abs(target.expected_floor_mm3 - transition.external_min_mm3) <= 1e-5;
                target.actual_covered = target.actual_matched && transition.remaining_credit_mm3() == 0.;
                target.actual_credit_mm3 = transition.internal_credit_mm3;
                target.actual_support_credit_mm3 = transition.support_credit_mm3();
                target.actual_model_credit_mm3 = transition.skeleton_credit_mm3();
                target.actual_external_mm3 = transition.external_mm3;
            }
            BOOST_LOG_TRIVIAL(info) << "[FLUSH_RECEIVER_DENSITY] final z_key=" << target.key.print_z
                << " old=" << target.key.old_extruder << " new=" << target.key.new_extruder
                << " occurrence=" << target.key.occurrence << " requested_density=" << target.requested_density
                << " selected=" << target.selected_target << " growth=" << target.targeted_for_growth
                << " predicted_credit_mm3=" << target.predicted_credit_mm3
                << " actual_matched=" << target.actual_matched << " actual_covered=" << target.actual_covered
                << " actual_credit_mm3=" << target.actual_credit_mm3
                << " actual_external_mm3=" << target.actual_external_mm3;
        }
    }

    // ?????? Conflict / toolpath-outside checks (same as process()) ?????????????????????????????????????????????
    bool has_adaptive_layer_height = false;
    for (PrintObject* obj : m_objects)
        if (!obj->model_object()->layer_height_profile.empty()) { has_adaptive_layer_height = true; break; }

    m_conflict_result.reset();
    const bool belt_machine = this->config().machine_is_belt;
    // Mixed diameters check the placed final paths when the execution plan is prepared.
    if (!planned_execution && !m_no_check && !belt_machine) {
        using Clock = std::chrono::high_resolution_clock;
        auto t0 = Clock::now();
        std::optional<const FakeWipeTower *> wipe_tower_opt;
        if (this->has_wipe_tower()) {
            Vec2f wipe_tower_pos{m_config.wipe_tower_x.get_at(m_plate_index),
                                 m_config.wipe_tower_y.get_at(m_plate_index)};
            if (m_config.prime_tower_enhance_type == PrimeTowerEnhanceType::pteCornerRib && m_wipe_tower_data.bbx.defined)
                wipe_tower_pos += (Eigen::Rotation2Dd(Geometry::deg2rad(m_config.wipe_tower_rotation_angle.value)) *
                                   m_wipe_tower_data.bbx.min).cast<float>();
            m_fake_wipe_tower.set_pos(wipe_tower_pos);
            m_fake_wipe_tower.update_angle(m_config.wipe_tower_rotation_angle.value);
            // The plate may have moved in the scene while reusing the sliced tower geometry.
            m_fake_wipe_tower.plate_origin = {scale_(m_origin.x()), scale_(m_origin.y())};
            wipe_tower_opt = &m_fake_wipe_tower;
        }
        auto conflictRes = ConflictChecker::find_inter_of_lines_in_diff_objs(m_objects, wipe_tower_opt);
        double secs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-t0).count()/1000.0;
        BOOST_LOG_TRIVIAL(info) << "gcode path conflicts check takes " << secs << " secs.";
        BOOST_LOG_TRIVIAL(warning) << "[PERF][PARALLEL] conflict_check cost " << (secs * 1000) << " ms";
        m_conflict_result = conflictRes;
        if (conflictRes.has_value())
            BOOST_LOG_TRIVIAL(error) << boost::format("gcode path conflicts found between %1% and %2%")
                % conflictRes.value()._objName1 % conflictRes.value()._objName2;
    }

    m_toolpath_outside_result.reset();
    {
        Polygons bed_polys;
        const ConfigOptionPoints* bp = m_config.option<ConfigOptionPoints>("printable_area");
        if (bp) {
            Polygon bed;
            for (const Vec2d& pt : bp->values)
                bed.points.push_back(Point::new_scale(pt.x(), pt.y()));
            bed_polys.push_back(bed);
        }
        if (!bed_polys.empty()) {
            auto _t0_outside = std::chrono::high_resolution_clock::now();
            auto outsideRes = ConflictChecker::find_toolpath_outside(m_objects, bed_polys);
            BOOST_LOG_TRIVIAL(warning) << "[PERF][PARALLEL] toolpath_outside_check cost "
                << std::chrono::duration<double,std::milli>(std::chrono::high_resolution_clock::now()-_t0_outside).count() << " ms";
            if (outsideRes.has_value()) {
                m_toolpath_outside_result = outsideRes;
                BOOST_LOG_TRIVIAL(error) << "Toolpath outside print area found.";
            }
        }
    }

    // ?????? Total wall-clock ??????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????
    double total_ms = std::chrono::duration<double,std::milli>(
        std::chrono::high_resolution_clock::now() - _par_total_t0).count();
    BOOST_LOG_TRIVIAL(warning) << "[PERF][PARALLEL] process total wall cost " << total_ms << " ms";

    system_memory_stats(__FUNCTION__);
    BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " end memory info " << log_memory_info();
    BOOST_LOG_TRIVIAL(warning) << "[PARALLEL] Print::process exit";
    this->throw_if_canceled();
    compatibility_task_completed = true;
    return local_replan;
}

// A skin can be retired only after allocating all events at its height,
// including those competing for sources from another object on the plate.
std::map<PrintObject*, LayerPtrs> Print::retire_unused_receiver_skins(const std::set<double>* heights)
{
    std::set<const LayerRegion*> receiving_regions;
    for (const LayerTools& tools : m_tool_ordering) {
        if (heights && !heights->count(tools.print_z)) continue;
        for (const auto& transition : tools.wiping_extrusions().flush_receiver_plan().transitions)
            for (const auto& receiver : transition.receivers)
                if (receiver.kind == FlushReceiver::ReceiverKind::Skeleton && receiver.credit_mm3 > 0.)
                    receiving_regions.insert(receiver.region);
    }

    std::map<PrintObject*, LayerPtrs> rebuild;
    for (PrintObject* object : m_objects) {
        if (object->get_shared_object() != nullptr ||
            !no_tower_receiver_selection(m_config, object->config()).model_enabled()) continue;
        for (Layer* layer : object->layers()) {
            if (heights) {
                const auto it = heights->lower_bound(layer->print_z - EPSILON);
                if (it == heights->end() || *it > layer->print_z + EPSILON) continue;
            }
            bool retired = false;
            for (const LayerRegion* region : layer->regions()) {
                if (receiving_regions.count(region) ||
                    no_wipe_tower_skin_infill_depth(m_config, *region) <= EPSILON)
                    continue;
                const float* resolved = this->lockedzag_skin_infill_depth(*region);
                if (resolved != nullptr && *resolved == 0.f) continue;
                m_lockedzag_skin_infill_depths[region] = 0.f;
                retired = true;
            }
            if (retired) rebuild[object].push_back(layer);
        }
    }
    return rebuild;
}

// A thermal correction changes competition for sources at a whole tool
// height. Do not reuse a partial ordering: even a skipped layer supplies
// the incoming tool of the next one.
static bool same_idle_purge_order(const ToolOrdering& frozen, const ToolOrdering& current)
{
    if (current.first_extruder() != frozen.first_extruder() ||
        current.last_extruder() != frozen.last_extruder() ||
        current.all_extruders() != frozen.all_extruders())
        return false;
    return std::equal(frozen.begin(), frozen.end(), current.begin(), current.end(),
        [](const LayerTools& a, const LayerTools& b) {
            return a.print_z == b.print_z && a.layer_height == b.layer_height &&
                   a.has_object == b.has_object && a.has_support == b.has_support &&
                   a.extruders == b.extruders && a.extruder_override == b.extruder_override &&
                   !IdlePurgeReplay::uses_mixed_paths(b) && !b.custom_gcode && !b.wiping_extrusions().is_anything_overridden();
        });
}

bool Print::replan_idle_purge_layers(const NoTowerPurgePlan& previous, FillTower::IdlePurgeDensityCache& density_cache)
{
    // Only the idle loop passes a previous map. Prepared surfaces and native
    // supports stay frozen for that export. A normal slice never enters here.
    if (!automatic_no_wipe_tower_mode_enabled(*this) ||
        has_wipe_tower() || needs_timelapse_tower() || m_config.print_sequence == PrintSequence::ByObject ||
        m_config.pathological_segment_protection_enable.value || !is_step_done(psWipeTower) ||
        !is_step_done(psSkirtBrim) || m_tool_ordering.empty() || !FlushReceiver::allocation_eligibility(*this))
        return false;
    // The support risk snapshot includes model fills. Let process_geometry()
    // rebuild it before exporting a revised idle purge plan.
    for (const PrintObject* object : m_objects)
        if (object->config().enable_island_detection.value ||
            object->get_shared_object() || object->zaa_slice_decision().is_supported() ||
            object->config().overhang_optimization.value || object->field_sdf_grid_ptr() ||
            !object->is_step_done(posPrepareInfill) || !object->is_step_done(posInfill) ||
            !object->is_step_done(posIroning) || !object->is_step_done(posSimplifyInfill) ||
            !object->is_step_done(posSimplifySupportPath) || !object->is_step_done(posZaaPathPlan))
            return false;

    // Include removals: dropping a thermal override can restore matrix demand
    // and can release both model and support reservations for other events.
    std::set<FillTower::LayerFilamentWipePackingTransition> changed;
    for (const auto& [key, value] : previous) {
        const auto it = m_no_tower_thermal_purge_volumes.find(key);
        if (it == m_no_tower_thermal_purge_volumes.end() || it->second != value)
            changed.insert(key);
    }
    for (const auto& entry : m_no_tower_thermal_purge_volumes)
        if (!previous.count(entry.first)) changed.insert(entry.first);

    std::set<double> heights;
    std::set<std::int64_t> target_heights;
    double last_z = -std::numeric_limits<double>::infinity();
    for (const LayerTools& tools : m_tool_ordering) {
        // Disjoint EPSILON windows ensure no unchanged ledger can reference
        // a model layer whose extrusion roots are about to be replaced.
        if (tools.print_z - last_z <= 2 * EPSILON || IdlePurgeReplay::uses_mixed_paths(tools) ||
            tools.custom_gcode || tools.extruder_override || tools.wiping_extrusions().is_anything_overridden())
            return false;
        last_z = tools.print_z;
        for (const auto& event : tools.wiping_extrusions().flush_receiver_plan().transitions) {
            const auto key = FillTower::layer_filament_wipe_packing_transition_key(
                tools.print_z, event.old_filament_id, event.new_filament_id);
            if (changed.erase(key)) {
                heights.insert(tools.print_z);
                target_heights.insert(FlushReceiver::make_density_event_key(tools.print_z, 0, 0, 0).print_z);
            }
        }
    }
    if (!changed.empty() || heights.empty() || heights.size() == m_tool_ordering.layer_tools().size())
        return false;

    std::map<PrintObject*, LayerPtrs> selected;
    for (PrintObject* object : m_objects)
        for (double z : heights)
            if (Layer* layer = object->get_layer_at_printz(z, EPSILON))
                selected[object].push_back(layer);

    PERF_START(wipe_tower)
    {
        std::lock_guard<std::mutex> lock(this->state_mutex());
        this->reset_all_steps();
    }
    this->set_started(psWipeTower);
    auto clear_selected_plans = [&] {
        for (LayerTools& tools : m_tool_ordering.layer_tools())
            if (heights.count(tools.print_z))
                tools.wiping_extrusions().flush_receiver_plan() = {};
    };
    clear_selected_plans();
    for (const auto& [object, layers] : selected) {
        object->invalidate_steps_without_cancel({posInfill, posIroning, posSimplifyInfill, posZaaPathPlan});
        for (const Layer* layer : layers)
            for (const LayerRegion* region : layer->regions()) {
                m_lockedzag_skin_infill_depths.erase(region);
                for (const Surface& surface : region->fill_surfaces.surfaces)
                    m_layer_filament_wipe_packing_sparse_infill_densities.erase(&surface);
            }
    }
    auto& targets = m_flush_receiver_density_targets;
    targets.erase(std::remove_if(targets.begin(), targets.end(), [&](const auto& target) {
        return target_heights.count(target.key.print_z) != 0;
    }), targets.end());

    // Each replaced root gets the ordinary fill, ironing and simplification
    // passes exactly once. Never simplify an already simplified clean layer.
    auto rebuild = [&](const std::map<PrintObject*, LayerPtrs>& work) {
        for (const auto& entry : work) {
            PrintObject* object = entry.first;
            const LayerPtrs& layers = entry.second;
            this->throw_if_canceled();
            object->rebuild_lockedzag_layers(layers);
            if (object->set_started(posSimplifyInfill)) {
                tbb::parallel_for(std::size_t(0), layers.size(), [&](std::size_t i) {
                    this->throw_if_canceled();
                    layers[i]->simplify_infill_extrusion_path();
                });
                object->set_done(posSimplifyInfill);
            }
            object->build_zaa_path_plans_flattened(nullptr);
        }
    };
    rebuild(selected);
    if (FillTower::model_density_mode_enabled(*this)) {
        // Infill can affect the tool list. Verify both the native planning
        // schedule and the final schedule used by skirt/brim and export.
        if (!same_idle_purge_order(m_tool_ordering, ToolOrdering(*this, -1, false)))
            return false;
        auto plan = FillTower::plan_model_density(*this, m_tool_ordering, &density_cache, &heights);
        const auto old_size = targets.size();
        targets.insert(targets.end(), plan.event_targets.begin(), plan.event_targets.end());
        std::inplace_merge(targets.begin(), targets.begin() + old_size, targets.end(),
            [](const auto& a, const auto& b) { return a.key.print_z < b.key.print_z; });
        if (!plan.sparse_infill_densities.empty()) {
            std::map<PrintObject*, LayerPtrs> growth;
            for (const auto& [object, layers] : selected)
                for (Layer* layer : layers)
                    if (std::any_of(layer->regions().begin(), layer->regions().end(), [&](const LayerRegion* region) {
                        const auto& surfaces = region->fill_surfaces.surfaces;
                        return std::any_of(surfaces.begin(), surfaces.end(), [&](const Surface& surface) {
                            return plan.sparse_infill_densities.count(&surface) != 0;
                        });
                    }))
                        growth[object].push_back(layer);
            m_layer_filament_wipe_packing_sparse_infill_densities.merge(plan.sparse_infill_densities);
            rebuild(growth);
        }
    }
    if (!same_idle_purge_order(m_tool_ordering, ToolOrdering(*this, -1, false)))
        return false;
    PERF_END(wipe_tower)

    std::size_t passes = 0;
    for (;;) {
        this->throw_if_canceled();
        ++passes;
        FlushReceiver::plan_receivers(*this, m_tool_ordering, &heights);
        const auto retired = retire_unused_receiver_skins(&heights);
        if (retired.empty()) break;
        clear_selected_plans();
        rebuild(retired);
    }

    this->set_done(psWipeTower);
    // The first-layer islands, support, skirt configuration and tool order
    // are unchanged. Keep the skirt, brim and their hulls together.
    this->set_started(psSkirtBrim);
    this->set_done(psSkirtBrim);
    BOOST_LOG_TRIVIAL(warning) << "[PERF][PARALLEL] [IdlePurgeReplan] heights=" << heights.size()
        << "/" << m_tool_ordering.layer_tools().size() << " receiver_passes=" << passes;
    return true;
}

void Print::process_geometry(long long* time_cost_with_cache, bool use_cache, bool requested_cached_input,
                             bool planned_execution, bool contact_retry, FillTower::IdlePurgeDensityCache* density_cache)
{
    long long start_time = 0, end_time = 0;
    const bool independent_no_wipe_slicing = no_wipe_tower_no_purge_mode_enabled(*this);
    if (independent_no_wipe_slicing) {
        // Keep valid slicing/perimeter caches, but recompute plate-dependent
        // infill and purge assignments for independently owned regions.
        use_cache = false;
        this->reset_all_steps();
        this->clear_lockedzag_skin_infill_depths();
        BOOST_LOG_TRIVIAL(warning)
            << "[NO_WIPE_TRACE] independent infill: perimeter caches retained"
            << " objects=" << m_objects.size();
    }

    // Detach every alias before clearing any owner's storage. Export plans are
    // per-run immutable snapshots; legacy caches carry no layer-band provenance.
    for (PrintObject *obj : m_objects) obj->clear_shared_object();
    std::shared_ptr<MultiDiameter::ModelGeometryCache> geometry_cache;
    if (planned_execution && !contact_retry) {
        std::scoped_lock lock(state_mutex());
        geometry_cache = m_model_geometry_cache;
    }
    const bool keep_model_schedule = geometry_cache && geometry_cache->matches(*this);
    if (is_multi_diameter_execution_candidate(m_config) && requested_cached_input && !keep_model_schedule) {
        use_cache = false;
        this->reset_all_steps();
        for (PrintObject *obj : m_objects) {
            obj->invalidate_all_steps_without_cancel();
            obj->reset_zaa_slice_state();
            obj->clear_support_layers();
            obj->clear_layers();
            obj->m_slicing_params.valid = false;
        }
        BOOST_LOG_TRIVIAL(warning) << "[K3 plate cache] legacy paths discarded; rebuilding the resolved layer schedule";
    }
    for (PrintObject *obj : m_objects) {
        if (independent_no_wipe_slicing) {
            // Already on the slicing thread; do not invoke UI cancellation.
            obj->invalidate_steps_without_cancel(
                {posInfill, posIroning, posSimplifyInfill, posZaaPathPlan});
        }
    }

    // Freeze each object's layer schedule and validate an explicit ZAA offset
    // before changing cache state, sharing or generating any geometry.
    // A tower move also preserves any object contact repairs that produced
    // these slices. Reverting their schedule here would discard valid paths.
    if (planned_execution && !contact_retry && !keep_model_schedule)
        this->prepare_model_contact_schedules(nullptr);
    if (keep_model_schedule)
        use_cache = false; // The live object steps own the input, not the imported legacy cache.
    std::vector<ZaaSlicePlaneOffsetObjectViolation> zaa_offset_violations;
    for (PrintObject *obj : m_objects) {
        obj->prepare_layer_schedule();
        const ZaaObjectSliceDecision &decision = obj->ensure_zaa_slice_decision();
        if (!decision.is_slice_plane_offset_limit_exceeded())
            continue;

        const ZaaSlicePlaneOffsetViolation *violation = decision.slice_plane_offset_violation();
        if (violation == nullptr)
            throw LogicError(_u8L("ZAA slice-plane offset decision is missing its violation details"));
        const ModelObject *model_object = obj->model_object();
        zaa_offset_violations.push_back({
            model_object == nullptr ? std::string() : model_object->name,
            *violation
        });
    }
    if (!zaa_offset_violations.empty()) {
        // Evaluate the message before moving the payload. Function-argument
        // evaluation order is unspecified, so constructing both inline could
        // otherwise format a moved-from (empty) violation list.
        const std::string error_message =
            format_zaa_slice_plane_offset_limit_error(zaa_offset_violations);
        throw ZaaSlicePlaneOffsetLimitError(
            error_message,
            std::move(zaa_offset_violations));
    }

    for (PrintObject *obj : m_objects)
        if (use_cache && obj->zaa_slice_decision().is_supported())
            obj->invalidate_slice_cache_preserving_zaa_state();

    auto zaa_slicing_geometry_is_same = [](const PrintObject* o1, const PrintObject* o2) {
        const ZaaObjectSliceDecision& d1 = o1->zaa_slice_decision();
        const ZaaObjectSliceDecision& d2 = o2->zaa_slice_decision();
        if (d1.slice_plane_mode() != d2.slice_plane_mode())
            return false;
        const PreparedLayerSchedule* s1 = o1->prepared_layer_schedule();
        const PreparedLayerSchedule* s2 = o2->prepared_layer_schedule();
        if (s1 == nullptr || s2 == nullptr || s1->size() != s2->size())
            return false;
        for (size_t i = 0; i < s1->size(); ++i) {
            const PreparedLayerInterval& l1 = (*s1)[i];
            const PreparedLayerInterval& l2 = (*s2)[i];
            if (l1.layer_index != l2.layer_index || l1.object_z_lower_mm != l2.object_z_lower_mm ||
                l1.object_z_upper_mm != l2.object_z_upper_mm || l1.outer_wall_width_mm != l2.outer_wall_width_mm ||
                l1.model_contact_exclusion != l2.model_contact_exclusion)
                return false;
        }
        const ZaaObjectGeometryPlan* p1 = d1.geometry_plan();
        const ZaaObjectGeometryPlan* p2 = d2.geometry_plan();
        if ((p1 == nullptr) != (p2 == nullptr))
            return false;
        if (p1 == nullptr)
            return true;
        if (p1->mode != p2->mode || p1->slice_plane_offset_mm != p2->slice_plane_offset_mm || p1->layers.size() != p2->layers.size())
            return false;
        for (size_t i = 0; i < p1->layers.size(); ++i) {
            const ZaaLayerGeometry& l1 = p1->layers[i];
            const ZaaLayerGeometry& l2 = p2->layers[i];
            if (l1.layer_index != l2.layer_index || l1.object_z_lower_mm != l2.object_z_lower_mm ||
                l1.object_z_upper_mm != l2.object_z_upper_mm || l1.slice_z_mm != l2.slice_z_mm ||
                l1.query_lower_z_mm != l2.query_lower_z_mm || l1.query_upper_z_mm != l2.query_upper_z_mm ||
                l1.outer_wall_width_mm != l2.outer_wall_width_mm || l1.slice_plane_mode != l2.slice_plane_mode)
                return false;
        }
        return true;
    };

    // ?????? Shared-object deduplication ??????
    auto is_print_object_geometry_the_same = [this, &zaa_slicing_geometry_is_same](const PrintObject* o1, const PrintObject* o2) -> bool {
        if (!zaa_slicing_geometry_is_same(o1, o2)) return false;
        if (o1->trafo().matrix() != o2->trafo().matrix()) return false;
        const ModelObject* m1 = o1->model_object();
        const ModelObject* m2 = o2->model_object();
        if (m1->volumes.size() != m2->volumes.size()) return false;
        if (active_texture_mapping_object_zone(*m1, texture_mapping_manager()) != nullptr ||
            active_texture_mapping_object_zone(*m2, texture_mapping_manager()) != nullptr) {
            // Bound execution roles are normalized to the same recipe even
            // when height ranges or materials select different target colors.
            // Shared layers must retain the follower's regional color identity.
            if (m1->layer_config_ranges.size() != m2->layer_config_ranges.size()) return false;
            auto r1 = m1->layer_config_ranges.begin();
            auto r2 = m2->layer_config_ranges.begin();
            for (; r1 != m1->layer_config_ranges.end(); ++r1, ++r2)
                if (r1->first != r2->first || r1->second.get() != r2->second.get()) return false;
            const auto material_target = [](const ModelVolume &volume) {
                const ModelMaterial *material = volume.material_id().empty() ? nullptr : volume.material();
                const ConfigOption *target = material == nullptr ? nullptr : material->config.option("extruder");
                return target == nullptr ? 0 : std::max(0, target->getInt());
            };
            for (size_t i = 0; i < m1->volumes.size(); ++i)
                if (material_target(*m1->volumes[i]) != material_target(*m2->volumes[i])) return false;
        }
        bool he1 = m1->config.has("extruder"), he2 = m2->config.has("extruder");
        if ((he1 != he2) || (he1 && m1->config.extruder() != m2->config.extruder())) return false;
        for (int i = 0; i < (int)m1->volumes.size(); i++) {
            const ModelVolume &v1 = *m1->volumes[i], &v2 = *m2->volumes[i];
            if (v1.type() != v2.type()) return false;
            if (v1.mesh_ptr() != v2.mesh_ptr()) return false;
            if (!(v1.get_transformation() == v2.get_transformation())) return false;
            bool ve1 = v1.config.has("extruder"), ve2 = v2.config.has("extruder");
            if ((ve1 != ve2) || (ve1 && v1.config.extruder() != v2.config.extruder())) return false;
            if (!v1.supported_facets.equals(v2.supported_facets)) return false;
            if (!v1.seam_facets.equals(v2.seam_facets)) return false;
            if (!v1.mmu_segmentation_facets.equals(v2.mmu_segmentation_facets)) return false;
            if (!v1.surface_color_data.equals(v2.surface_color_data)) return false;
            if (!v1.fuzzy_skin_facets.equals(v2.fuzzy_skin_facets)) return false;
            if (v1.config.get() != v2.config.get()) return false;
        }
        if (m1->config.get() != m2->config.get()) return false;
        if (m1->layer_height_profile.get() != m2->layer_height_profile.get()) return false;
        return true;
    };

    auto is_print_object_the_same = [&](const PrintObject* o1, const PrintObject* o2) {
        return !planned_execution && !independent_no_wipe_slicing && is_print_object_geometry_the_same(o1, o2);
    };

    // A plate-wide material change (even on a different object) can make previously
    // skipped provenance necessary. Aliases have already been detached above. Keep
    // valid producers on the reverse transition, including their native paths.
    if (!planned_execution && should_collect_support_receiver_metadata()) {
        std::scoped_lock lock(this->state_mutex());
        for (PrintObject* object : m_objects) {
            if (object->m_support_receiver_metadata_collected || object->support_layer_count() == 0)
                continue;
            // Imported paths lack generation evidence. Re-enter the native pipeline
            // instead of letting the cached-input branch mark support done.
            use_cache = false;
            if (object->is_step_done_unguarded(posSupportMaterial)) {
                object->invalidate_steps_without_cancel_unguarded(
                    {posSupportMaterial, posSimplifySupportPath, posZaaPathPlan, posDetectOverhangsForLift});
                this->invalidate_step_without_cancel(psSkirtBrim);
                this->invalidate_step_without_cancel(psWipeTower);
                this->invalidate_step_without_cancel(psGCodeExport);
            }
        }
    }

    // Detach shared-object aliases first, then drop owner layer/support data
    // that this process() run is going to rebuild. Must run on the slicing thread.
    this->release_previous_slice_memory();

    int object_count = (int)m_objects.size();
    std::set<PrintObject*> need_slicing_objects;
    std::set<PrintObject*> re_slicing_objects;

    // Supported objects had their layer cache invalidated above. Keep them out
    // of the initial set so the ordered pass below selects the first exact
    // Supported plan as the representative and shares later matches with it.

    if (!use_cache) {
        for (int idx = 0; idx < object_count; idx++) {
            PrintObject *obj = m_objects[idx];
            for (PrintObject *s : need_slicing_objects)
                if (is_print_object_the_same(obj, s)) { obj->set_shared_object(s); break; }
            if (!obj->get_shared_object())
                need_slicing_objects.insert(obj);
        }
    } else {
        for (int idx = 0; idx < object_count; idx++) {
            PrintObject *obj = m_objects[idx];
            if (obj->layer_count() > 0) need_slicing_objects.insert(obj);
        }
        for (int idx = 0; idx < object_count; idx++) {
            PrintObject *obj = m_objects[idx];
            if (need_slicing_objects.find(obj) == need_slicing_objects.end()) {
                bool found = false;
                for (PrintObject *s : need_slicing_objects)
                    if (is_print_object_the_same(obj, s)) { obj->set_shared_object(s); found = true; break; }
                if (!found) {
                    BOOST_LOG_TRIVIAL(warning) << boost::format(
                        "[PARALLEL] cannot find shared object for id %1%, will re-slice")
                        % obj->model_object()->instances[0]->loaded_id;
                    need_slicing_objects.insert(obj);
                    re_slicing_objects.insert(obj);
                }
            }
        }
    }

    BOOST_LOG_TRIVIAL(warning) << "[PARALLEL] need_slicing=" << need_slicing_objects.size()
        << " re_slicing=" << re_slicing_objects.size();

    // ?????? Parallel eligibility check ??????
    // Fallback to serial if any object lacks support or uses overhang_optimization
    // (overhang_optimization temporarily mutates shared region config ??? write race).
    // Note: thick_bridges no longer forces serial because prepare_infill() is now
    // executed before the parallel phase, ensuring fill_surfaces is fully populated.
    bool can_parallel = true;
    for (PrintObject *obj : need_slicing_objects) {
        if (!obj->has_support_material() || obj->config().overhang_optimization) {
            can_parallel = false;
            BOOST_LOG_TRIVIAL(warning)
                << "[PARALLEL] fallback to serial: object "
                << (!obj->has_support_material() ? "support disabled"
                    : "overhang_optimization");
            break;
        }
    }
    BOOST_LOG_TRIVIAL(warning) << "[PARALLEL] can_parallel=" << can_parallel;

    // ???????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????
    // Helper lambdas for each module (used in both parallel and serial paths)
    // ???????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????
    auto run_make_perimeters = [&]() {
        PERF_START(make_perimeters)
        std::vector<PrintObject*> wall_sources;
        for (PrintObject *obj : m_objects) {
            if (need_slicing_objects.count(obj)) {
                PrintObject* wall_source = nullptr;
                if (independent_no_wipe_slicing && !planned_execution && !obj->is_step_done(posPerimeters)) {
                    for (PrintObject* source : wall_sources) {
                        if (is_print_object_geometry_the_same(obj, source)) {
                            wall_source = source;
                            break;
                        }
                    }
                }
                if (wall_source != nullptr)
                    obj->copy_sliced_layers_and_perimeters(*wall_source);
                else
                    obj->make_perimeters();
                // Reuse only fresh wall output, before surface classification
                // and fill preparation have modified its internal surfaces.
                if (independent_no_wipe_slicing && !planned_execution && !obj->m_typed_slices)
                    wall_sources.push_back(obj);
            } else {
                if (obj->set_started(posSlice)) {
                    obj->publish_slice_warnings();
                    obj->set_done(posSlice);
                }
                if (obj->set_started(posPerimeters)) obj->set_done(posPerimeters);
            }
        }
        PERF_END(make_perimeters)
    };

    auto run_estimate_curled = [&]() {
        PERF_START(estimate_curled_extrusions)
        for (PrintObject *obj : m_objects) {
            if (need_slicing_objects.count(obj)) {
                obj->estimate_curled_extrusions();
            } else {
                if (obj->set_started(posEstimateCurledExtrusions))
                    obj->set_done(posEstimateCurledExtrusions);
            }
        }
        PERF_END(estimate_curled_extrusions)
    };

    // prepare_infill() populates fill_surfaces (including stBottomBridge marking).
    // Must run BEFORE the parallel phase so that generate_support_material() can
    // safely read fill_surfaces without racing against infill().
    // infill() internally calls prepare_infill() again, but set_started() makes
    // it a no-op the second time.
    auto run_prepare_infill = [&]() {
        PERF_START(prepare_infill)
        for (PrintObject *obj : m_objects) {
            if (need_slicing_objects.count(obj)) {
                obj->prepare_infill();
            } else {
                if (obj->set_started(posPrepareInfill)) obj->set_done(posPrepareInfill);
            }
        }
        PERF_END(prepare_infill)
    };

    auto run_infill = [&]() {
        PERF_START(infill)
        for (PrintObject *obj : m_objects) {
            if (need_slicing_objects.count(obj)) {
                obj->infill();
            } else {
                if (obj->set_started(posPrepareInfill)) obj->set_done(posPrepareInfill);
                if (obj->set_started(posInfill))        obj->set_done(posInfill);
            }
        }
        PERF_END(infill)
    };

    auto run_ironing = [&]() {
        PERF_START(ironing)
        for (PrintObject *obj : m_objects) {
            if (need_slicing_objects.count(obj)) {
                obj->ironing();
            } else {
                if (obj->set_started(posIroning)) obj->set_done(posIroning);
            }
        }
        PERF_END(ironing)
    };

    auto run_support = [&]() {
        if (automatic_no_wipe_tower_mode_enabled(*this)) {
            std::vector<PrintObject*> representatives;
            for (PrintObject* object : m_objects) {
                if (object->zaa_slice_decision().is_supported()) continue;
                auto found = std::find_if(representatives.begin(), representatives.end(),
                    [&](const PrintObject* candidate) { return is_print_object_geometry_the_same(object, candidate); });
                if (found == representatives.end()) representatives.push_back(object);
                else object->set_shared_support_object(*found);
            }
        }
        BOOST_LOG_TRIVIAL(error) << "generate_support_material start memory info " << log_memory_info();
        PERF_START(generate_support_material)
        tbb::parallel_for(tbb::blocked_range<int>(0, object_count),
            [this, &need_slicing_objects](const tbb::blocked_range<int>& range) {
                for (int i = range.begin(); i < range.end(); i++) {
                    PrintObject* obj = m_objects[i];
                    if (need_slicing_objects.count(obj) && obj->get_shared_support_object() == nullptr) {
                        obj->generate_support_material();
                    } else {
                        if (obj->set_started(posSupportMaterial)) obj->set_done(posSupportMaterial);
                    }
                }
            });
        for (PrintObject* object : m_objects)
            object->copy_support_layers_from_shared_object();
        PERF_END(generate_support_material)
        BOOST_LOG_TRIVIAL(error) << "generate_support_material end memory info " << log_memory_info();
    };

    auto run_detect_overhangs = [&](bool report_status) {
        PERF_START(detect_overhangs_for_lift)
        for (PrintObject *obj : m_objects) {
            if (need_slicing_objects.count(obj)) {
                obj->detect_overhangs_for_lift(report_status);
            } else {
                if (obj->set_started(posDetectOverhangsForLift))
                    obj->set_done(posDetectOverhangsForLift);
            }
        }
        PERF_END(detect_overhangs_for_lift)
    };

    // Density rebuilding can affect objects outside this run's original slice
    // selection. Their newly generated model paths still require simplification.
    std::set<PrintObject*> density_rebuilt_objects;
    auto run_simplify = [&]() {
        PERF_START(simplify_extrusion_path)
        for (PrintObject *obj : m_objects) {
            if ((!use_cache && need_slicing_objects.count(obj)) ||
                ( use_cache && re_slicing_objects.count(obj)) || density_rebuilt_objects.count(obj) ||
                !obj->is_step_done(posSimplifyInfill) ||
                !obj->is_step_done(posSimplifySupportPath)) {
                obj->simplify_extrusion_path();
            } else {
                if (obj->set_started(posSimplifyPath))        obj->set_done(posSimplifyPath);
                if (obj->set_started(posSimplifyInfill))      obj->set_done(posSimplifyInfill);
                if (obj->set_started(posSimplifySupportPath)) obj->set_done(posSimplifySupportPath);
            }
        }
        PERF_END(simplify_extrusion_path)
    };

    auto run_zaa_path_planning_stage = [&]() {
        PERF_START(zaa_path_plan)
        std::vector<PrintObject *> pending_objects;
        size_t total_samples = 0;
        for (PrintObject *obj : m_objects) {
            if (obj->is_step_done(posZaaPathPlan))
                continue;
            pending_objects.emplace_back(obj);
            if (!obj->zaa_slice_decision().is_supported())
                continue;

            this->throw_if_canceled();
            const size_t object_samples = obj->zaa_path_plan_sample_count();
            if (object_samples > std::numeric_limits<size_t>::max() - total_samples)
                throw LogicError(_u8L("ZAA path planning sample count overflow"));
            total_samples += object_samples;
        }

        auto process_pending_objects = [&](const ZaaPathPlanningProgress *progress) {
            if (pending_objects.empty())
                return;

            // Representatives own the Layer/ExtrusionPath storage aliased by
            // shared followers. Process them first even when cache selection
            // chose a representative later in m_objects.
            for (PrintObject *obj : pending_objects) {
                if (obj->get_shared_object() == nullptr)
                    obj->build_zaa_path_plans_flattened(
                        obj->zaa_slice_decision().is_supported() ? progress : nullptr);
            }
            for (PrintObject *obj : pending_objects) {
                if (obj->get_shared_object() != nullptr)
                    obj->build_zaa_path_plans_flattened(
                        obj->zaa_slice_decision().is_supported() ? progress : nullptr);
            }
            this->throw_if_canceled();
            for (const PrintObject *obj : pending_objects) {
                if (!obj->is_step_done(posZaaPathPlan))
                    throw LogicError(_u8L("ZAA path planning object did not complete"));
            }
        };

        if (total_samples == 0) {
            process_pending_objects(nullptr);
        } else {
            ZaaPlanningProgressReporter reporter(*this, total_samples);
            const ZaaPathPlanningProgress progress = reporter.callbacks();
            process_pending_objects(&progress);
            reporter.complete();
        }
        PERF_END(zaa_path_plan)
    };

    // ???????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????
    // Correctness verification helper
    // Logs key output sizes after each barrier so they can be diffed vs serial.
    // ???????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????
    auto verify_layer1 = [&]() {
        size_t total_layers = 0, total_lslices = 0;
        for (PrintObject *obj : need_slicing_objects) {
            total_layers  += obj->layer_count();
            for (const Layer *l : obj->layers()) total_lslices += l->lslices.size();
        }
        BOOST_LOG_TRIVIAL(warning)
            << "[PARALLEL][VERIFY] after Layer1(A): total_layers=" << total_layers
            << " total_lslices=" << total_lslices;
    };

    auto verify_layer2 = [&]() {
        size_t total_fills = 0, total_support_layers = 0, total_loverhangs = 0;
        for (PrintObject *obj : need_slicing_objects) {
            for (const Layer *l : obj->layers())
                for (const LayerRegion *lr : l->regions())
                    total_fills += lr->fills.entities.size();
            total_support_layers += obj->support_layer_count();
            for (const Layer *l : obj->layers())
                total_loverhangs += l->loverhangs.size();
        }
        BOOST_LOG_TRIVIAL(warning)
            << "[PARALLEL][VERIFY] after infill/support and auto-lift detection: total_fills=" << total_fills
            << " support_layers=" << total_support_layers
            << " loverhangs=" << total_loverhangs;
    };

    // ???????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????
    // MAIN PIPELINE
    // ???????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????
    // The production model plan owns the executable walls, fill, supports and
    // adhesion. Its source is the raw backup made by slice(). Native features
    // that inspect/modify fine-grid paths still require the complete pipeline.
    const bool slices_only = planned_execution && !use_cache && !independent_no_wipe_slicing &&
        texture_mapping_manager().zones().empty() && !VariableSection::enabled() &&
        std::none_of(m_objects.begin(), m_objects.end(), [](const PrintObject *obj) {
            return obj->config().enable_island_detection.value;
        });
    if (slices_only) {
        PERF_START(model_source_slices)
        for (PrintObject *obj : m_objects) {
            this->throw_if_canceled();
            obj->slice();
        }
        PERF_END(model_source_slices)
        // Keep support painting invalidation and the support-necessity warning.
        // Merged supports are generated later on the final model geometry.
        run_support();
        BOOST_LOG_TRIVIAL(info) << "[K3 model source] raw_slices_only=1 objects=" << m_objects.size();
    } else if (!use_cache) {
        // ?????? Layer 1: A (serial) ??????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????
        BOOST_LOG_TRIVIAL(warning) << "[PARALLEL] Layer1 start: make_perimeters + estimate_curled";
        run_make_perimeters();
        run_estimate_curled();
        verify_layer1();

        // V2 support temporarily replaces slices and reclassifies surfaces.
        // Check after wall generation, when modulation flags are available.
        // Infill and auto-lift must only see the restored printable geometry.
        if (can_parallel && std::any_of(need_slicing_objects.begin(), need_slicing_objects.end(),
                                       [](const PrintObject *obj) { return obj->uses_unmodulated_support_geometry(); })) {
            can_parallel = false;
            BOOST_LOG_TRIVIAL(debug) << "[PARALLEL] fallback to serial: Texture Mapping V2 support geometry";
        }

        if (can_parallel) {
            // ?????? prepare_infill (serial): ensure fill_surfaces is ready before parallel phase ??????
            BOOST_LOG_TRIVIAL(warning) << "[PARALLEL] Layer1.5: prepare_infill (serial, resolves fill_surfaces dependency)";
            run_prepare_infill();

            // Layer 2: infill and support in parallel; auto-lift detection follows below.
            BOOST_LOG_TRIVIAL(warning) << "[PARALLEL] Layer2 start: infill + support";
            auto _par_l2_t0 = std::chrono::high_resolution_clock::now();

            tbb::task_group g2;
            g2.run([&]{ run_infill(); });
            g2.run([&]{ run_support(); });
            g2.wait();


            double l2_ms = std::chrono::duration<double,std::milli>(
                std::chrono::high_resolution_clock::now() - _par_l2_t0).count();
            BOOST_LOG_TRIVIAL(warning) << "[PERF][PARALLEL] Layer2(B‖C) wall cost " << l2_ms << " ms";

            // ── Layer 3: ironing and lift detection write disjoint outputs. ──
            BOOST_LOG_TRIVIAL(warning) << "[PARALLEL] Layer3 start: ironing ‖ detect_overhangs";
            auto _par_l3_t0 = std::chrono::high_resolution_clock::now();

            // generate_support_material() and detect_overhangs_for_lift() both
            // write Layer::loverhangs, so lift detection starts after Layer 2.
            tbb::task_group g3;
            g3.run([&]{ run_ironing(); });
            g3.run([&]{ run_detect_overhangs(false); });
            g3.wait();
            this->set_status(71, L("Detect overhangs for auto-lift"));

            double l3_ms = std::chrono::duration<double,std::milli>(
                std::chrono::high_resolution_clock::now() - _par_l3_t0).count();
            BOOST_LOG_TRIVIAL(warning) << "[PERF][PARALLEL] Layer3(D‖E) wall cost " << l3_ms << " ms";
            verify_layer2();

        } else {
            // ?????? Serial fallback (identical to process()) ???????????????????????????????????????????????????????????????
            BOOST_LOG_TRIVIAL(warning) << "[PARALLEL] using serial fallback path";
            run_infill();
            run_ironing();
            run_support();
        }

    } else {
        // ?????? use_cache branch (incremental re-slice) ??????????????????????????????????????????????????????????????????????????????
        // Same as old process(): no parallel, strict serial order.
        for (PrintObject *obj : m_objects) {
            if (re_slicing_objects.count(obj) == 0) {
                if (obj->set_started(posSlice)) {
                    obj->publish_slice_warnings();
                    obj->set_done(posSlice);
                }
                if (obj->set_started(posPerimeters))            obj->set_done(posPerimeters);
                if (obj->set_started(posPrepareInfill))         obj->set_done(posPrepareInfill);
                if (obj->set_started(posInfill))                obj->set_done(posInfill);
                if (obj->set_started(posIroning))               obj->set_done(posIroning);
                if (obj->set_started(posSupportMaterial))       obj->set_done(posSupportMaterial);
            } else {
                obj->make_perimeters();
                obj->infill();
                obj->ironing();
                obj->generate_support_material();
                obj->estimate_curled_extrusions();
            }
        }

    }



    // Auto lift queries the live plate across all instances, even when
    // deposition uses detached model paths. Restore it after tree support.
    run_detect_overhangs(true);
    if (!slices_only && !use_cache && can_parallel)
        verify_layer2();

    // ?????? Common: copy shared object layers + wipe_tower (shared across all branches) ??????
    for (PrintObject *obj : m_objects) {
        if (need_slicing_objects.count(obj) == 0) {
            obj->copy_layers_from_shared_object();
            obj->copy_layers_overhang_from_shared_object();
        }
        // Incremental/alternative paths may mark posSlice done without calling slice().
        // Recover from the immutable untyped backup if no analysis was retained.
        if (obj->config().enable_island_detection.value && !obj->m_independent_island_analysis && !obj->m_layers.empty())
            obj->analyze_independent_islands();
    }
    // Objects with island detection always have native fills and support here.
    if (std::any_of(m_objects.begin(), m_objects.end(), [](const PrintObject *obj) {
            return obj->config().enable_island_detection.value && obj->m_independent_island_analysis;
        }))
        this->set_status(71, _u8L("Analyzing support collapse risk"));
    for (PrintObject *obj : m_objects) if (!obj->m_shared_object) obj->analyze_support_risk();
    for (PrintObject *obj : m_objects) if (obj->m_shared_object) obj->analyze_support_risk();

    // A follower can enable support receiving even if its shared producer
    // does not. Prepare the native support owned by any enabled object.
    std::map<const PrintObject*, FlushReceiver::TreeReceiverPreparation> support_receiver_owners;
    if (automatic_no_wipe_tower_mode_enabled(*this)) {
        for (const PrintObject* object : m_objects) {
            if (!no_tower_receiver_selection(m_config, object->config()).support)
                continue;
            const PrintObject* owner = object->get_shared_support_object();
            support_receiver_owners.try_emplace(owner != nullptr ? owner : object);
        }
    }
    auto finalize_support_receivers = [&] {
        for (PrintObject* object : m_objects) {
            auto owner = support_receiver_owners.find(object);
            if (owner != support_receiver_owners.end())
                owner->second.finalize(*object);
        }
    };

    if (this->set_started(psWipeTower)) {
        PERF_START(wipe_tower)
        // Discard prior source views before rebuilding model density and the final ledger.
        m_tool_ordering.clear();
        auto density_objects = [this](const std::map<const Surface*, float>& overrides) {
            std::set<PrintObject*> result;
            for (PrintObject* object : m_objects)
                for (const Layer* layer : object->layers())
                    for (const LayerRegion* region : layer->regions())
                        for (const Surface& surface : region->fill_surfaces.surfaces)
                            if (overrides.count(&surface))
                                result.insert(object->get_shared_object() != nullptr ? object->get_shared_object() : object);
            return result;
        };
        auto rebuild_density_objects = [&](const std::set<PrintObject*>& objects) {
            for (PrintObject* object : objects) {
                this->throw_if_canceled();
                object->rebuild_lockedzag_infill_after_skin_replan();
                density_rebuilt_objects.insert(object);
            }
            // Followers alias their representative's geometry. Rebuild it once;
            // final ZAA planning still visits representatives before followers.
            for (PrintObject* object : m_objects)
                if (objects.count(object->get_shared_object()))
                    density_rebuilt_objects.insert(object);
        };
        // Restore prior hint owners even when this edit exits automatic mode.
        // Otherwise their generated density can survive while its map is cleared.
        auto previous_density_objects =
            density_objects(m_layer_filament_wipe_packing_sparse_infill_densities);
        for (PrintObject* object : m_objects)
            for (const Layer* layer : object->layers())
                for (const LayerRegion* region : layer->regions())
                    if (m_lockedzag_skin_infill_depths.count(region))
                        previous_density_objects.insert(object->get_shared_object() != nullptr ? object->get_shared_object() : object);
        this->clear_lockedzag_skin_infill_depths();
        // Replanning starts from native model density, including an incremental
        // run that changed only a demand rather than sliced meshes.
        rebuild_density_objects(previous_density_objects);

        auto build_tool_ordering = [this, planned_execution]() -> const ToolOrdering* {
            m_wipe_tower_data.clear();
            m_tool_ordering.clear();
            // Model/support geometry is finalized by prepared execution later.
            // Never generate a legacy tower or mutate native wipe assignments
            // against the temporary fine-layer stack in this route.
            if (planned_execution) return nullptr;
            if (this->has_wipe_tower() || this->needs_timelapse_tower()) {
                this->_make_wipe_tower();
                // The camera-only tower does not participate in material
                // purging. In the no-tower mode, mark the model infill paths
                // after the camera tower has been planned so the normal G-code
                // material-change path can consume them.
                if (this->needs_timelapse_tower() && no_wipe_tower_no_purge_mode_enabled(*this))
                    mark_skeleton_flush_extrusions_for_tool_ordering(*this, m_wipe_tower_data.tool_ordering);
                return &m_wipe_tower_data.tool_ordering;
            }
            if (this->config().print_sequence != PrintSequence::ByObject
                || (this->config().print_sequence == PrintSequence::ByObject && this->num_object_instances() == 1)) {
                m_tool_ordering = ToolOrdering(*this, -1, false);
                if (m_tool_ordering.empty() || m_tool_ordering.last_extruder() == unsigned(-1))
                    throw Slic3r::SlicingError(L("The print is empty. The model is not printable with current print settings."));
                mark_skeleton_flush_extrusions_for_tool_ordering(*this, m_tool_ordering);
                return &m_tool_ordering;
            }
            return nullptr;
        };

        if (!planned_execution && automatic_no_wipe_tower_mode_enabled(*this)) {
            // Trial sources bind the same simplified native support groups used
            // by final export. Model-only rebuilding invalidates its own later
            // simplify/ZAA stages, and never mutates these support groups.
            run_simplify();
            // Seal enabled native support after its normal geometry processing.
            // Model density planning reads this receipt; finalization validates it.
            for (PrintObject* object : m_objects)
                if (support_receiver_owners.count(object) != 0) {
                    // Seal Organic native producer cohorts before receiver collection.
                    FlushReceiver::capture_native_organic_support_programs(*object);
                    FlushReceiver::capture_native_tree_continuity(*object, production_tree_program_admission());
                    // Ordinary shell programs retain their producer membership;
                    // seal only the final native roots after modulation and
                    // simplify. Missing cache provenance cannot be recreated
                    // from BodyShell tags during planning or export.
                    FlushReceiver::capture_native_ordinary_support_programs(*object);
                    // Organic retains its normal layer type and native contour sources.
                }
            finalize_support_receivers();
        }

        if (FillTower::model_density_mode_enabled(*this)) {
            if (const ToolOrdering* ordering = build_tool_ordering()) {
                // Native support stays fixed; models fill its actual event remainder.
                PERF_START(model_density_planning)
                auto plan = FillTower::plan_model_density(*this, *ordering, density_cache);
                PERF_END(model_density_planning)
                m_flush_receiver_density_targets = std::move(plan.event_targets);
                m_layer_filament_wipe_packing_sparse_infill_densities = std::move(plan.sparse_infill_densities);
                // Release the frozen ordering before rebuilding model infill.
                m_tool_ordering.clear();
                PERF_START(model_density_rebuild)
                rebuild_density_objects(density_objects(m_layer_filament_wipe_packing_sparse_infill_densities));
                PERF_END(model_density_rebuild)
            }
        } else if (!planned_execution && !automatic_no_wipe_tower_mode_enabled(*this) && print_has_lockedzag_skin_depth_replan_region(*this)) {
            // Automatic no-tower planning owns its entire ledger, including fallback.
            if (flush_into_skeleton_packing_mode_enabled(*this)) {
                // Reserve the final simplified volume before assigning tower purge.
                run_simplify();
                // Keep the UI density fixed. Rebuild only when a newly assigned
                // transition adds a protective depth from the transmittance matrix.
                for (;;) {
                    const ToolOrdering* planning_tool_ordering = build_tool_ordering();
                    if (planning_tool_ordering == nullptr ||
                        !update_lockedzag_skin_infill_depths_from_actual(*planning_tool_ordering, false))
                        break;
                    rebuild_lockedzag_infill_after_skin_replan();
                }
            } else {
                // Preserve the existing two-pass behavior for the remaining skin modes.
                const int lockedzag_replan_passes = 2;
                for (int pass = 0; pass < lockedzag_replan_passes; ++pass) {
                    const ToolOrdering* planning_tool_ordering = build_tool_ordering();
                    if (planning_tool_ordering == nullptr)
                        break;
                    const bool perform_density_search = pass + 1 < lockedzag_replan_passes;
                    if (!update_lockedzag_skin_infill_depths_from_actual(
                            *planning_tool_ordering, perform_density_search))
                        break;
                    rebuild_lockedzag_infill_after_skin_replan();
                }
            }
        }
        build_tool_ordering();
        this->set_done(psWipeTower);
        PERF_END(wipe_tower)
    }

    // ?????? Layer 4: G  SkirtBrim (serial, depends on F) ???????????????????????????????????????????????????????????????????????????
    if (this->set_started(psSkirtBrim)) {
        PERF_START(skirt_brim)
        this->set_status(70, L("Generating skirt & brim"));

        if (time_cost_with_cache)
            start_time = (long long)Slic3r::Utils::get_current_time_utc();

        m_skirt.clear();
        m_skirt_brim_groups.clear();
        m_has_shared_per_object_skirt = false;
        m_skirt_convex_hull.clear();
        m_first_layer_convex_hull.points.clear();

        // Planned adhesion uses final model/support footprints and real deposition heights.
        // Do not build a second set against the temporary fine-grid layers.
        if (!MultiDiameter::uses_adhesion_plan(*this)) {
            ToolOrdering tool_ordering;
            unsigned int initial_extruder_id = (unsigned int)-1;
            bool         has_wipe_tower = false;
            std::vector<const PrintInstance*> print_object_instances_ordering;
            std::vector<std::pair<coordf_t, std::vector<GCode::LayerToPrint>>> layers_to_print =
                GCode::collect_layers_to_print(*this, psSkirtBrim);
            std::vector<unsigned int> printExtruders;

            if (this->config().print_sequence == PrintSequence::ByObject) {
                print_object_instances_ordering = sort_object_instances_by_model_order(*this);
                const bool sequential = uses_per_object_sequential_layering();
                if (sequential && print_object_instances_ordering.size() != num_object_instances())
                    throw SlicingError(L("Unable to determine the print order of all objects. Check the object spacing and slice again."));
                for (const PrintInstance *instance : print_object_instances_ordering) {
                    const PrintObject &object = *instance->print_object;
                    tool_ordering = ToolOrdering(object, initial_extruder_id);
                    initial_extruder_id = tool_ordering.first_extruder();
                    if (initial_extruder_id == static_cast<unsigned int>(-1)) {
                        if (sequential)
                            throw SlicingError(L("The print is empty. The model is not printable with current print settings."));
                        continue;
                    }
                    // Check the generated paths as well as the assignments seen at preflight.
                    if (sequential && (tool_ordering.all_extruders().size() != 1 || initial_extruder_id + 1 != sequential_filament(object)))
                        throw SlicingError(sequential_filament_error(&object).string);
                    if (sequential || uses_per_object_vase_layering()) {
                        // The plate's lowest Z may precede this object's first physical layer.
                        printExtruders.push_back(initial_extruder_id);
                    } else
                        append(printExtruders, tool_ordering.tools_for_layer(layers_to_print.front().first).extruders);
                }
            } else {
                tool_ordering = this->tool_ordering();
                tool_ordering.assign_custom_gcodes(*this);
                has_wipe_tower     = this->has_wipe_tower() && tool_ordering.has_wipe_tower();
                initial_extruder_id = tool_ordering.first_extruder();
                print_object_instances_ordering = chain_print_object_instances(*this);
                append(printExtruders, tool_ordering.tools_for_layer(layers_to_print.front().first).extruders);
            }

            auto objectExtruderMap = getObjectExtruderMap(*this);
            std::vector<std::pair<ObjectID, unsigned int>> objPrintVec;
            for (const PrintInstance* instance : print_object_instances_ordering) {
                // Brim and Raft are mutually exclusive. In a mixed print, Print::has_brim()
                // may be true because of another object, so filter each object explicitly.
                if (!instance->print_object->has_brim())
                    continue;
                const ObjectID& pid = instance->print_object->id();
                bool exists = false;
                for (auto& p : objPrintVec) if (pid == p.first) { exists = true; break; }
                if (!exists && objectExtruderMap.find(pid) != objectExtruderMap.end())
                    objPrintVec.push_back({pid, objectExtruderMap.at(pid)});
            }

            m_brimMap.clear();
            m_supportBrimMap.clear();
            m_brimMapByInstance.clear();
            m_supportBrimMapByInstance.clear();
            m_objectBrimAreasByInstance.clear();
            m_first_layer_convex_hull.points.clear();
            if (this->has_brim()) {
                Polygons islands_area;
                make_brim(*this, this->make_try_cancel(), islands_area,
                          m_brimMap, m_supportBrimMap, m_brimMapByInstance, m_supportBrimMapByInstance,
                          objPrintVec, printExtruders, &m_objectBrimAreasByInstance);
                for (Polygon& poly : islands_area)
                    poly.douglas_peucker(SCALED_RESOLUTION);
                for (Polygon &poly : union_(this->first_layer_islands(), islands_area))
                    append(m_first_layer_convex_hull.points, std::move(poly.points));
            }

            if (has_skirt())
                _make_skirt();

            if (config().print_sequence == PrintSequence::ByObject &&
                config().skirt_type == stPerObject && m_has_shared_per_object_skirt) {
                throw SlicingError(L("Per-object skirts cannot fit between the objects in By object print sequence. Move the objects farther apart, reduce brim/skirt size, switch Skirt type to Combined, or switch Print sequence to By layer."));
            }
        } else {
            m_brimMap.clear();
            m_supportBrimMap.clear();
            m_brimMapByInstance.clear();
            m_supportBrimMapByInstance.clear();
            m_objectBrimAreasByInstance.clear();
        }

        this->finalize_first_layer_convex_hull();
        this->set_done(psSkirtBrim);
        PERF_END(skirt_brim)

        if (time_cost_with_cache) {
            end_time = (long long)Slic3r::Utils::get_current_time_utc();
            *time_cost_with_cache += end_time - start_time;
        }
    }

    // ?????? Common: path simplification, then 3D ZAA planning (after SkirtBrim) ??????
    // Never mark omitted native path steps done. A subsequent native slice
    // must build its own paths even when the mesh backup remains valid.
    if (!slices_only) {
        run_simplify();
        run_zaa_path_planning_stage();
    }
    this->ensure_final_filament_nozzle_compatibility();

    // Skirt/brim consumes only the frozen tool sequence, never receiver credit.
    // Publish producer metadata for the final paths before adapting any source
    // to the single support/tree/skeleton budget. Reprocessing rebuilds the
    // ledger against the current generation and cannot revive old reservations.
    if (automatic_no_wipe_tower_mode_enabled(*this)) {
        finalize_support_receivers();
        for (;;) {
            this->throw_if_canceled();
            FlushReceiver::plan_receivers(*this, m_tool_ordering);
            const auto rebuild_objects = retire_unused_receiver_skins();
            if (rebuild_objects.empty()) break;
            // A retired bright region cannot re-enter the allocator. Each pass
            // retires at least one region, so cleanup terminates without oscillation.
            for (LayerTools& tools : m_tool_ordering.layer_tools())
                tools.wiping_extrusions().flush_receiver_plan() = FlushReceiver::LayerPlan{};
            for (const auto& entry : rebuild_objects)
                entry.first->rebuild_lockedzag_infill_after_skin_replan();
            run_simplify();
            run_zaa_path_planning_stage();
        }
    }
}


bool Print::needs_no_tower_idle_timing() const
{
    if (is_step_done(psGCodeExport) || !no_wipe_tower_no_purge_mode_enabled(*this))
        return false;
    const auto channels = used_physical_extruders();
    return std::any_of(channels.begin(), channels.end(), [this](unsigned int channel) {
        return channel > 0 && m_config.filament_pre_flush_tower_time.get_at(channel - 1) > 0. &&
            m_config.filament_pre_flush_tower_volume.get_at(channel - 1) > 0.;
    });
}

// A zero credit can also mean that another transition owns a source or that
// density planning failed. Only reuse paths if no object can supply a source
// at all. This is the same fixed-body exclusion as collect_support().
bool Print::can_refresh_external_purge_budgets() const
{
    if (!m_no_tower_thermal_purge_volumes.empty() || !m_flush_receiver_density_targets.empty() ||
        !FlushReceiver::global_eligibility(*this))
        return false;
    for (const PrintObject* object : m_objects) {
        const auto& config = object->config();
        const auto selection = no_tower_receiver_selection(m_config, config);
        if (selection.model_enabled() ||
            (selection.support && config.support_filament.value == 0 && object->support_layer_count() > 0))
            return false;
    }
    for (const LayerTools& tools : m_tool_ordering) {
        const auto& plan = tools.wiping_extrusions().flush_receiver_plan();
        if (IdlePurgeReplay::uses_mixed_paths(tools) || tools.custom_gcode != nullptr || !plan.remainders.empty())
            return false;
        for (const auto& event : plan.transitions)
            if (!event.receivers.empty() || event.internal_credit_mm3 != 0. ||
                event.external_min_mm3 != 0. || event.external_mm3 != event.required_mm3)
                return false;
    }
    return true;
}

// First correction only: the frozen ledger still contains the matrix demand,
// and no skeleton floor or previous thermal adjustment needs to be removed.
void Print::refresh_external_purge_budgets(NoTowerPurgePlan revised)
{
    m_no_tower_thermal_purge_volumes = std::move(revised);
    for (LayerTools& tools : m_tool_ordering.layer_tools())
        for (auto& event : tools.wiping_extrusions().flush_receiver_plan().transitions) {
            const double thermal = no_tower_thermal_purge_volume(event.print_z, event.old_filament_id, event.new_filament_id);
            event.required_mm3 = std::max(event.required_mm3, thermal);
            event.external_mm3 = event.required_mm3;
        }
}

std::optional<Print::NoTowerPurgePlan> Print::revised_no_tower_idle_purge_plan(const GCode& gcode) const
{
    // A transition may occur several times at the same Z. Packing reserves the
    // largest demand for that key, and normal matrix purging supplies the floor.
    NoTowerPurgePlan measured;
    for (const auto& [key, volume] : gcode.no_tower_idle_purge_events())
        measured[key] = std::max(measured[key], volume);

    double worst_seconds = 0.;
    size_t corrections = 0;
    NoTowerPurgePlan revised;
    for (const auto& [key, volume] : measured) {
        const float base = flush_volume_from_matrix(m_config, key.old_extruder, key.new_extruder);
        const auto previous = m_no_tower_thermal_purge_volumes.find(key);
        const float planned = previous == m_no_tower_thermal_purge_volumes.end() ? 0.f : previous->second;
        const auto seconds = WipeTowerTiming::purge_timing_error(planned, volume, base,
            m_config.filament_pre_flush_tower_time.get_at(key.new_extruder), 0.f,
            m_config.filament_pre_flush_tower_volume.get_at(key.new_extruder));
        if (seconds) worst_seconds = std::max(worst_seconds, *seconds);
        // Keep verified allocations fixed while correcting other transitions.
        const bool correct = !seconds || *seconds > WipeTowerTiming::idle_tolerance_seconds;
        const float next = correct ? volume : planned;
        if (next > base) revised.emplace(key, next);
        if (correct) ++corrections;
    }
    for (const auto& [key, volume] : m_no_tower_thermal_purge_volumes)
        if (measured.find(key) == measured.end()) ++corrections;

    if (corrections == 0) {
        BOOST_LOG_TRIVIAL(info) << "[IdlePurge] verified " << gcode.no_tower_idle_purge_events().size()
            << " no-tower changes, maximum timing error " << worst_seconds << " s";
        return {};
    }
    BOOST_LOG_TRIVIAL(info) << "[IdlePurge] correcting " << corrections << " no-tower transitions";
    return revised;
}

// It is up to the caller to show an error message.
void Print::start_gcode_write(std::shared_ptr<const std::string> text, const std::string &path)
{
    // Serialize publications owned by this Print, including repeated destinations.
    wait_for_gcode_write();
    m_gcode_write_task = GCodeExportWriteTask::start(std::move(text), path);
}

void Print::start_gcode_write(std::shared_ptr<const GCodeExportPieces> pieces, const std::string &path)
{
    wait_for_gcode_write();
    m_gcode_write_task = GCodeExportWriteTask::start(std::move(pieces), path);
}

void Print::wait_for_gcode_write(bool complete_export)
{
    if (!m_gcode_write_task)
        return;
    try {
        // This wait is only a consumer barrier, never a delay before starting I/O.
        while (!m_gcode_write_task->wait_for(std::chrono::milliseconds(20)))
            throw_if_canceled();
        m_gcode_write_task->wait();
        throw_if_canceled();
        // Preserve release's advisory after successful publication, rather than
        // reporting it when the asynchronous writer has only been submitted.
        const auto double_wall_warnings = collect_double_wall_coverage_warnings(*this);
        if (!double_wall_warnings.empty()) {
            std::string warning = _u8L("Some double-wall mixed regions lack inner walls, which may affect the expected colors.");
            for (const auto& coverage : double_wall_warnings) {
                warning += "\n" + Slic3r::format(
                    _u8L("Object: %1%\nAffected height: Z %2% to %3% mm"),
                    coverage.object_name, coverage.first_print_z, coverage.last_print_z);
            }
            step_add_warning(psGCodeExport, PrintStateBase::WarningLevel::NON_CRITICAL, warning,
                             PrintStateBase::SlicingDoubleWallCoverage);
        }
        if (complete_export)
            set_done(psGCodeExport);
        m_gcode_write_task.reset();
    } catch (const std::system_error& error) {
        // The worker preserves the original OS error in its future. Translate
        // file publication failures to the export exception expected by callers.
        const std::string path = m_gcode_write_task->final_path();
        cancel_gcode_write();
        throw_if_canceled();
        throw Slic3r::RuntimeError("G-code export to " + path + " failed.\n" + error.what());
    } catch (...) {
        cancel_gcode_write();
        throw;
    }
}

void Print::cancel_gcode_write() noexcept
{
    if (!m_gcode_write_task)
        return;
    try {
        m_gcode_write_task->cancel();
        m_gcode_write_task->wait();
    } catch (...) {
        // Explicit cancellation/teardown cannot throw. Normal consumers use
        // wait_for_gcode_write(), which rethrows the original write failure.
    }
    m_gcode_write_task.reset();
}

namespace {

// Visit the same extrusion paths as ConflictChecker, without copying polylines.
// A loop's length is needed only for small-perimeter speed selection.
template<class Visitor>
static void visit_flush_paths(const ExtrusionEntityCollection& collection, const Visitor& visit)
{
    for (const ExtrusionEntity* entity : collection.entities) {
        if (const auto* nested = dynamic_cast<const ExtrusionEntityCollection*>(entity))
            visit_flush_paths(*nested, visit);
        else if (const auto* path = dynamic_cast<const ExtrusionPath*>(entity))
            visit(*path, 0.);
        else if (const auto* loop = dynamic_cast<const ExtrusionLoop*>(entity)) {
            const double length = loop->length();
            for (const auto& path : loop->paths)
                visit(path, length);
        } else if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(entity)) {
            for (const auto& path : multi->paths)
                visit(path, 0.);
        }
    }
}

// Use nominal speeds, before acceleration, cooling, travel and overhang
// slowdowns. Unknown roles contribute only their volumetric time.
static double flush_path_speed(const ExtrusionPath& path, double loop_length,
                               const PrintRegionConfig& region, size_t nozzle)
{
    const double outer = region.outer_wall_speed.get_at(nozzle);
    if (loop_length > 0. && is_perimeter(path.role()) && !is_bridge(path.role()) &&
        (path.get_overhang_degree() == 0 || path.get_overhang_degree() > 5) &&
        loop_length <= SMALL_PERIMETER_LENGTH(region.small_perimeter_threshold.get_at(nozzle))) {
        const auto& small = region.small_perimeter_speed.get_at(nozzle);
        return small.value == 0. ? outer * 0.5 : small.get_abs_value(outer);
    }
    switch (path.role()) {
    case erExternalPerimeter: return outer;
    case erPerimeter:         return region.inner_wall_speed.get_at(nozzle);
    case erInternalInfill:
    case erSkinInfill:        return region.sparse_infill_speed.get_at(nozzle);
    case erSolidInfill:       return region.internal_solid_infill_speed.get_at(nozzle);
    case erTopSolidInfill:    return region.top_surface_speed.get_at(nozzle);
    case erGapFill:           return region.gap_infill_speed.get_at(nozzle);
    case erBridgeInfill:      return region.bridge_speed.get_at(nozzle);
    case erInternalBridgeInfill:
        return nozzle_variant_abs_value(region.internal_bridge_speed, nozzle, region.bridge_speed.get_at(nozzle));
    case erFloatingVerticalShell:
        return nozzle_variant_abs_value(region.vertical_shell_speed, nozzle, region.internal_solid_infill_speed.get_at(nozzle));
    default: return 0.;
    }
}

enum class FlushEstimate { Probe, Volume, Paths };

static FlushEstimate estimate_single_color_flush(const Print& print, unsigned int tool)
{
    const auto& config = print.config();
    const double flow = config.filament_max_volumetric_speed.get_at(tool);
    const double interval = config.time_flush_interval.value;
    if (!(flow > 0.) || !std::isfinite(flow))
        return FlushEstimate::Probe;

    // Leave a margin for clipping, speed overrides and the first timer node.
    // Borderline cases are decided by the actual tower-free motion stream.
    constexpr double prediction_margin = 0.10;
    const double target = interval * (1. + prediction_margin);
    const size_t nozzle = get_physical_nozzle_index(config, tool);
    double volume_seconds = 0., path_seconds = 0.;
    for (const PrintObject* object : print.objects()) {
        const auto& layers = object->layers();
        if (layers.size() < 3)
            continue;
        const double copies = double(object->instances().size());
        const auto add = [&](const ExtrusionPath& path, double speed, double ratio) {
            if (path.is_force_no_extrusion() || !(path.mm3_per_mm > 0.) || path.has_path3())
                return;
            const double length = unscale<double>(path.length()) * copies;
            const double minimum = length * path.mm3_per_mm * std::clamp(ratio, 0., 1.) / flow;
            volume_seconds += minimum;
            path_seconds += speed > 0. ? std::max(minimum, length / speed) : minimum;
        };
        // Independent support layers need not share model layer indices.
        for (const SupportLayer* layer : object->support_layers()) {
            if (print.canceled())
                throw CanceledException();
            if (layer->print_z <= layers[0]->print_z || layer->print_z >= layers[layers.size() - 1]->print_z)
                continue;
            visit_flush_paths(layer->support_fills, [&](const ExtrusionPath& path, double) {
                const auto& c = object->config();
                const double speed = path.role() == erSupportMaterial ? c.support_speed.get_at(nozzle) :
                    path.role() == erSupportMaterialInterface ? c.support_interface_speed.get_at(nozzle) : 0.;
                add(path, speed, 1.);
            });
            if (volume_seconds >= target)
                return FlushEstimate::Volume;
        }
        for (size_t i = 1; i + 1 < layers.size(); ++i) {
            if (print.canceled())
                throw CanceledException();
            for (const LayerRegion* region : layers[i]->regions()) {
                const auto& c = region->region().config();
                const double ratio = c.print_flow_ratio.value * config.filament_flow_ratio.get_at(tool);
                const auto visit = [&](const ExtrusionPath& path, double loop_length) {
                    add(path, flush_path_speed(path, loop_length, c, nozzle), ratio);
                };
                visit_flush_paths(region->perimeters, visit);
                visit_flush_paths(region->fills, visit);
            }
            if (volume_seconds >= target)
                return FlushEstimate::Volume;
            if (path_seconds >= target)
                return FlushEstimate::Paths;
        }
    }
    return FlushEstimate::Probe;
}

// With one PrintObject the only new intersection can be with the tower.
// Check all placed instances and all support paths before ruling it out.
// Overlapping bounds still require the ordinary per-layer line test.
static bool single_color_tower_may_intersect(const Print& print, const FakeWipeTower& tower)
{
    if (print.objects().size() != 1)
        return true;
    BoundingBox tower_box, object_box;
    for (const auto& layer : tower.getFakeExtrusionPathsFromWipeTower2())
        for (const auto& path : layer)
            tower_box.merge(path.polyline.points);
    if (!tower_box.defined)
        return true;
    tower_box.translate(tower.plate_origin);
    const auto merge = [&](const ExtrusionPath& path, double) {
        object_box.merge(path.polyline.points);
    };
    const PrintObject* object = print.objects().front();
    for (const Layer* layer : object->layers()) {
        if (print.canceled())
            throw CanceledException();
        for (const LayerRegion* region : layer->regions()) {
            visit_flush_paths(region->perimeters, merge);
            visit_flush_paths(region->fills, merge);
        }
    }
    for (const SupportLayer* layer : object->support_layers()) {
        if (print.canceled())
            throw CanceledException();
        visit_flush_paths(layer->support_fills, merge);
    }
    if (!object_box.defined)
        return true;
    for (const auto& instance : object->instances()) {
        BoundingBox placed = object_box;
        placed.translate(instance.shift.x(), instance.shift.y());
        if (placed.overlap(tower_box))
            return true;
    }
    return false;
}

} // namespace

std::string Print::export_gcode(const std::string& path_template, GCodeProcessorResult* result, ThumbnailsGeneratorCallback thumbnail_cb, PlateObjectBitmapGeneratorCallback plate_object_bitmap_cb, const MultiDiameter::PreparedExecutionInput* execution_input,
                                MultiDiameter::ObjectPathConflictPolicy conflict_policy)
{
    set_outside_bed_tower_preview(nullptr);
    auto performance_scope = Diagnostics::performance("path.gcode.export", *this);
    bool compatibility_task_completed = false;
    ScopeGuard compatibility_task_guard([this, &compatibility_task_completed]() {
        if (!compatibility_task_completed)
            m_filament_compatibility_cache = {};
    });

    const bool no_tower_timing = needs_no_tower_idle_timing();

    // Mixed filaments use virtual IDs beyond the number of physical filament
    // presets, so G-code generation needs an expanded nozzle map. Keep that map
    // runtime-only: persisting it in Print's config makes the next apply() see a
    // false configuration change and invalidate the just-finished G-code.
    auto map_for_export = [this]() {
        return ScopeGuard([this, state = resolve_filament_mapping()]() mutable {
            restore_filament_mapping(std::move(state));
        });
    };
    auto export_mapping = std::make_optional(map_for_export());
    auto no_tower_mode_scope = cache_no_tower_purge_mode();

    this->ensure_final_filament_nozzle_compatibility();

    // Production routing and developer fixtures share the same owned input.
    // The fixture environment only opts into partial diagnostics / artifact copying.
    std::optional<MultiDiameter::PreparedExecutionInput> owned_execution_input;
    bool native_direct_export = false;
    std::string manual_execution_output;
    if (execution_input == nullptr) {
        const char *fixture_env = boost::nowide::getenv("CREALITY_K3_EXECUTION_FIXTURE");
        const std::string fixture_mode = fixture_env ? fixture_env : "";
        if (!fixture_mode.empty() && fixture_mode != "0" && fixture_mode != "basic" &&
            fixture_mode != "pause_resume" && fixture_mode != "model")
            throw SlicingError("CREALITY_K3_EXECUTION_FIXTURE must be basic, pause_resume, model or 0.");
        const bool partial_fixture = fixture_mode == "basic" || fixture_mode == "pause_resume";
        const bool model_execution = uses_multi_diameter_execution();
        native_direct_export = is_multi_diameter_execution_candidate(m_config) &&
            (m_single_diameter_layering_nozzle > EPSILON || uses_per_object_layering());
        if (uses_per_object_sequential_layering())
            BOOST_LOG_TRIVIAL(warning) << "[K3 execution route] route=native_by_object";
        else if (uses_per_object_vase_layering())
            BOOST_LOG_TRIVIAL(warning) << "[K3 execution route] route=native_vase";
        else if (native_direct_export)
            BOOST_LOG_TRIVIAL(warning) << "[K3 execution route] route=native_single_diameter nozzle="
                << m_single_diameter_layering_nozzle;
        if (model_execution || partial_fixture) {
            if (model_execution)
                if (auto error = MultiDiameter::validate_model_execution_mode(*this))
                    throw SlicingError(L("Multi-diameter") + ": " + error->message);
            MultiDiameter::ExecutionFixtureSettings settings;
            settings.stamp.owner_id = id().id;
            settings.stamp.revision = objects().empty() ? 1 :
                objects().front()->step_state_with_timestamp(posPerimeters).timestamp;
            settings.initial_filament = 0;
            settings.second_filament = 1;
            settings.tower_origin = Vec2d(20., 20.);
            auto prepared = [&]() -> MultiDiameter::PreparedExecutionResult {
                if (model_execution) {
                    std::shared_ptr<MultiDiameter::ModelGeometryCache> geometry_cache;
                    {
                        std::scoped_lock lock(state_mutex());
                        if (!m_model_geometry_cache)
                            m_model_geometry_cache = std::make_shared<MultiDiameter::ModelGeometryCache>();
                        geometry_cache = m_model_geometry_cache;
                    }
                    MultiDiameter::PlanStamp stamp;
                    stamp.owner_id = id().id;
                    // A plate snapshot covers all objects, placements and controls.
                    static std::atomic<size_t> next_execution_revision{1};
                    std::set<std::tuple<size_t, size_t, size_t, size_t>> retried_pairs;
                    bool report_remaining_conflict = false;
                    int plate_progress = 75;
                    std::function<bool()> retry_at_lower_cap;
                    const auto try_lower_cap = [&] {
                        auto retry = std::move(retry_at_lower_cap);
                        retry_at_lower_cap = {};
                        if (!retry) return false;
                        // A trial can fail after source validation published its geometry.
                        // Rebuild from the restored schedules, never from rejected paths.
                        geometry_cache->objects.clear();
                        return retry();
                    };
                    for (;;) {
                        this->throw_if_canceled();
                        stamp.revision = next_execution_revision.fetch_add(1, std::memory_order_relaxed);
                        MultiDiameter::DiagnosticAttempt diagnostics;
                        ContactSchedules pending_contact;
                        std::function<bool()> alternative;
                        try {
                            const auto policy = report_remaining_conflict ? MultiDiameter::ObjectPathConflictPolicy::Report :
                                                                           MultiDiameter::ObjectPathConflictPolicy::Reject;
                            // Only the first attempt may stop before infill. Every retry
                            // must reach the full audit with its own current layers.
                            std::function<bool(const MultiDiameter::ObjectPathConflict &)> prepare_early;
                            if (retried_pairs.empty() && policy == MultiDiameter::ObjectPathConflictPolicy::Reject)
                                prepare_early = [&](const MultiDiameter::ObjectPathConflict &hit) {
                                    return prepare_model_contact_schedules(&hit, &alternative, &pending_contact);
                                };
                            auto result = MultiDiameter::make_prepared_model_execution(
                                *this, stamp, policy, &plate_progress, geometry_cache.get(), prepare_early);
                            const auto *error = std::get_if<MultiDiameter::PlanError>(&result);
                            if (!error || error->tower_placement_failed() || !try_lower_cap())
                                return result;
                        } catch (const MultiDiameter::ObjectPathConflict &conflict) {
                            // The early probe orders lower/upper, the full audit orders by ID.
                            // Both orientations must consume the same single retry.
                            auto first = std::make_pair(conflict.first_object, conflict.first_instance);
                            auto second = std::make_pair(conflict.second_object, conflict.second_instance);
                            if (second < first) std::swap(first, second);
                            const auto pair = std::tuple_cat(first, second);
                            if (retried_pairs.insert(pair).second &&
                                (pending_contact.empty() ? prepare_model_contact_schedules(&conflict, &alternative) :
                                                          install_model_contact_schedules(std::move(pending_contact)))) {
                                retry_at_lower_cap = std::move(alternative);
                            } else if (conflict_policy == MultiDiameter::ObjectPathConflictPolicy::Reject) {
                                if (!try_lower_cap()) throw;
                            } else if (!retry_at_lower_cap) {
                                // All contact repairs are exhausted. Rebuild this same candidate
                                // through the tower and export checks, keeping its measured conflict.
                                diagnostics.archive_rejected();
                                report_remaining_conflict = true;
                                continue;
                            } else {
                                // A failed lower-cap trial may already have replaced the live layers.
                                // Restore just their schedules; never reuse paths bound to old layers.
                                ContactSchedules before_trial;
                                for (PrintObject *object : m_objects)
                                    if (const auto *schedule = object->prepared_layer_schedule())
                                        before_trial.emplace_back(object, *schedule);
                                if (!try_lower_cap()) {
                                    install_model_contact_schedules(std::move(before_trial));
                                    report_remaining_conflict = true;
                                }
                            }
                        } catch (const SlicingError &error) {
                            // Native planning can throw instead of returning a PlanError.
                            // Only a live contact trial has a one-shot alternative.
                            if (!try_lower_cap()) throw;
                            BOOST_LOG_TRIVIAL(warning) << "[K3 contact retry] " << error.what();
                        }
                        diagnostics.archive_rejected();
                        try {
                            process_with_layer_schedules(nullptr, false, true);
                        } catch (const SlicingError &) {
                            if (!try_lower_cap()) throw;
                            process_with_layer_schedules(nullptr, false, true);
                        }
                    }
                }
                return MultiDiameter::make_prepared_execution_fixture(*this, settings);
            }();
            if (const auto *error = std::get_if<MultiDiameter::PlanError>(&prepared)) {
                if (model_execution && error->tower_order_failure == MultiDiameter::TowerOrderFailure::BedBoundary) {
                    set_outside_bed_tower_preview(error->outside_bed_preview);
                    if (error->outside_bed_preview) {
                        const auto check = error->outside_bed_preview->check_bed(m_config, get_plate_index());
                        if (check.state == WipeTowerBedCheck::State::Outside) {
                            if (error->tower_relocation)
                                throw WipeTowerPlacementError(check.message(), get_modified_count(), error->tower_relocation);
                            throw SlicingError(check.message() + "\n" +
                                _u8L("No suitable position was found. Move the tower manually or free up space on the plate."));
                        }
                    }
                    throw SlicingError(prime_tower_outside_plate_message());
                }
                if (model_execution && error->tower_order_failure == MultiDiameter::TowerOrderFailure::Clearance)
                    throw SlicingError(error->message);
                if (model_execution && error->tower_order_failure == MultiDiameter::TowerOrderFailure::Capacity &&
                    m_config.wipe_tower_filament.value > 0)
                    throw SlicingError(_u8L("The prime tower has insufficient capacity with the selected wall filament. Try automatic wall filament selection.") +
                        "\n" + error->message);
                throw SlicingError((model_execution ? L("Multi-diameter") + ": " : "K3 execution fixture: ") + error->message);
            }
            owned_execution_input.emplace(
                std::get<MultiDiameter::PreparedExecutionInput>(std::move(prepared)));
            if (fixture_mode == "pause_resume") {
                auto &events = owned_execution_input->plan.events;
                auto pause = std::move(events.back());
                events.pop_back();
                pause.print_z = events[1].print_z;
                pause.layer = events[1].layer;
                events.insert(events.begin() + 2, std::move(pause));
                if (auto error = MultiDiameter::validate_prepared_execution_input(*this, *owned_execution_input))
                    throw SlicingError("K3 execution fixture: " + error->message);
            }
            execution_input = &*owned_execution_input;
            BOOST_LOG_TRIVIAL(warning) << "[K3 execution route] route="
                << (model_execution ? "multi_diameter" : "partial_fixture")
                << " entry=" << (fixture_mode.empty() || fixture_mode == "0" ? "normal" : fixture_mode)
                << " events=" << execution_input->plan.events.size();
        }
        if (!fixture_mode.empty() && fixture_mode != "0")
            if (const char *output = boost::nowide::getenv("CREALITY_K3_EXECUTION_FIXTURE_OUTPUT"))
                manual_execution_output = output;
    }
    ConflictResultOpt execution_conflict;
    if (execution_input && execution_input->has_model_plan() && !m_no_check && !m_config.machine_is_belt) {
        // An externally supplied plan must be checked against its own paths.
        const auto conflict = owned_execution_input ? execution_input->object_path_conflict :
            MultiDiameter::find_placed_execution_path_conflict(*execution_input, [this] { this->throw_if_canceled(); });
        if (conflict) {
            if (conflict_policy == MultiDiameter::ObjectPathConflictPolicy::Reject)
                throw *conflict;
            const PrintObject *first = get_object(ObjectID(conflict->first_object));
            const PrintObject *second = get_object(ObjectID(conflict->second_object));
            if (!first || !second || conflict->first_instance >= first->instances().size() ||
                conflict->second_instance >= second->instances().size())
                throw SlicingError("Multi-diameter path conflict refers to a missing object or placement.");
            const auto instance_name = [](const PrintObject &object, size_t index) {
                std::string name = object.model_object()->name;
                if (object.instances().size() > 1)
                    name += " (" + std::to_string(index + 1) + ")";
                return name;
            };
            execution_conflict.emplace(instance_name(*first, conflict->first_instance),
                instance_name(*second, conflict->second_instance), 0.5 * (conflict->bottom_z + conflict->top_z), first, second);
            execution_conflict->path_overlap = ConflictResult::PathOverlap {
                Vec2d(unscale<double>(conflict->plate_xy.x()), unscale<double>(conflict->plate_xy.y())),
                conflict->bottom_z, conflict->top_z};
            BOOST_LOG_TRIVIAL(warning) << "[K3 export path conflict] " << conflict->what();
        }
    }
    std::unique_ptr<GCodeProcessorResult> execution_result;
    if (execution_input && result == nullptr) {
        execution_result = std::make_unique<GCodeProcessorResult>();
        result = execution_result.get();
    }

    // output everything to a G-code file
    // The following call may die if the filename_format template substitution fails.
    BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " start ";

    std::string path = this->output_filepath(path_template);
    std::string message;
    if (!path.empty() && result == nullptr) {
        // Only show the path if preview_data is not set -> running from command line.
        message = L("Exporting G-code");
        message += " to ";
        message += path;
    } else
        message = L("Generating G-code");
    //DEFINE_PERFORMANCE_TEST("Generating G-code 80%");

    // The following line may die for multiple reasons.
    const Vec3d origin = get_plate_origin();
    auto make_generator = [&origin]() {
        auto generator = std::make_unique<GCode>();
        generator->set_gcode_offset(origin.x(), origin.y());
        return generator;
    };
    auto validate_footprint = [this]() {
        const auto error = validate_tower_on_plate(*wipe_tower_validation_footprint(*this));
        if (!error.string.empty())
            throw SlicingError(error.string);
    };
    std::unique_ptr<GCode> gcode;
    bool exported = false;
    if (!execution_input && no_tower_timing) {
        const bool external_only = can_refresh_external_purge_budgets();
        FillTower::IdlePurgeDensityCache density_cache;
        IdlePurgeReplay replay;
        SeamPlacer seams;
        size_t previous_moves = 0;
        constexpr int max_replans = 6;
        for (int pass = 0; ; ++pass) {
            throw_if_canceled();
            set_status(80, Slic3r::format(_u8L("Estimating idle purge timing (%1%/%2%)"), pass + 1, max_replans + 1));
            gcode = make_generator();
            // The first correction typically changes most layers. Capture the
            // second candidate for the smaller, later convergence steps.
            // Overhang sampling depends on model contours, not purge amounts.
            // Capture it from pass zero, before retaining any raw layer text.
            if (!external_only && !m_config.pathological_segment_protection_enable.value)
                replay.attach_timing(*gcode, pass > 0 ? &seams : nullptr, previous_moves);
            std::optional<NoTowerPurgePlan> revised;
            const bool reuse_paths = external_only && pass == 0;
            if (m_config.pathological_segment_protection_enable.value) {
                // The final export owns one-shot repair requests and live probe callbacks.
                gcode->analyze_idle_purges(this, path.c_str());
                revised = revised_no_tower_idle_purge_plan(*gcode);
            } else {
                gcode->m_collect_external_purges = reuse_paths;
                exported = gcode->do_export(this, path.c_str(), result, thumbnail_cb, plate_object_bitmap_cb, nullptr,
                    [&](const std::vector<float>&) {
                        revised = revised_no_tower_idle_purge_plan(*gcode);
                        if (revised && (!reuse_paths || !gcode->prepare_external_purge_reuse(*this, *revised)))
                            return false;
                        validate_footprint();
                        set_status(80, message);
                        throw_if_canceled();
                        return true;
                    });
            }
            if (!revised) break;
            if (pass == max_replans)
                throw SlicingError(_u8L("Unable to verify idle purge timing without a prime tower."));
            if (reuse_paths) {
                refresh_external_purge_budgets(std::move(*revised));
                BOOST_LOG_TRIVIAL(info) << "[IdlePurge] external-only: reused paths, "
                    << (exported ? "reused verified G-code" : "regenerating G-code");
                if (exported) break;
                // A changed or unverifiable template still needs motion timing.
                continue;
            }
            // A local replan edits infill and purge reservations only. Keep
            // the immutable candidate indices, never a chosen seam or motion.
            const auto previous_map = m_config.filament_map.values;
            previous_moves = gcode->m_processor.get_result().moves.size();
#if !defined(SLIC3R_DIAGNOSTICS_FINGERPRINT_ENABLED) && !defined(DEBUG_FILES)
            if (!external_only && !m_config.pathological_segment_protection_enable.value &&
                std::none_of(m_objects.begin(), m_objects.end(), [](const PrintObject* obj) {
                    return obj->config().seam_position.value == spRandom;
                }))
                seams.m_seam_per_object.swap(gcode->m_seam_placer.m_seam_per_object);
#endif
            gcode.reset();
            // Repack with the original filament mapping. Slicing resolves its
            // own mapping and retains valid perimeter caches.
            export_mapping.reset();
            auto previous = std::move(m_no_tower_thermal_purge_volumes);
            m_no_tower_thermal_purge_volumes = std::move(*revised);
            const bool local_replan = process_with_layer_schedules(nullptr, false, false, &density_cache, &previous);
            export_mapping.emplace(map_for_export());
            if (previous_map != m_config.filament_map.values)
                density_cache.clear();
            if (!local_replan || previous_map != m_config.filament_map.values) {
                seams.m_seam_per_object.clear();
                replay.invalidate_motion();
            }
        }
    }
    auto refresh_first_layer = [this]() {
        // Rebuild from model/brim geometry, excluding the previous skirt:
        // otherwise each timing pass would move the skirt outward again.
        m_first_layer_convex_hull.points.clear();
        m_skirt_convex_hull.clear();
        for (const Polygon& polygon : first_layer_islands())
            append(m_first_layer_convex_hull.points, polygon.points);
        for (const auto& brim : m_brimMap)
            brim.second.collect_points(m_first_layer_convex_hull.points);
        for (const auto& brim : m_supportBrimMap)
            brim.second.collect_points(m_first_layer_convex_hull.points);
        if (has_skirt())
            _make_skirt();
        finalize_first_layer_convex_hull();
    };
    if (!execution_input && has_wipe_tower() && m_regenerate_idle_purge_tower && !is_step_done(psGCodeExport)) {
        bool enabled = false;
        for (size_t tool = 0; tool < m_config.filament_diameter.size(); ++tool)
            enabled = enabled || (m_config.filament_pre_flush_tower_time.get_at(tool) > 0. &&
                                  m_config.filament_pre_flush_tower_volume.get_at(tool) > 0.);
        if (enabled) {
            // A G-code-only edit (for example speed or periodic flush settings)
            // can invalidate previous timing decisions without rebuilding the tower.
            // Copy the pristine generator for this export. Its mutable layer
            // cache dies with the last timing candidate, including on cancel.
            auto tower_generator = m_regenerate_idle_purge_tower;
            auto regenerate_tower = [&](const std::vector<float>& volumes) {
                tower_generator(volumes, nullptr);
            };
            regenerate_tower({});
            refresh_first_layer();

            constexpr int max_passes = 6;
            auto plan_matches = [this](const std::vector<float>& plan, const std::vector<float>& measured) {
                return WipeTowerTiming::same_tower_plan(plan, measured, m_normal_tower_purge_volumes);
            };
            auto check_tower_conflicts = [this]() {
                if (!m_no_check && !m_config.machine_is_belt.value)
                    m_conflict_result = ConflictChecker::find_inter_of_lines_in_diff_objs(
                        m_objects, std::optional<const FakeWipeTower*>{&m_fake_wipe_tower});
            };
            auto needs_purge = [this](const auto& change) {
                const int tool = change.new_tool;
                return tool >= 0 && change.initial_tool != tool && m_config.filament_pre_flush_tower_time.get_at(tool) > 0. &&
                    m_config.filament_pre_flush_tower_volume.get_at(tool) > 0. && m_config.filament_minimal_purge_on_wipe_tower.get_at(tool) > 0.;
            };
            const bool baseline_needs_purge = std::any_of(m_wipe_tower_data.tool_changes.begin(), m_wipe_tower_data.tool_changes.end(),
                [&](const auto& layer) { return std::any_of(layer.begin(), layer.end(), needs_purge); });

            IdlePurgeReplay replay;
            SeamPlacer seams;
            size_t previous_moves = 0;
            bool capture_model = true;
            const bool stable_seams = std::none_of(m_objects.begin(), m_objects.end(), [](const PrintObject* obj) {
                return obj->config().seam_position.value == spRandom;
            });
            auto measure = [&](const std::vector<float>& plan, WipeTowerTiming& trace) {
                gcode = make_generator();
                // The model stays frozen even on an analysis pass. If a
                // one-pass estimate misses, resume capture on the next trial.
                if (std::exchange(capture_model, true))
                    replay.attach_timing(*gcode, &seams, previous_moves);
                auto keep_motion = [&] {
                    previous_moves = gcode->m_processor.get_result().moves.size();
#if !defined(SLIC3R_DIAGNOSTICS_FINGERPRINT_ENABLED) && !defined(DEBUG_FILES)
                    if (stable_seams)
                        seams.m_seam_per_object.swap(gcode->m_seam_placer.m_seam_per_object);
#endif
                };
                auto matches = [&](const std::vector<float>& measured) {
                    const auto timing_error = trace.tower_timing_error(plan, measured, m_normal_tower_purge_volumes);
                    const bool matched = trace.accepted_schedule() && timing_error && *timing_error <= WipeTowerTiming::idle_tolerance_seconds;
                    if (matched)
                        BOOST_LOG_TRIVIAL(info) << "[IdlePurge] verified " << measured.size()
                            << " changes, maximum tower timing error " << *timing_error << " s";
                    return matched;
                };
                // Only the published export may consume a repair request or publish a live probe.
                if (m_config.pathological_segment_protection_enable.value || (plan.empty() && baseline_needs_purge)) {
                    gcode->analyze_idle_purges(this, (path + ".idle-purge-analysis").c_str(), &trace);
                    keep_motion();
                    if (!matches(gcode->idle_purge_events())) return false;
                    validate_footprint();
                    return true;
                }
                bool matched = false;
                exported = gcode->do_export(this, path.c_str(), result, thumbnail_cb, plate_object_bitmap_cb, nullptr,
                    [&](const std::vector<float>& measured) {
                        if (!matches(measured)) return false;
                        validate_footprint();
                        check_tower_conflicts();
                        set_status(80, message);
                        throw_if_canceled();
                        matched = true;
                        return true;
                    }, &trace);
                if (!exported) keep_motion();
                return matched;
            };
            const bool periodic = m_config.time_flush_interval.value > 0. && !m_config.time_flush_gcode.value.empty();
            std::optional<WipeTowerTiming> previous;
            auto verify = [&](const std::vector<float>& plan, WipeTowerTiming& timed) {
                if (!previous) return measure(plan, timed);
                timed.prefer_periodic_sites(&*previous);
                const bool matches = measure(plan, timed);
                timed.prefer_periodic_sites(nullptr);
                // An estimate can miss a future safe node. Discard that pass, and
                // use the first eligible node on a fresh measurement. A streamed
                // final export also needs the ordinary schedule if buffering failed.
                if (timed.accepted_schedule() && !(matches && !exported && timed.max_deferred_lateness() >= 0.)) {
                    if (exported && timed.max_deferred_lateness() >= 0.)
                        BOOST_LOG_TRIVIAL(info) << "[IdlePurge] maximum lateness of deferred periodic flush: "
                                                << timed.max_deferred_lateness() << " s";
                    return matches;
                }
                timed = WipeTowerTiming{};
                return measure(plan, timed);
            };
            auto status = [&](int pass) {
                throw_if_canceled();
                set_status(80, Slic3r::format(_u8L("Estimating idle purge timing (%1%/%2%)"), pass, max_passes));
            };

            std::vector<float> plan;
            bool verified = false;
            std::optional<std::vector<float>> fallback;
            status(1);
            std::optional<WipeTowerTiming::Layout> initial_layout = WipeTowerTiming::layout(*this);
            if (auto plateau = WipeTowerTiming::saturated_plan(*this, *initial_layout)) {
                try {
                    regenerate_tower(*plateau);
                    refresh_first_layer();
                    validate_footprint();
                    initial_layout = WipeTowerTiming::layout(*this);
                    fallback = plan;
                    plan = std::move(*plateau);
                } catch (const SlicingError& e) {
                    BOOST_LOG_TRIVIAL(debug) << "[IdlePurge] rejected initial tower: " << e.what();
                    regenerate_tower(plan);
                    refresh_first_layer();
                }
            }
            // Collect the baseline with the timed tower's real extrusion mode and
            // minimum volumes. In particular this includes its fine rows and walls.
            if (periodic && plan.empty() && baseline_needs_purge) {
                for (const auto& change : *initial_layout) {
                    const int tool = change.new_tool;
                    if (tool < 0 || change.id != plan.size()) { plan.clear(); break; }
                    const bool active = tool != change.old_tool && m_config.filament_pre_flush_tower_time.get_at(tool) > 0. &&
                        m_config.filament_pre_flush_tower_volume.get_at(tool) > 0.;
                    plan.push_back(active ? std::max(0.f, float(m_config.filament_minimal_purge_on_wipe_tower.get_at(tool))) : 0.f);
                }
                if (!plan.empty()) {
                    try {
                        regenerate_tower(plan);
                        refresh_first_layer();
                        initial_layout = WipeTowerTiming::layout(*this);
                    } catch (const SlicingError&) {
                        plan.clear();
                        regenerate_tower(plan);
                        refresh_first_layer();
                    }
                }
            }

            // A saturated estimate or a normal purge covering the entire
            // range usually needs just one measurement. Avoid retaining a
            // copy of all model text in that case. Always verify as usual.
            const auto at_limit = [&](const WipeTowerTiming::TowerSegment& change) {
                if (change.new_tool < 0 || change.id >= m_normal_tower_purge_volumes.size()) return false;
                const auto tool = size_t(change.new_tool);
                const double maximum = m_config.filament_pre_flush_tower_volume.get_at(tool);
                if (maximum <= 0. || m_config.filament_pre_flush_tower_time.get_at(tool) <= 0.) return true;
                const float planned = change.id < plan.size() ? plan[change.id] : 0.f;
                return std::max(planned, m_normal_tower_purge_volumes[change.id]) >=
                       std::max(float(maximum), float(m_config.filament_minimal_purge_on_wipe_tower.get_at(tool)));
            };
            capture_model = !std::all_of(initial_layout->begin(), initial_layout->end(), at_limit);

            // Each exact pass supplies the baseline for the next correction.
            // Never restart from an older measurement after a projection misses.
            for (int pass = 1; !verified && pass <= max_passes; ++pass) {
                if (pass > 1) status(pass);
                WipeTowerTiming trace;
                try {
                    verified = verify(plan, trace);
                } catch (const SlicingError&) {
                    if (!fallback) throw;
                    plan = std::move(*fallback);
                    regenerate_tower(plan);
                    refresh_first_layer();
                    trace = {};
                    initial_layout.reset();
                    verified = verify(plan, trace);
                }
                fallback.reset();
                if (verified) break;

                plan = gcode->idle_purge_events();
                gcode.reset();
                auto baseline = initial_layout ? std::move(*initial_layout) : WipeTowerTiming::layout(*this);
                initial_layout.reset();
                regenerate_tower(plan);

                if (periodic) previous = std::move(trace);
                const auto& timing = periodic ? *previous : trace;
                if (pass < max_passes && !baseline.empty()) {
                    auto proposed = plan;
                    std::function<void()> build_projected_mesh;
                    try {
                        for (int step = 0; step < max_passes; ++step) {
                            throw_if_canceled();
                            auto next = timing.predict(baseline, WipeTowerTiming::layout(*this), *this);
                            if (!next) break;
                            if (plan_matches(proposed, *next)) {
                                if (proposed != plan) {
                                    fallback = std::move(plan);
                                    plan = std::move(proposed);
                                }
                                break;
                            }
                            if (step + 1 == max_passes) break;
                            proposed = std::move(*next);
                            // Prediction reads tower paths/layout, not the preview mesh.
                            // Retain only the last candidate's mesh construction request.
                            tower_generator(proposed, &build_projected_mesh);
                            BOOST_LOG_TRIVIAL(info) << "[IdlePurge] recomputed tower from cached model timings";
                        }
                    } catch (const SlicingError& e) {
                        BOOST_LOG_TRIVIAL(debug) << "[IdlePurge] rejected projected tower: " << e.what();
                    } catch (...) {
                        // Preserve the same current-candidate mesh on cancellation.
                        if (build_projected_mesh) build_projected_mesh();
                        throw;
                    }
                    if (!fallback && proposed != plan)
                        regenerate_tower(plan);
                    else if (build_projected_mesh)
                        build_projected_mesh();
                }
                refresh_first_layer();
            }
            if (!verified) {
                WipeTowerTiming final_trace;
                if (!verify(plan, final_trace))
                    throw SlicingError(_u8L("Unable to verify idle purge timing for the prime tower."));
            }
            if (!exported)
                check_tower_conflicts();
        }
    }
    // Only the real plate tools count. Neither the ordinary tower preference
    // nor the existence of sparse infill is a prerequisite.
    if (!exported && !execution_input && m_config.single_color_time_flush_tower.value &&
        m_config.time_flush_interval.value > 0. && !m_config.time_flush_gcode.value.empty() &&
        m_config.print_sequence.value == PrintSequence::ByLayer && !m_config.spiral_mode.value &&
        !uses_multi_diameter_execution() && !is_step_done(psGCodeExport) &&
        m_tool_ordering.all_extruders().size() == 1 && actual_path_physical_extruders().size() == 1 &&
        !has_wipe_tower() && !needs_timelapse_tower()) {
        // A speed-only edit may retain the previous export's tower.
        const auto discard_tower = [this, &refresh_first_layer]() {
            m_wipe_tower_data.clear();
            m_wipe_tower_data.height = 0.f;
            m_wipe_tower_data.z_and_depth_pairs.clear();
            m_wipe_tower_data.bbx.reset();
            m_wipe_tower_data.stable_cone.points.clear();
            m_wipe_tower_data.wipe_tower_mesh_data.reset();
            m_tool_ordering = ToolOrdering(*this, -1, false);
            refresh_first_layer();
        };
        if (m_wipe_tower_data.single_color_time_flush)
            discard_tower();
        const auto estimate = estimate_single_color_flush(*this, m_tool_ordering.all_extruders().front());
        const bool predicted = estimate != FlushEstimate::Probe;
        // The two passes have different tower layouts. Reuse only immutable
        // model computations, never the abandoned probe's layer text or clock.
        const bool reuse_motion = !predicted && !m_config.pathological_segment_protection_enable.value;
        IdlePurgeReplay replay(0);
        SeamPlacer seams;
        size_t previous_moves = 0;
        if (!predicted) {
            // Use the ordinary in-memory output as the final file unless a
            // layer-end deadline interrupts it before publication.
            gcode = make_generator();
            gcode->m_probe_single_color_flush = true;
            if (reuse_motion)
                replay.attach_timing(*gcode, nullptr, 0);
            exported = gcode->do_export(this, path.c_str(), result, thumbnail_cb, plate_object_bitmap_cb);
            if (!exported && reuse_motion) {
                previous_moves = gcode->m_processor.get_result().moves.size();
#if !defined(SLIC3R_DIAGNOSTICS_FINGERPRINT_ENABLED) && !defined(DEBUG_FILES)
                if (std::none_of(m_objects.begin(), m_objects.end(), [](const PrintObject* obj) {
                        return obj->config().seam_position.value == spRandom;
                    }))
                    seams.m_seam_per_object.swap(gcode->m_seam_placer.m_seam_per_object);
#endif
            }
        }
        BOOST_LOG_TRIVIAL(info) << "[SingleColorTimeFlush] " <<
            (estimate == FlushEstimate::Volume ? "volume estimate" : predicted ? "path estimate" :
             exported ? "no flush" : "layer deadline");
        if (!exported) {
            gcode.reset();
            this->throw_if_canceled();
            _make_wipe_tower(true);
            if (m_wipe_tower_data.single_color_time_flush) {
                refresh_first_layer();
                validate_footprint();
                const auto clearance = layered_print_cleareance_valid(*this, nullptr, *wipe_tower_validation_footprint(*this));
                if (!clearance.string.empty())
                    throw SlicingError(clearance.string);
                gcode = make_generator();
                if (reuse_motion)
                    replay.attach_timing(*gcode, &seams, previous_moves);
                exported = gcode->do_export(this, path.c_str(), result, thumbnail_cb, plate_object_bitmap_cb);
                if (exported) {
                    if (!m_no_check && !m_config.machine_is_belt.value) {
                        m_conflict_result.reset();
                        if (single_color_tower_may_intersect(*this, m_fake_wipe_tower))
                            m_conflict_result = ConflictChecker::find_inter_of_lines_in_diff_objs(
                                m_objects, std::optional<const FakeWipeTower*>{&m_fake_wipe_tower});
                    }
                } else {
                    discard_tower();
                }
            }
        }
    }
    if (!exported) {
        if (!execution_input)
            validate_footprint();
        set_status(80, message);
        gcode = make_generator();
        if (execution_input && execution_input->has_model_plan())
            gcode->do_export_impl(this, path.c_str(), result, thumbnail_cb, plate_object_bitmap_cb,
                                  execution_input, {}, nullptr, owned_execution_input.has_value(),
                                  conflict_policy == MultiDiameter::ObjectPathConflictPolicy::Report ? &execution_conflict : nullptr);
        else
            gcode->do_export(this, path.c_str(), result, thumbnail_cb, plate_object_bitmap_cb, execution_input);
    }

    // The primary artifact is complete even if the optional engineering copy fails.
    if (!execution_input || execution_input->has_model_plan()) {
        m_print_statistics.total_layer_count = gcode->layer_count();
        m_print_uuid = gcode->get_gcode_uuid();
    }

    // BackgroundSlicingProcess still owns its original temporary file/result.
    // Copy only the successfully published fixture to the requested artifact.
    if (native_direct_export)
        wait_for_gcode_write();
    if ((owned_execution_input || native_direct_export) &&
        !manual_execution_output.empty() && manual_execution_output != path) {
        this->throw_if_canceled();
        const std::string copy_tmp = manual_execution_output + ".tmp";
        ScopeGuard cleanup_copy([&copy_tmp]() {
            boost::system::error_code ignored;
            boost::filesystem::remove(copy_tmp, ignored);
        });
        std::string copy_error;
        if (Slic3r::copy_file(path, copy_tmp, copy_error) != Slic3r::SUCCESS)
            throw SlicingError("Cannot save K3 execution fixture: " + copy_error);
        if (Slic3r::check_copy(path, copy_tmp) != Slic3r::SUCCESS)
            throw SlicingError("K3 execution fixture copy differs from the exported file.");
        this->throw_if_canceled();
        if (const auto error = Slic3r::rename_file(copy_tmp, manual_execution_output))
            throw SlicingError("Cannot publish K3 execution fixture: " + error.message());
        BOOST_LOG_TRIVIAL(info) << "K3 execution fixture saved: " << manual_execution_output;
    }

#if AUTOMATION_TOOL
    if (!execution_input && AutomationMgr::enabled()) {
        const auto primary_pathological_probe_result = result->pathological_probe_result;
        const auto primary_pathological_probe_ticket = result->pathological_probe_ticket;
        const auto primary_gcode_filename = result->filename;

        // ??????confi?????????????????????
        std::string full_config;
        GCode::append_full_config(*this, full_config);
        std::string fileDir = Slic3r::data_dir() + "/automation/config/";
        if (!fs::exists(fileDir)) {
            fs::create_directories(fileDir);
        }
        std::string   fileName               = AutomationMgr::getFileName();
        std::string   uniqueFilename         = AutomationMgr::generateUniqueFilename(fileDir, fileName, ".config");
        std::string   automation_config_path = fileDir + uniqueFilename;
        std::ofstream logFile(automation_config_path, std::ios::app);
        logFile << full_config << std::endl;
        logFile.close();

        // ??????gcode???????????????
        std::string automation_path = Slic3r::data_dir() + "/automation/gcode";

        if (!fs::exists(automation_path)) {
            fs::create_directories(automation_path);
        }
        std::string filename      = AutomationMgr::getFileName();
        std::string gcodeFilename = AutomationMgr::generateUniqueFilename(automation_path, filename, ".gcode");
        std::string gcodePath     = automation_path + "/" + gcodeFilename;
        GCode automation_gcode;
        const Vec3d automation_origin = get_plate_origin();
        automation_gcode.set_gcode_offset(automation_origin.x(), automation_origin.y());
        automation_gcode.do_export(this, gcodePath.c_str(), result, thumbnail_cb, plate_object_bitmap_cb);
        // The GUI decision applies to the primary export path, not the automation copy.
        result->pathological_probe_result = primary_pathological_probe_result;
        result->pathological_probe_ticket = primary_pathological_probe_ticket;
        result->filename = primary_gcode_filename;
    }

#endif


    //BBS
    if (result != nullptr) {
        if (execution_input)
            m_conflict_result = std::move(execution_conflict);
        result->conflict_result = m_conflict_result;
        //Creality
        result->toolpath_outside_result = m_toolpath_outside_result;
    }

    BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " end";

    // Prepared export already checked cancellation immediately before publishing.
    if (!execution_input)
        this->throw_if_canceled();
    compatibility_task_completed = true;
    return path;
}
bool slice_bl_function(const Slic3r::Model& model, const Slic3r::DynamicPrintConfig& config, const Slic3r::Calib_Params& _calibParams,
    const Slic3r::ThumbnailsList& thumbnailDatas, const TempParamater& tp, const int blType, const std::string& blName, const std::string& blDir, const std::string& resultDir) {
#ifdef _WIN32
    //---start baseline test 
    cxbaseline::BaseLineUtils::SetRootDirectory(blDir);
    cxbaseline::BaseLineUtils::SetCompareDirectory(resultDir);
    std::string error_text = "";
    switch (blType)
    {
    case 0:
        cxbaseline::BaseLineUtils::SetBaselineType(cxbaseline::BaseLineType::NormalRun);
        break;
    case 1:
        cxbaseline::BaseLineUtils::SetBaselineType(cxbaseline::BaseLineType::Generate);
        break;
    case 2:
        cxbaseline::BaseLineUtils::SetBaselineType(cxbaseline::BaseLineType::Compare);
        break;
    case 3:
        cxbaseline::BaseLineUtils::SetBaselineType(cxbaseline::BaseLineType::Update);
        break;
    default:
        cxbaseline::BaseLineUtils::SetBaselineType(cxbaseline::BaseLineType::NormalRun);
        break;
    }
    if (cxbaseline::BaseLineUtils::IsRunBaselineEnable())
    {
        cxbaseline::Baseline* baseline = cxbaseline::BaseLineUtils::CreateBaseline(BaseLineOrcaInputName);

        auto orca_inpute_baseline = dynamic_cast<cxbaseline::BaselineOrcaInput*>(baseline);
        orca_inpute_baseline->SetName(blName);
        orca_inpute_baseline->Add(&model);
        orca_inpute_baseline->Add(&config);
        //orca_inpute_baseline->Add(&tp);
        //orca_inpute_baseline->Add(&_calibParams);
        //orca_inpute_baseline->Add(&thumbnailDatas);

        bool ret = cxbaseline::BaseLineUtils::RunBaseline(baseline);
        cxbaseline::BaseLineUtils::RemoveBaseline(baseline);
        return ret;
    }
#endif
    return true;
}

void Print::_make_skirt()
{
    m_skirt_brim_groups.clear();
    m_has_shared_per_object_skirt = false;
    for (PrintObject *object : m_objects)
        object->m_skirt.clear();

    if (m_config.skirt_type == stPerObject) {
        struct CoverageAtZ {
            coordf_t    print_z { 0. };
            Polygons    polygons;
            BoundingBox bbox;
        };
        struct InstanceFootprint {
            ObjectInstanceID          identity;
            PrintObject              *object { nullptr };
            Points                    skirt_points;
            std::vector<coordf_t>     skirt_print_zs;
            std::vector<CoverageAtZ>  extrusion_coverage;
            Polygons                  brim_coverage;
            BoundingBox               brim_bbox;
        };
        struct WorkingGroup {
            size_t                    root { size_t(-1) };
            std::vector<size_t>       members;
            Points                    skirt_points;
            std::vector<coordf_t>     skirt_print_zs;
            ExtrusionEntityCollection skirt;
            Polygons                  skirt_coverage;
            BoundingBox               skirt_bbox;
        };

        const bool sequential = uses_per_object_sequential_layering();
        const auto extruders = this->extruders();
        if (extruders.empty())
            return;

        size_t skirt_loops = size_t(m_config.skirt_loops.value);
        if (this->has_infinite_skirt() && skirt_loops == 0)
            skirt_loops = 1;
        if (skirt_loops == 0)
            return;

        auto append_unique_z = [](std::vector<coordf_t> &zs, coordf_t z) {
            if (std::none_of(zs.begin(), zs.end(), [z](coordf_t value) { return std::abs(value - z) < EPSILON; }))
                zs.push_back(z);
        };
        auto contains_z = [](const std::vector<coordf_t> &zs, coordf_t z) {
            return std::any_of(zs.begin(), zs.end(), [z](coordf_t value) { return std::abs(value - z) < EPSILON; });
        };
        auto translate_polygons = [](Polygons &polygons, const Point &shift) {
            for (Polygon &polygon : polygons)
                polygon.translate(shift);
        };
        auto append_coverage = [](std::vector<CoverageAtZ> &coverage, coordf_t print_z, Polygons polygons) {
            if (polygons.empty())
                return;
            auto found = std::find_if(coverage.begin(), coverage.end(), [print_z](const CoverageAtZ &entry) {
                return std::abs(entry.print_z - print_z) < EPSILON;
            });
            if (found == coverage.end()) {
                CoverageAtZ entry;
                entry.print_z = print_z;
                entry.polygons = union_(polygons);
                entry.bbox = get_extents(entry.polygons);
                coverage.push_back(std::move(entry));
            } else {
                append(found->polygons, std::move(polygons));
                found->polygons = union_(found->polygons);
                found->bbox = get_extents(found->polygons);
            }
        };
        auto overlaps_with_area = [](const Polygons &lhs, const BoundingBox &lhs_bbox,
                                     const Polygons &rhs, const BoundingBox &rhs_bbox) {
            if (lhs.empty() || rhs.empty() || !lhs_bbox.defined || !rhs_bbox.defined || !lhs_bbox.overlap(rhs_bbox))
                return false;
            const ExPolygons overlap = intersection_ex(lhs, rhs);
            const double minimum_area = double(SCALED_EPSILON) * double(SCALED_EPSILON);
            return std::abs(area(overlap)) > minimum_area;
        };

        auto make_skirt_for_points = [&](const PrintObject &object, const Points &points, ExtrusionEntityCollection &dst, bool collect_hull) {
            dst.clear();
            if (points.size() < 3)
                return;

            const Flow flow = skirt_flow(&object);
            const float spacing = flow.spacing();
            const double mm3_per_mm = flow.mm3_per_mm();
            const unsigned int filament = sequential_filament(object);
            const size_t tool_count = filament ? 1 : extruders.size();
            const Polygon hull = Geometry::convex_hull(points);
            float distance = float(scale_(m_config.skirt_distance.value) - spacing / 2.);
            std::vector<coordf_t> extruded_length(tool_count, 0.);
            std::vector<double> extruders_e_per_mm;
            if (m_config.min_skirt_length.value > 0) {
                for (size_t i = 0; i < tool_count; ++i) {
                    const unsigned int tool = filament ? filament - 1 : extruders[i];
                    extruders_e_per_mm.push_back(Extruder(tool, &m_config, m_config.single_extruder_multi_material).e_per_mm(mm3_per_mm));
                }
            }
            for (size_t loops_remaining = skirt_loops, extruder_idx = 0; loops_remaining > 0; --loops_remaining) {
                this->throw_if_canceled();
                distance += float(scale_(spacing));
                Polygons loops = offset(hull, distance, ClipperLib::jtRound, float(scale_(0.1)));
                Geometry::simplify_polygons(loops, scale_(0.05), &loops);
                if (loops.empty())
                    break;

                ExtrusionLoop loop(elrSkirt);
                loop.paths.emplace_back(ExtrusionPath(ExtrusionPath(
                    erSkirt, float(mm3_per_mm), flow.width(), flow.height())));
                loop.paths.back().polyline = loops.front().split_at_first_point();
                dst.append(std::move(loop));

                if (m_config.min_skirt_length.value > 0) {
                    extruded_length[extruder_idx] +=
                        unscale<double>(loops.front().length()) * extruders_e_per_mm[extruder_idx];
                    if (extruded_length[extruder_idx] < m_config.min_skirt_length.value) {
                        if (loops_remaining == 1)
                            ++loops_remaining;
                    } else if (extruder_idx + 1 < tool_count) {
                        ++extruder_idx;
                    }
                }
            }
            dst.reverse();

            if (collect_hull)
                for (Polygon &polygon : offset(hull, distance + 0.5f * float(scale_(spacing)),
                                               ClipperLib::jtRound, float(scale_(0.1))))
                    append(m_skirt_convex_hull, std::move(polygon.points));
        };

        std::map<PrintObject *, std::vector<coordf_t>> skirt_zs_by_object;
        std::vector<coordf_t> all_skirt_zs;
        for (PrintObject *object : m_objects) {
            ToolOrdering object_tools(*object, unsigned(-1), false);
            std::vector<coordf_t> &object_zs = skirt_zs_by_object[object];
            const size_t layer_limit = this->has_infinite_skirt() ? std::numeric_limits<size_t>::max() :
                std::max<size_t>(1, size_t(m_config.skirt_height.value));
            for (const LayerTools &layer_tools : object_tools) {
                if (!layer_tools.has_skirt || layer_tools.extruders.empty())
                    continue;
                append_unique_z(object_zs, layer_tools.print_z);
                append_unique_z(all_skirt_zs, layer_tools.print_z);
                if (object_zs.size() >= layer_limit)
                    break;
            }
        }
        std::sort(all_skirt_zs.begin(), all_skirt_zs.end());

        std::vector<InstanceFootprint> footprints;
        for (PrintObject *object : m_objects) {
            const std::vector<coordf_t> &object_skirt_zs = skirt_zs_by_object[object];
            if (object_skirt_zs.empty())
                continue;
            const coordf_t skirt_height_z = object_skirt_zs.back();

            Points local_skirt_points;
            for (const Layer *layer : object->layers()) {
                if (layer->print_z > skirt_height_z + EPSILON)
                    break;
                for (const ExPolygon &slice : layer->lslices)
                    append(local_skirt_points, slice.contour.points);
            }
            for (const SupportLayer *layer : object->support_layers()) {
                if (layer->print_z > skirt_height_z + EPSILON)
                    break;
                layer->support_fills.collect_points(local_skirt_points);
            }

            for (size_t instance_idx = 0; instance_idx < object->instances().size(); ++instance_idx) {
                this->throw_if_canceled();
                const PrintInstance &instance = object->instances()[instance_idx];
                const ObjectInstanceID identity{ object->id(), instance_idx };
                InstanceFootprint footprint;
                footprint.identity = identity;
                footprint.object = object;
                footprint.skirt_print_zs = object_skirt_zs;
                footprint.skirt_points = local_skirt_points;
                for (Point &point : footprint.skirt_points)
                    point += instance.shift;

                if (auto brim_area = m_objectBrimAreasByInstance.find(identity);
                    brim_area != m_objectBrimAreasByInstance.end()) {
                    for (const ExPolygon &area : brim_area->second)
                        append(footprint.skirt_points, area.contour.points);
                }
                auto append_brim_coverage = [&footprint, &identity](
                    const std::map<ObjectInstanceID, ExtrusionEntityCollection> &brims) {
                    if (auto brim = brims.find(identity); brim != brims.end() && !brim->second.empty())
                        append(footprint.brim_coverage, brim->second.polygons_covered_by_width(0.f));
                };
                append_brim_coverage(m_brimMapByInstance);
                append_brim_coverage(m_supportBrimMapByInstance);
                if (!footprint.brim_coverage.empty()) {
                    footprint.brim_coverage = union_(footprint.brim_coverage);
                    footprint.brim_bbox = get_extents(footprint.brim_coverage);
                }

                for (const Layer *layer : object->layers()) {
                    if (!(sequential && layer->bottom_z() < EPSILON) && !contains_z(all_skirt_zs, layer->print_z))
                        continue;
                    Polygons layer_coverage;
                    for (const LayerRegion *region : layer->regions()) {
                        region->perimeters.polygons_covered_by_width(layer_coverage, 0.f);
                        region->fills.polygons_covered_by_width(layer_coverage, 0.f);
                    }
                    translate_polygons(layer_coverage, instance.shift);
                    append_coverage(footprint.extrusion_coverage, layer->print_z, std::move(layer_coverage));
                }
                for (const SupportLayer *layer : object->support_layers()) {
                    if (!(sequential && layer->bottom_z() < EPSILON) && !contains_z(all_skirt_zs, layer->print_z))
                        continue;
                    Polygons layer_coverage = layer->support_fills.polygons_covered_by_width(0.f);
                    translate_polygons(layer_coverage, instance.shift);
                    append_coverage(footprint.extrusion_coverage, layer->print_z, std::move(layer_coverage));
                }
                footprints.push_back(std::move(footprint));
            }
        }
        if (footprints.empty())
            return;

        std::vector<size_t> parent(footprints.size());
        for (size_t idx = 0; idx < parent.size(); ++idx)
            parent[idx] = idx;
        auto find_parent = [&parent](size_t idx) {
            while (parent[idx] != idx) {
                parent[idx] = parent[parent[idx]];
                idx = parent[idx];
            }
            return idx;
        };
        auto unite = [&parent, &find_parent](size_t lhs, size_t rhs) {
            lhs = find_parent(lhs);
            rhs = find_parent(rhs);
            if (lhs == rhs)
                return false;
            if (rhs < lhs)
                std::swap(lhs, rhs);
            parent[rhs] = lhs;
            return true;
        };

        auto build_groups = [&]() {
            std::map<size_t, size_t> root_to_group;
            std::vector<WorkingGroup> groups;
            for (size_t idx = 0; idx < footprints.size(); ++idx) {
                const size_t root = find_parent(idx);
                auto [position, inserted] = root_to_group.emplace(root, groups.size());
                if (inserted) {
                    WorkingGroup group;
                    group.root = root;
                    groups.push_back(std::move(group));
                }
                WorkingGroup &group = groups[position->second];
                group.members.push_back(idx);
                append(group.skirt_points, footprints[idx].skirt_points);
                for (coordf_t print_z : footprints[idx].skirt_print_zs)
                    append_unique_z(group.skirt_print_zs, print_z);
            }
            for (WorkingGroup &group : groups) {
                std::sort(group.skirt_print_zs.begin(), group.skirt_print_zs.end());
                make_skirt_for_points(*footprints[group.root].object, group.skirt_points, group.skirt, false);
                if (!group.skirt.empty()) {
                    group.skirt_coverage = group.skirt.polygons_covered_by_width(0.f);
                    group.skirt_coverage = union_(group.skirt_coverage);
                    group.skirt_bbox = get_extents(group.skirt_coverage);
                }
            }
            return groups;
        };

        // Orca migration: this compatibility layer keeps Orca's group ownership,
        // but unions groups only for positive overlap of actual extrusion coverage.
        size_t rounds = 0;
        for (;;) {
            this->throw_if_canceled();
            bool changed = false;
            std::vector<WorkingGroup> groups = build_groups();

            for (size_t lhs = 0; lhs < groups.size(); ++lhs) {
                for (size_t rhs = lhs + 1; rhs < groups.size(); ++rhs) {
                    // Different first-layer heights still occupy the same bed.
                    bool shares_layer = sequential;
                    for (coordf_t print_z : groups[lhs].skirt_print_zs)
                        if (contains_z(groups[rhs].skirt_print_zs, print_z)) {
                            shares_layer = true;
                            break;
                        }
                    if (shares_layer && overlaps_with_area(groups[lhs].skirt_coverage, groups[lhs].skirt_bbox,
                                                           groups[rhs].skirt_coverage, groups[rhs].skirt_bbox))
                        changed = unite(groups[lhs].members.front(), groups[rhs].members.front()) || changed;
                }
            }

            const coordf_t brim_print_z = this->skirt_first_layer_height();
            for (const WorkingGroup &group : groups) {
                for (size_t obstacle_idx = 0; obstacle_idx < footprints.size(); ++obstacle_idx) {
                    if (find_parent(group.members.front()) == find_parent(obstacle_idx))
                        continue;
                    const InstanceFootprint &obstacle = footprints[obstacle_idx];
                    bool collides = false;
                    for (const CoverageAtZ &coverage : obstacle.extrusion_coverage) {
                        if (((sequential && coverage.print_z <= obstacle.object->slicing_parameters().first_print_layer_height + EPSILON) ||
                             contains_z(group.skirt_print_zs, coverage.print_z)) &&
                            overlaps_with_area(group.skirt_coverage, group.skirt_bbox, coverage.polygons, coverage.bbox)) {
                            collides = true;
                            break;
                        }
                    }
                    if (!collides && (sequential || contains_z(group.skirt_print_zs, brim_print_z)) &&
                        overlaps_with_area(group.skirt_coverage, group.skirt_bbox,
                                           obstacle.brim_coverage, obstacle.brim_bbox))
                        collides = true;
                    if (collides)
                        changed = unite(group.members.front(), obstacle_idx) || changed;
                }
            }

            if (!changed)
                break;
            ++rounds;
            assert(rounds < footprints.size());
        }

        std::vector<WorkingGroup> final_groups = build_groups();
        for (WorkingGroup &working : final_groups) {
            make_skirt_for_points(*footprints[working.root].object, working.skirt_points, working.skirt, true);
            if (working.skirt.empty())
                continue;

            SkirtBrimGroup group;
            group.skirt = std::move(working.skirt);
            for (size_t member : working.members)
                group.instances.push_back(footprints[member].identity);
            if (group.instances.size() > 1)
                m_has_shared_per_object_skirt = true;
            m_skirt.append(group.skirt.entities);
            m_skirt_brim_groups.push_back(std::move(group));
        }
        return;
    }

    // First off we need to decide how tall the skirt must be.
    // The skirt_height option from config is expressed in layers, but our
    // object might have different layer heights, so we need to find the print_z
    // of the highest layer involved.
    // Note that unless has_infinite_skirt() == true
    // the actual skirt might not reach this $skirt_height_z value since the print
    // order of objects on each layer is not guaranteed and will not generally
    // include the thickest object first. It is just guaranteed that a skirt is
    // prepended to the first 'n' layers (with 'n' = skirt_height).
    // $skirt_height_z in this case is the highest possible skirt height for safety.
    coordf_t skirt_height_z = 0.;
    for (const PrintObject *object : m_objects) {
        size_t skirt_layers = this->has_infinite_skirt() ?
            object->layer_count() :
            std::min(size_t(m_config.skirt_height.value), object->layer_count());
        skirt_height_z = std::max(skirt_height_z, object->m_layers[skirt_layers-1]->print_z);
    }

    // Collect points from all layers contained in skirt height.
    Points points;

    // BBS
    std::map<PrintObject*, Polygon> object_convex_hulls;
    for (PrintObject *object : m_objects) {
        Points object_points;
        // Get object layers up to skirt_height_z.
        for (const Layer *layer : object->m_layers) {
            if (layer->print_z > skirt_height_z)
                break;
            for (const ExPolygon &expoly : layer->lslices)
                // Collect the outer contour points only, ignore holes for the calculation of the convex hull.
                append(object_points, expoly.contour.points);
        }
        // Get support layers up to skirt_height_z.
        for (const SupportLayer *layer : object->support_layers()) {
            if (layer->print_z > skirt_height_z)
                break;
            layer->support_fills.collect_points(object_points);
        }
        

        object_convex_hulls.insert({ object, Slic3r::Geometry::convex_hull(object_points) });

        // Repeat points for each object copy.
        for (const PrintInstance &instance : object->instances()) {
            Points copy_points = object_points;
            for (Point &pt : copy_points)
                pt += instance.shift;
            append(points, copy_points);
        }
    }

    // Include the wipe tower.
    append(points, this->first_layer_wipe_tower_corners());

    // Brim is generated first, so Draft Shield and finite skirts use its actual extent.
    append(points, m_first_layer_convex_hull.points);

    if (points.size() < 3)
        // At least three points required for a convex hull.
        return;

    this->throw_if_canceled();
    Polygon convex_hull = Slic3r::Geometry::convex_hull(points);

    // Skirt may be printed on several layers, having distinct layer heights,
    // but loops must be aligned so can't vary width/spacing
    // A combined skirt starts on the first instance in the validated print order.
    const auto ordered = uses_per_object_sequential_layering() ? sort_object_instances_by_model_order(*this) :
                                                              std::vector<const PrintInstance*>{};
    const PrintObject *first = ordered.empty() ? nullptr : ordered.front()->print_object;
    Flow   flow = this->skirt_flow(first);
    double initial_layer_print_height = flow.height();
    float  spacing = flow.spacing();
    double mm3_per_mm = flow.mm3_per_mm();

    std::vector<size_t> extruders;
    std::vector<double> extruders_e_per_mm;
    {
        auto set_extruders = this->extruders();
        if (first && sequential_filament(*first))
            set_extruders = {sequential_filament(*first) - 1};
        extruders.reserve(set_extruders.size());
        extruders_e_per_mm.reserve(set_extruders.size());
        for (auto &extruder_id : set_extruders) {
            extruders.push_back(extruder_id);
            extruders_e_per_mm.push_back(Extruder((unsigned int)extruder_id, &m_config, m_config.single_extruder_multi_material).e_per_mm(mm3_per_mm));
        }
    }

    // Number of skirt loops per skirt layer.
    size_t n_skirts = m_config.skirt_loops.value;
    if (this->has_infinite_skirt() && n_skirts == 0)
        n_skirts = 1;

    // Initial offset of the brim inner edge from the object (possible with a support & raft).
    // The skirt will touch the brim if the brim is extruded.
    auto   distance = float(scale_(m_config.skirt_distance.value) - spacing/2.);
    // Draw outlines from outside to inside.
    // Loop while we have less skirts than required or any extruder hasn't reached the min length if any.
    std::vector<coordf_t> extruded_length(extruders.size(), 0.);
    if (m_config.skirt_type == stCombined) {
        for (size_t i = m_config.skirt_loops, extruder_idx = 0; i > 0; --i) {
            this->throw_if_canceled();
            // Offset the skirt outside.
            distance += float(scale_(spacing));
            // Generate the skirt centerline.
            Polygon loop;
            {
                // BBS. skirt_distance is defined as the gap between skirt and outer most brim, so no need to add max_brim_width
                Polygons loops = offset(convex_hull, distance, ClipperLib::jtRound, float(scale_(0.1)));
                Geometry::simplify_polygons(loops, scale_(0.05), &loops);
                if (loops.empty())
                    break;
                loop = loops.front();
            }
            // Extrude the skirt loop.
            ExtrusionLoop eloop(elrSkirt);
            eloop.paths.emplace_back(
                ExtrusionPath(ExtrusionPath(erSkirt,
                                            (float) mm3_per_mm, // this will be overridden at G-code export time
                                            flow.width(),
                                            (float) initial_layer_print_height // this will be overridden at G-code export time
                                            )));
            eloop.paths.back().polyline = loop.split_at_first_point();
            m_skirt.append(eloop);
            if (m_config.min_skirt_length.value > 0) {
                // The skirt length is limited. Sum the total amount of filament length extruded, in mm.
                extruded_length[extruder_idx] += unscale<double>(loop.length()) * extruders_e_per_mm[extruder_idx];
                if (extruded_length[extruder_idx] < m_config.min_skirt_length.value) {
                    // Not extruded enough yet with the current extruder. Add another loop.
                    if (i == 1)
                        ++i;
                } else {
                    assert(extruded_length[extruder_idx] >= m_config.min_skirt_length.value);
                    // Enough extruded with the current extruder. Extrude with the next one,
                    // until the prescribed number of skirt loops is extruded.
                    if (extruder_idx + 1 < extruders.size())
                        ++extruder_idx;
                }
            } else {
                // The skirt lenght is not limited, extrude the skirt with the 1st extruder only.
            }
        }
    }
    else {
        m_skirt.clear();
    }
    // Brims were generated inside out, reverse to print the outmost contour first.
    m_skirt.reverse();

    // Remember the outer edge of the last skirt line extruded as m_skirt_convex_hull.
    for (Polygon &poly : offset(convex_hull, distance + 0.5f * float(scale_(spacing)), ClipperLib::jtRound, float(scale_(0.1))))
        append(m_skirt_convex_hull, std::move(poly.points));

    if (m_config.skirt_type == stPerObject) {
        // BBS
        for (auto obj_cvx_hull : object_convex_hulls) {
            double       object_skirt_distance = float(scale_(m_config.skirt_distance.value - spacing / 2.));
            
            //double       object_skirt_distance = scale_(1.0);
            PrintObject* object                = obj_cvx_hull.first;
            const auto brim_it = m_brimMap.find(object->id());
            const bool has_actual_brim = brim_it != m_brimMap.end() && !brim_it->second.empty();
            // Only account for brim if it will actually be printed (explicit/auto brim enabled, width > 0, no raft) and draft shield is off.
            if (has_skirt() &&
                config().draft_shield == dsDisabled &&
                object->config().brim_type != btNoBrim &&
                !object->has_raft() &&
                has_actual_brim) {
                double brim_width_mm = object->config().brim_width.value;
                if (object->config().brim_type == btAutoBrim) {
                    double adhesion  = getadhesionCoeff(object);
                    double maxSpeed  = Model::findMaxSpeed(object->model_object());
                    double flowWidth = brim_flow().scaled_spacing() * SCALING_FACTOR;
                    double max_width = 0.0;
                    for (const auto& volumeGroup : object->firstLayerObjGroups()) {
                        std::vector<ModelVolume*> groupVolumePtrs;
                        for (auto& volumeID : volumeGroup.volume_ids) {
                            ModelVolume* currentModelVolumePtr = nullptr;
                            const PrintObject* shared_object = object->get_shared_object();
                            if (!shared_object)
                                shared_object = object;
                            for (auto volumePtr : shared_object->model_object()->volumes) {
                                if (volumePtr->id() == volumeID) {
                                    currentModelVolumePtr = volumePtr;
                                    break;
                                }
                            }
                            if (currentModelVolumePtr != nullptr)
                                groupVolumePtrs.push_back(currentModelVolumePtr);
                        }
                        if (groupVolumePtrs.empty())
                            continue;
                        double groupHeight = 0.0;
                        double bw = configBrimWidthByVolumeGroups(adhesion, maxSpeed, groupVolumePtrs, volumeGroup.slices, groupHeight);
                        bw = floor(bw / flowWidth / 2) * flowWidth * 2; // match rounding in Brim generation
                        max_width = std::max(max_width, bw);
                    }
                    if (max_width > 0.0)
                        brim_width_mm = max_width;
                }
                if (brim_width_mm > 0.)
                    object_skirt_distance += scale_(brim_width_mm);
            }


            object->m_skirt.clear();
            extruded_length.assign(extruded_length.size(), 0.);
            for (size_t i = m_config.skirt_loops.value, extruder_idx = 0; i > 0; --i) {
                object_skirt_distance += float(scale_(spacing));

                  
                Polygon loop;
                //{
                    // BBS. skirt_distance is defined as the gap between skirt and outer most brim, so no need to add max_brim_width
                    Polygons loops = offset(obj_cvx_hull.second, object_skirt_distance, ClipperLib::jtRound, float(scale_(0.1)));
                    Geometry::simplify_polygons(loops, scale_(0.05), &loops);
                    if (loops.empty())
                        break;
                    loop = loops.front();
                //}
               
                
                // Extrude the skirt loop.
                ExtrusionLoop eloop(elrSkirt);
                eloop.paths.emplace_back(
                    ExtrusionPath(ExtrusionPath(erSkirt,
                                                (float) mm3_per_mm, // this will be overridden at G-code export time
                                                flow.width(),
                                                (float) initial_layer_print_height // this will be overridden at G-code export time
                                                )));
                eloop.paths.back().polyline = loop.split_at_first_point();
                object->m_skirt.append(std::move(eloop));
                if (m_config.min_skirt_length.value > 0) {
                    // The skirt length is limited. Sum the total amount of filament length extruded, in mm.
                    extruded_length[extruder_idx] += unscale<double>(loop.length()) * extruders_e_per_mm[extruder_idx];
                    if (extruded_length[extruder_idx] < m_config.min_skirt_length.value) {
                        // Not extruded enough yet with the current extruder. Add another loop.
                        if (i == 1)
                            ++i;
                    } else {
                        assert(extruded_length[extruder_idx] >= m_config.min_skirt_length.value);
                        // Enough extruded with the current extruder. Extrude with the next one,
                        // until the prescribed number of skirt loops is extruded.
                        if (extruder_idx + 1 < extruders.size())
                            ++extruder_idx;
                    }
                } else {
                    // The skirt lenght is not limited, extrude the skirt with the 1st extruder only.
                }
            }
            object->m_skirt.reverse();
        }
    }
}

Polygons Print::first_layer_islands() const
{
    Polygons islands;
    for (PrintObject *object : m_objects) {
        Polygons object_islands;
        for (ExPolygon &expoly : object->m_layers.front()->lslices)
            object_islands.push_back(expoly.contour);
        if (!object->support_layers().empty()) {
            if (object->support_layers().front()->support_type==stInnerNormal)
                object->support_layers().front()->support_fills.polygons_covered_by_spacing(object_islands, float(SCALED_EPSILON));
            else if(object->support_layers().front()->support_type==stInnerTree) {
                ExPolygons &expolys_first_layer = object->m_support_layers.front()->lslices;
                for (ExPolygon &expoly : expolys_first_layer) { object_islands.push_back(expoly.contour); }
            }
        }
        islands.reserve(islands.size() + object_islands.size() * object->instances().size());
        for (const PrintInstance &instance : object->instances())
            for (Polygon &poly : object_islands) {
                islands.push_back(poly);
                islands.back().translate(instance.shift);
            }
    }
    return islands;
}

std::vector<Point> Print::first_layer_wipe_tower_corners(bool check_wipe_tower_existance) const
{
    std::vector<Point> corners;
    if (check_wipe_tower_existance &&
        ((!has_wipe_tower() && !needs_timelapse_tower() && !m_wipe_tower_data.single_color_time_flush) || m_wipe_tower_data.tool_changes.empty()))
        return corners;
    {
        double width = m_config.prime_tower_width + 2*m_wipe_tower_data.brim_width;
        double depth = m_wipe_tower_data.depth + 2*m_wipe_tower_data.brim_width;
        Vec2d pt0(-m_wipe_tower_data.brim_width, -m_wipe_tower_data.brim_width);
        for (Vec2d pt : {
                pt0,
                Vec2d(pt0.x()+width, pt0.y()      ),
                Vec2d(pt0.x()+width, pt0.y()+depth),
                Vec2d(pt0.x(),       pt0.y()+depth)
            }) {
            pt = Eigen::Rotation2Dd(Geometry::deg2rad(m_config.wipe_tower_rotation_angle.value)) * pt;
            // BBS: add partplate logic
            pt += Vec2d(m_config.wipe_tower_x.get_at(m_plate_index) + m_origin(0), m_config.wipe_tower_y.get_at(m_plate_index) + m_origin(1));
            corners.emplace_back(Point(scale_(pt.x()), scale_(pt.y())));
        }
    }
    return corners;
}

//SoftFever
Vec2d Print::translate_to_print_space(const Vec2d &point) const {
    //const BoundingBoxf bed_bbox(config().printable_area.values);
    return Vec2d(point(0) - m_origin(0), point(1) - m_origin(1));
}

Vec2d Print::translate_to_print_space(const Point &point) const {
    return Vec2d(unscaled(point.x()) - m_origin(0), unscaled(point.y()) - m_origin(1));
}

void Print::finalize_first_layer_convex_hull()
{
    append(m_first_layer_convex_hull.points, m_skirt_convex_hull);
    if (m_first_layer_convex_hull.empty()) {
        // Neither skirt nor brim was extruded. Collect points of printed objects from 1st layer.
        for (Polygon &poly : this->first_layer_islands())
            append(m_first_layer_convex_hull.points, std::move(poly.points));
    }
    append(m_first_layer_convex_hull.points, this->first_layer_wipe_tower_corners());
    m_first_layer_convex_hull = Geometry::convex_hull(m_first_layer_convex_hull.points);
}

// Wipe tower support.
int Print::creality_wipe_tower_filament() const
{
    const int filament = m_config.wipe_tower_filament.value;
    if (filament <= 0 || size_t(filament) > m_config.filament_diameter.size() ||
        is_BBL_printer() || !m_machine_vender->is_firmwaresoft_mm_printer() || !has_wipe_tower())
        return 0;
    return filament;
}

bool Print::has_wipe_tower() const
{   
    if (m_config.enable_prime_tower.value == true)
    {
        if (enable_timelapse_print())
            return true;

        // Wipe tower depends on the physical extruders actually used by the model.
        // Do not count all auto-generated mixed filaments here; only expand
        // mixed IDs when they are really referenced by the model/custom gcode.
        // Before perimeter expansion, use the conservative physical union only
        // for validation/placement previews. The executable tower decision is
        // reevaluated after posPerimeters from explicit physical path tools.
        // Exclude the tower wall tool: resolving it queries has_wipe_tower().
        const size_t used_tools = this->is_step_done(posPerimeters) ?
            actual_path_physical_extruders().size() : this->extruders_without_wipe_tower(true).size();
        if (used_tools <= 1)
            return false;

        // The independent solid-skeleton system replaces the whole tower.
        // Eligibility is deliberately strict: every used incoming filament
        // must have zero mandatory tower purge and prime volume must be < 10.
        if (has_prime_volume_solid_skeleton())
            return false;

        return !m_config.spiral_mode.value;
    }
    return false;
}

static Polygon place_tower_hull(Polygon hull, double rotation_degrees, const Vec2d& position)
{
    hull.rotate(Geometry::deg2rad(rotation_degrees));
    hull.translate(scaled(position));
    return hull;
}

Polygon WipeTowerPreview::potential_footprint(double rotation_degrees, const Vec2d& position) const
{
    return potential_hull.empty() ? footprint(rotation_degrees, position) : place_tower_hull(potential_hull, rotation_degrees, position);
}

Polygon WipeTowerPreview::footprint(double rotation_degrees, const Vec2d& position) const
{
    if (!deposited_footprint.empty()) return place_tower_hull(deposited_footprint, rotation_degrees, position);
    if (!estimated_hull.empty()) return place_tower_hull(estimated_hull, rotation_degrees, position);
    if (size.x() <= EPSILON || size.y() <= EPSILON)
        return {};
    Vec2d low = offset - Vec2d::Constant(brim_width);
    Vec2d high = offset + size.head<2>() + Vec2d::Constant(brim_width);
    if (!tower_mesh.empty()) {
        BoundingBoxf3 bounds = tower_mesh.bounding_box();
        if (!brim_mesh.empty())
            bounds.merge(brim_mesh.bounding_box());
        low = bounds.min.head<2>();
        high = bounds.max.head<2>();
    }
    Polygon polygon({scaled(low), scaled(Vec2d(high.x(), low.y())),
                     scaled(high), scaled(Vec2d(low.x(), high.y()))});
    return place_tower_hull(std::move(polygon), rotation_degrees, position);
}

static bool empty_tower_preview(const PrintConfig& config, size_t filaments_cnt, double layer_height, double height)
{
    const bool timelapse = config.timelapse_type.value == TimelapseType::tlSmooth;
    // The plater can reserve a valid position before the timer is known.
    // Only the committed slice may display the single-color tower.
    const bool timed = config.single_color_time_flush_tower.value && config.time_flush_interval.value > 0. &&
        !config.time_flush_gcode.value.empty() && !config.spiral_mode.value &&
        config.print_sequence.value == PrintSequence::ByLayer;
    return filaments_cnt == 0 || (filaments_cnt == 1 && !timelapse && !timed) ||
        !std::isfinite(layer_height) || layer_height <= EPSILON ||
        !std::isfinite(height) || height <= EPSILON || config.nozzle_diameter.values.empty() ||
        !std::isfinite(config.prime_tower_width.value) || config.prime_tower_width.value <= EPSILON ||
        config.filament_diameter.values.empty();
}

WipeTowerPolicy::Route WipeTowerPreviewInput::planning_route() const
{
    using WipeTowerPolicy::Route;
    if (route != Route::Inactive) return route;
    if (!is_multi_diameter_execution_candidate(config)) return Route::Native;
    // The plater may estimate the tower from plate settings before Print::apply().
    if (!config.enable_prime_tower.value || config.print_sequence.value == PrintSequence::ByObject || config.spiral_mode.value)
        return Route::NoTower;
    // Keep generic reservations for a future plate separate from invalid mapped IDs.
    if (physical_filament_ids.empty()) return Route::Native;

    double first = 0.;
    bool mixed = false;
    auto include = [&](unsigned id) {
        if (!id || id > config.filament_diameter.size() || id > config.filament_map.size()) return false;
        const int nozzle = config.filament_map.values[id - 1];
        if (nozzle <= 0 || size_t(nozzle) > config.nozzle_diameter.size()) return false;
        const double diameter = get_physical_nozzle_diameter(config, id - 1);
        if (!std::isfinite(diameter) || diameter <= EPSILON) return false;
        if (first == 0.) first = diameter;
        mixed |= std::abs(first - diameter) > EPSILON;
        return true;
    };
    for (unsigned id : physical_filament_ids)
        if (!include(id)) return Route::Pending;
    if (config.wipe_tower_filament.value > 0 && !include(unsigned(config.wipe_tower_filament.value)))
        return Route::Pending;
    return mixed ? Route::Mixed : Route::Native;
}

// A transformed cached mesh box costs eight corners, independent of triangle count.
// Never infer an order from part IDs or from the order of materials in the preset.
static std::vector<std::pair<double, unsigned>> tower_material_stack(
    const std::vector<const ModelInstance*>& instances, const std::vector<unsigned>& tools, const DynamicPrintConfig& profile,
    const PrintConfig& config, double max_layer_height, bool& confirmed_change)
{
    bool solid_stack = instances.size() == 1 && tools.size() == 2 && max_layer_height > EPSILON;
    struct Range { double low, high; unsigned id; };
    std::vector<Range> ranges;
    std::set<unsigned> seen;
    for (const ModelInstance* instance : instances) {
        if (!instance || !instance->get_object()) return {};
        const auto& object = *instance->get_object();
        if (!object.layer_config_ranges.empty() || !object.layer_height_profile.get().empty()) return {};
        for (const ModelVolume* volume : object.volumes) {
            if (!volume->is_model_part() || volume->is_mm_painted()) return {};
            const int id = volume->extruder_id();
            if (id <= 0 || std::find(tools.begin(), tools.end(), unsigned(id)) == tools.end()) return {};
            auto setting = [&](const char* key) {
                const ConfigOption* option = volume->config.option(key);
                if (!option) option = object.config.option(key);
                return option ? option : profile.option(key);
            };
            for (const char* role : {"wall_filament", "sparse_infill_filament", "solid_infill_filament"}) {
                const auto* option = setting(role);
                if (option && option->getInt() > 0 && option->getInt() != id) return {};
            }
            const Transform3d transform = instance->get_matrix() * volume->get_matrix();
            const auto box = volume->mesh().bounding_box().transformed(transform);
            if (!std::isfinite(box.min.z()) || !std::isfinite(box.max.z()) || box.max.z() <= box.min.z()) return {};
            // A Z range alone does not imply any printable paths. Certify only
            // closed solids filling their transformed boxes, with room for full
            // walls and multiple layers. No mesh slicing or triangle traversal.
            if (solid_stack) {
                const auto& stats = volume->mesh().stats();
                const auto* loops = setting("wall_loops");
                const auto* compensation = setting("xy_contour_compensation");
                const double filled = std::abs(stats.volume * transform.linear().determinant());
                const double diameter = get_physical_nozzle_diameter(config, unsigned(id - 1));
                solid_stack = stats.open_edges == 0 && stats.volume > 0. && loops && loops->getInt() > 0 &&
                    (!compensation || compensation->getFloat() >= 0.) && box.min.z() >= -EPSILON &&
                    box.size().z() >= 2. * max_layer_height && box.size().head<2>().minCoeff() > 4. * diameter &&
                    std::abs(filled - box.size().prod()) <= 1e-6 * filled;
            }
            ranges.push_back({box.min.z(), box.max.z(), unsigned(id)});
            seen.insert(unsigned(id));
        }
    }
    if (ranges.empty() || seen != std::set<unsigned>(tools.begin(), tools.end())) return {};
    std::sort(ranges.begin(), ranges.end(), [](const Range& a, const Range& b) { return a.low < b.low; });
    std::vector<std::pair<double, unsigned>> stack;
    double end = ranges.front().low;
    for (const auto& part : ranges) {
        if (std::abs(part.low - end) > EPSILON) solid_stack = false;
        if (stack.empty() || stack.back().second != part.id) {
            if (part.low + EPSILON < end) return {};
            stack.emplace_back(part.low - ranges.front().low, part.id);
        }
        end = std::max(end, part.high);
    }
    confirmed_change = solid_stack && stack.size() == 2 && std::abs(ranges.front().low) <= EPSILON;
    return stack;
}

// A parameter modifier can interrupt sparse fill with the wall tool, but
// does not add a printable instance or change its outer Z range.
static const ModelVolume* tower_fill_part(const ModelObject& object, int modifier_tool, bool& has_modifiers)
{
    if (!object.layer_config_ranges.empty() || !object.layer_height_profile.get().empty()) return nullptr;
    const ModelVolume* part = nullptr;
    for (const auto* volume : object.volumes) {
        if (volume->is_mm_painted() || !volume->material_id().empty()) return nullptr;
        for (const char* key : {"wall_filament", "sparse_infill_filament", "solid_infill_filament",
                                "wall_loops", "sparse_infill_density", "top_shell_layers", "layer_height"})
            if (object.config.option(key) || volume->config.option(key)) return nullptr;
        if (volume->is_model_part() && !part)
            part = volume;
        else if (modifier_tool > 0 && volume->is_modifier() && volume->extruder_id() == modifier_tool)
            has_modifiers = true;
        else
            return nullptr;
    }
    return part;
}

// At a shared wall/fill boundary the automatic two-nozzle schedule drains ready
// walls first. A custom sparse-first range can still interrupt every instance.
static bool grouped_shell_order(const DynamicPrintConfig& profile, const PrintConfig& config, int wall, int sparse)
{
    if (config.machine_is_belt || !MultiDiameter::automatic_filament_order(profile, true)) return false;
    if (MultiDiameter::automatic_filament_order(profile, false)) return true;
    const auto* mode = profile.option("other_layers_sequence_choice");
    if (mode && mode->getInt() != flsCutomize) return false;
    const auto& seq = config.other_layers_print_sequence.values;
    const int count = config.other_layers_print_sequence_nums.value;
    if (count <= 0 || seq.size() % count != 0 || seq.size() / count < 3) return false;
    for (const auto& range : get_other_layers_print_sequence(count, seq)) {
        const auto& order = range.second;
        if (std::find(order.begin(), order.end(), wall) >= std::find(order.begin(), order.end(), sparse))
            return false;
    }
    return true;
}

// Repeated transitions can occupy one shelf at the same Z. Only infer them
// for uniform role settings on simple parts, using cached mesh bounds.
static WipeTowerPreviewInput::FillTransition tower_fill_transition(
    const DynamicPrintConfig& profile, const std::vector<const ModelInstance*>& instances,
    const WipeTowerPreviewInput& input)
{
    if (instances.size() < 2 || input.physical_filament_ids.size() < 2 ||
        input.config.single_extruder_multi_material_priming.value ||
        input.config.wipe_tower_no_sparse_layers.value || input.config.wipe_tower_filament.value != 0)
        return {};
    auto integer = [&](const char* key) {
        const auto* value = profile.option(key);
        return value ? value->getInt() : 0;
    };
    const auto* density = profile.option("sparse_infill_density");
    const int wall = integer("wall_filament"), sparse = integer("sparse_infill_filament"),
              solid = integer("solid_infill_filament"), layers = integer("top_shell_layers");
    if (!density || density->getFloat() <= 0. || density->getFloat() >= 100. ||
        integer("wall_loops") <= 0 || layers <= 0 || wall == sparse || sparse == solid)
        return {};
    const auto& ids = input.physical_filament_ids;
    for (int id : {wall, sparse, solid})
        if (id <= 0 || std::find(ids.begin(), ids.end(), unsigned(id)) == ids.end()) return {};
    const bool shared_shell = wall == solid;
    bool has_modifiers = false;
    size_t copies = 0;
    for (const auto* instance : instances) {
        if (!instance || !instance->get_object()) return {};
        const auto* part = tower_fill_part(*instance->get_object(), shared_shell ? wall : 0, has_modifiers);
        if (!part) return {};
        const auto box = part->mesh().bounding_box().transformed(instance->get_matrix() * part->get_matrix());
        if (std::abs(box.min.z()) > EPSILON || !std::isfinite(box.max.z())) return {};
        if (std::abs(box.max.z() - input.height) <= EPSILON)
            ++copies;
        else if (!shared_shell || box.max.z() > input.height + EPSILON)
            return {};
    }
    if (copies < 2) return {};
    const bool staggered = copies != instances.size();
    const bool grouped = shared_shell && !staggered && grouped_shell_order(profile, input.config, wall, sparse);
    return {copies, unsigned(wall), unsigned(sparse), unsigned(solid), layers, has_modifiers, staggered, grouped};
}

void WipeTowerPreviewInput::prepare_for_plate(const DynamicPrintConfig& profile,
    const std::map<unsigned, double>& physical_max_z, double max_layer_height, bool custom_toolchanges,
    const std::vector<const ModelInstance*>& stack_candidates, const Print* applied)
{
    using WipeTowerPolicy::Route;
    route = Route::Inactive;
    print_flow_ratio = 1.;
    stack.clear();
    confirmed_stack_change = false;
    fill_transition = {};
    route = planning_route();
    // Once a Print has been applied, its actual layering decision takes precedence.
    if (applied && is_multi_diameter_execution_candidate(config) && route != Route::Pending) {
        if (applied->uses_per_object_layering())
            route = Route::NoTower;
        else if (!applied->uses_multi_diameter_execution())
            route = Route::Native;
        else if (config.enable_prime_tower.value)
            route = Route::Mixed;
    }
    if (route == Route::Mixed) {
        if (applied)
            print_flow_ratio = applied->default_region_config().print_flow_ratio.value;
        else if (const auto* ratio = profile.option<ConfigOptionFloat>("print_flow_ratio"))
            print_flow_ratio = ratio->value;
        for (unsigned id : physical_filament_ids) {
            const auto nozzle = get_physical_nozzle_index(config, id - 1);
            if (!MultiDiameter::execution_tower_conditioning_volume(config, id - 1, nozzle)) {
                route = Route::Pending;
                return;
            }
        }
        if (!custom_toolchanges)
            stack = tower_material_stack(stack_candidates, physical_filament_ids, profile, config,
                                         max_layer_height, confirmed_stack_change);
        if (!custom_toolchanges && stack.empty())
            fill_transition = tower_fill_transition(profile, stack_candidates, *this);
    }

    // A taller single-colour object does not extend the tower above the last change.
    if (config.timelapse_type.value != TimelapseType::tlSmooth && !custom_toolchanges &&
        physical_filament_ids.size() >= 2 && physical_max_z.size() == physical_filament_ids.size() &&
        std::all_of(physical_filament_ids.begin(), physical_filament_ids.end(), [&](unsigned id) { return physical_max_z.count(id) != 0; })) {
        std::vector<double> heights;
        for (unsigned id : physical_filament_ids)
            heights.push_back(physical_max_z.at(id));
        std::sort(heights.begin(), heights.end(), std::greater<double>());
        height = std::min(height, heights[1] + max_layer_height);
    }
}

bool WipeTowerPreviewInput::empty() const
{
    return route == WipeTowerPolicy::Route::NoTower || empty_tower_preview(config, filaments_count, layer_height, height);
}

static WipeTowerPreview estimate_native_tower_preview(const PrintConfig& config, size_t filaments_cnt,
    double layer_height, double height, const std::vector<unsigned int>& physical_filament_ids,
    const ToolOrdering::PreviewMixedGroups& mixed_groups = {})
{
    WipeTowerPreview preview;
    if (empty_tower_preview(config, filaments_cnt, layer_height, height))
        return preview;

    // Physical IDs are 1-based, as in the plater. Fall back to a representative
    // set for new plates whose objects have not been assigned yet.
    std::vector<unsigned int> tools;
    for (unsigned int id : physical_filament_ids)
        if (id > 0 && id <= config.filament_diameter.size())
            tools.push_back(id - 1);
    const bool has_plate_tools = !tools.empty();
    if (!has_plate_tools)
        for (size_t i = 0; i < filaments_cnt; ++i)
            tools.push_back(unsigned(i));
    sort_remove_duplicates(tools);
    const size_t tool_count = std::max(config.filament_diameter.size(), size_t(tools.back()) + 1);

    // Keep directional purge volumes: using the largest matrix entry for
    // every change greatly overestimates towers with several colors.
    std::vector<std::vector<float>> matrix(tool_count, std::vector<float>(tool_count, 0.f));
    for (unsigned int from : tools)
        for (unsigned int to : tools) {
            double volume = std::max({0., config.prime_volume.value,
                                      config.filament_minimal_purge_on_wipe_tower.get_at(to)});
            if (config.purge_in_prime_tower.value && from != to) {
                const size_t count = config.filament_diameter.size();
                for (size_t nozzle = 0; nozzle < config.nozzle_diameter.size(); ++nozzle) {
                    const auto flush = get_flush_volumes_matrix(config.flush_volumes_matrix.values, nozzle,
                                                                 config.nozzle_diameter.size(), count);
                    if (size_t(from) * count + to < flush.size())
                        volume = std::max(volume, flush[size_t(from) * count + to] * config.flush_multiplier.value);
                }
            }
            if (!std::isfinite(volume))
                return preview;
            matrix[from][to] = float(volume);
        }
    try {
        PrintRegionConfig region;
        if (has_plate_tools && is_multi_diameter_execution_candidate(config) && !config.printer_variant.value.empty()) {
            // A single used diameter may still need the fine grid.
            const double grid_height = layer_height / layer_grid_subdivision(config);
            if (std::any_of(tools.begin(), tools.end(), [&](unsigned f) {
                    return nozzle_layer_band_size(config, get_physical_nozzle_diameter(config, f), grid_height) *
                        grid_height + EPSILON < layer_height;
                }))
                layer_height = grid_height;
        }
        WipeTowerCreality tower(config, region, 0, Vec3d::Zero(), matrix, tools.front());
        for (size_t i = 0; i < tool_count; ++i)
            tower.set_extruder(i, config);
        tower.set_filament_categories(config.filament_adhesiveness_category.values);
        const double first_height = std::min(height, config.initial_layer_print_height.value > EPSILON ?
                                            config.initial_layer_print_height.value : layer_height);
        std::vector<double> zs{first_height};
        std::vector<std::vector<unsigned int>> orders;
        if (config.purge_in_prime_tower.value && tools.size() > 1) {
            // Planning only tool IDs is cheap. Bound the stack for pathological
            // height edits, while retaining the full height for reinforcement.
            const size_t layers = size_t(std::clamp(std::ceil((height - first_height) / layer_height - EPSILON), 0., 2047.));
            for (size_t i = 1; i <= layers; ++i)
                zs.push_back(i == layers ? height : first_height + i * layer_height);
            orders = ToolOrdering::preview_extruder_order(config, tools, zs.size());
        } else if (height > first_height + EPSILON) {
            zs.push_back(height);
        }
        if (!mixed_groups.empty() && zs.size() > 1) {
            if (orders.empty())
                orders = {tools, std::vector<unsigned>(tools.rbegin(), tools.rend())};
            ToolOrdering::apply_preview_mixed_groups(orders, mixed_groups);
        }
        unsigned int current_tool = orders.empty() ? tools.front() : orders.front().front();
        for (size_t layer = 0; layer < zs.size(); ++layer) {
            const float h = float(layer == 0 ? first_height : layer_height);
            if (tools.size() == 1) {
                tower.plan_active_tool_layer(float(zs[layer]), h, tools.front());
            } else if (!orders.empty()) {
                tower.plan_toolchange(float(zs[layer]), h, current_tool, current_tool);
                for (unsigned int tool : orders[layer]) {
                    if (tool != current_tool)
                        tower.plan_toolchange(float(zs[layer]), h, current_tool, tool, matrix[current_tool][tool]);
                    current_tool = tool;
                }
            } else {
                const unsigned int start_tool = layer == 0 ? tools.front() : tools.back();
                tower.plan_toolchange(float(zs[layer]), h, start_tool, start_tool);
                for (size_t i = 1; i < tools.size(); ++i) {
                    const unsigned int from = layer == 0 ? tools[i - 1] : tools[tools.size() - i];
                    const unsigned int to = layer == 0 ? tools[i] : tools[tools.size() - i - 1];
                    tower.plan_toolchange(float(zs[layer]), h, from, to, matrix[from][to]);
                }
            }
        }
        tower.prepare_layout();
        const auto walls = tower.preview_outer_wall();
        preview.tower_mesh = wipe_tower_mesh_from_outer_wall(walls, float(height), true);
        preview.brim_mesh = wipe_tower_brim_mesh_from_outer_wall(walls, 0.08f);
        if (preview.tower_mesh.empty())
            return {};
        const BoundingBoxf3 bounds = preview.tower_mesh.bounding_box();
        preview.offset = bounds.min.head<2>();
        preview.size = bounds.size();
        preview.source = WipeTowerPreview::Source::NativeEstimate;
        preview.brim_width = tower.get_brim_width();
        return preview;
    } catch (const std::exception& error) {
        // Invalid edits are diagnosed by normal slicing validation, never by a
        // scene refresh. Do not display a misleading box for an invalid layout.
        BOOST_LOG_TRIVIAL(debug) << "Wipe tower preview: " << error.what();
        return {};
    }
}

WipeTowerPreview WipeTowerPreviewInput::estimate() const
{
    if (empty()) return {};
    using WipeTowerPolicy::Route;
    const Route selected = planning_route();
    if (selected == Route::NoTower) return {};
    if (selected == Route::Pending || selected == Route::Mixed) {
        try {
            if (selected == Route::Mixed)
                return MultiDiameter::estimate_execution_tower(*this);
        } catch (const std::exception& error) {
            BOOST_LOG_TRIVIAL(debug) << "Mixed wipe tower preview: " << error.what();
        }
        WipeTowerPreview pending;
        pending.source = WipeTowerPreview::Source::Pending;
        return pending;
    }
    return estimate_native_tower_preview(config, filaments_count, layer_height, height, physical_filament_ids, mixed_sublayer_groups);
}

WipeTowerPreview Print::estimate_wipe_tower_preview(const PrintConfig& config, size_t filaments_cnt,
                                                   double layer_height, double height,
                                                   const std::vector<unsigned int>& physical_filament_ids)
{
    if (!is_multi_diameter_execution_candidate(config))
        return estimate_native_tower_preview(config, filaments_cnt, layer_height, height, physical_filament_ids);
    return WipeTowerPreviewInput{config, filaments_cnt, layer_height, height, physical_filament_ids}.estimate();
}

const WipeTowerData &Print::wipe_tower_data(size_t filaments_cnt) const
{
    if (!is_step_done(psWipeTower) && filaments_cnt != 0) {
        double height = 0., layer_height = std::numeric_limits<double>::max();
        for (const PrintObject* object : m_objects) {
            height = std::max(height, unscaled<double>(object->max_z()));
            if (object->config().layer_height.value > EPSILON)
                layer_height = std::min(layer_height, object->config().layer_height.value);
        }
        std::vector<unsigned int> physical_ids;
        if (is_multi_diameter_execution_candidate(m_config)) {
            const auto used = used_physical_extruders();
            if (used.size() == filaments_cnt)
                physical_ids.assign(used.begin(), used.end());
        }
        const auto preview = uses_multi_diameter_execution() && !physical_ids.empty() ?
            applied_tower_preview_input(*this).estimate() :
            estimate_wipe_tower_preview(m_config, filaments_cnt, layer_height, height, physical_ids);
        const_cast<Print *>(this)->m_wipe_tower_data.depth = preview.size.y();
        const_cast<Print *>(this)->m_wipe_tower_data.brim_width = preview.brim_width;
    }
    return m_wipe_tower_data;
}

void WipeTowerData::construct_mesh(
    float width, float depth, float height, float brim_width, bool is_stable_cone_wipe_tower, const Polygon& cone_brim,
    const std::map<float, Polylines>* outer_wall)
{
    wipe_tower_mesh_data = WipeTowerMeshData{};
    const float first_layer_height = 0.08f; // brim height

    if (outer_wall != nullptr && !outer_wall->empty()) {
        TriangleMesh real_wipe_tower_mesh = wipe_tower_mesh_from_outer_wall(*outer_wall, height, true);
        if (!real_wipe_tower_mesh.empty()) {
            wipe_tower_mesh_data->real_wipe_tower_mesh = std::move(real_wipe_tower_mesh);

            TriangleMesh real_brim_mesh = wipe_tower_brim_mesh_from_outer_wall(*outer_wall, first_layer_height);
            if (!real_brim_mesh.empty())
                wipe_tower_mesh_data->real_brim_mesh = std::move(real_brim_mesh);
        }
    }

    if (wipe_tower_mesh_data->real_wipe_tower_mesh.empty())
        wipe_tower_mesh_data->real_wipe_tower_mesh = make_cube(width, depth, height);

    if (wipe_tower_mesh_data->real_brim_mesh.empty()) {
        if (!is_stable_cone_wipe_tower) {
            wipe_tower_mesh_data->real_brim_mesh = make_cube(width + 2 * brim_width, depth + 2 * brim_width, first_layer_height);
            wipe_tower_mesh_data->real_brim_mesh.translate({-brim_width, -brim_width, 0});
        } else if (!cone_brim.empty()) {
            Polygons brim_polygons = brim_width > EPSILON ? offset(cone_brim, scaled(brim_width)) : Polygons{cone_brim};
            if (!brim_polygons.empty())
                wipe_tower_mesh_data->real_brim_mesh = WipeTower::its_make_cone_brim(brim_polygons.front(), first_layer_height);
        }
    }

    wipe_tower_mesh_data->bottom = {scaled(Vec2f{-brim_width, -brim_width}), scaled(Vec2f{width + brim_width, 0}),
                                    scaled(Vec2f{width + brim_width, depth + brim_width}), scaled(Vec2f{0, depth})};
}

bool Print::enable_timelapse_print() const
{
    return m_config.timelapse_type.value == TimelapseType::tlSmooth;
}

std::set<unsigned int> Print::configured_physical_extruders() const
{
    const VirtualFilamentResolver resolver(m_config.filament_diameter.size(),
                                          m_mixed_filament_mgr,
                                          m_texture_mapping_mgr);
    if (!resolver.ready())
        throw SlicingError(resolver.diagnostic().empty() ?
            "Virtual filament layout is unavailable." : resolver.diagnostic());

    std::vector<unsigned int> runtime_ids_1based = this->object_used_extruders();
    for (unsigned int &runtime_id : runtime_ids_1based) {
        if (runtime_id == std::numeric_limits<unsigned int>::max())
            throw SlicingError("Invalid zero-based filament ID.");
        ++runtime_id;
    }
    const ExpandedFilamentUsage usage = expand_print_filament_usage(*this, runtime_ids_1based);
    if (!usage.valid())
        throw SlicingError("An unavailable virtual filament is referenced by the print.");
    return {usage.physical_filament_ids.begin(), usage.physical_filament_ids.end()};
}

bool Print::needs_timelapse_tower() const
{
    // Smooth timelapse needs a camera tower even when material changes use
    // the no-tower flush-into-infill/objects/support path.
    if (!enable_timelapse_print() ||
        m_config.enable_prime_tower.value ||
        m_config.flush_into_solid_skeleton.value ||
        m_config.print_sequence.value != PrintSequence::ByLayer ||
        m_config.spiral_mode.value ||
        !m_machine_vender->is_firmwaresoft_mm_printer() ||
        has_prime_volume_solid_skeleton())
        return false;
    return true;
}

std::set<unsigned int> Print::used_physical_extruders() const
{
    // Shared mode checks run inside parallel fill generation. ImageMap must
    // not make those configuration queries traverse mutable extrusion paths.
    return configured_physical_extruders();
}

std::set<unsigned int> Print::actual_path_physical_extruders() const
{
    const size_t num_physical = m_config.filament_diameter.values.size();
    VirtualFilamentResolver resolver(num_physical,
                                     m_mixed_filament_mgr,
                                     m_texture_mapping_mgr);
    if (!resolver.ready())
        throw SlicingError(resolver.diagnostic().empty() ?
            "Virtual filament layout is unavailable." : resolver.diagnostic());

    // Potential Texture components are capacity hints only. Count active
    // FullSpectrum components, then add Texture tools solely from the
    // already-expanded extrusion collections.
    std::vector<unsigned int> non_texture_runtime_1based;
    for (const unsigned int runtime_id_0based : this->object_used_extruders()) {
        if (runtime_id_0based == std::numeric_limits<unsigned int>::max())
            throw SlicingError("Invalid zero-based filament ID.");
        const ResolvedVirtualFilament resolved = resolver.resolve(runtime_id_0based + 1);
        if (resolved.status != VirtualFilamentStatus::Ready)
            throw SlicingError("An unavailable virtual filament is referenced by the print.");
        if (resolved.kind != VirtualFilamentKind::TextureMappingZone)
            non_texture_runtime_1based.emplace_back(runtime_id_0based + 1);
    }

    const ExpandedFilamentUsage usage = m_mixed_filament_mgr.expand_filament_usage(
        non_texture_runtime_1based, num_physical);
    if (!usage.valid())
        throw SlicingError("An unavailable virtual filament is referenced by the print.");
    std::vector<unsigned int> physical_0based;
    for (const unsigned int physical_id_1based : usage.physical_filament_ids)
        physical_0based.emplace_back(physical_id_1based - 1);
    append_actual_texture_path_tools(*this, num_physical, physical_0based);
    sort_remove_duplicates(physical_0based);
    std::set<unsigned int> physical_filament_ids;
    for (const unsigned int physical_id_0based : physical_0based)
        physical_filament_ids.insert(physical_id_0based + 1u);
    return physical_filament_ids;
}

size_t Print::used_physical_extruders_count() const
{
    return used_physical_extruders().size();
}

bool Print::prime_volume_uses_solid_skeleton(unsigned int new_extruder) const
{
    return has_prime_volume_solid_skeleton() &&
           m_config.filament_minimal_purge_on_wipe_tower.get_at(new_extruder) <= EPSILON;
}

bool Print::has_prime_volume_solid_skeleton() const
{
    // Keep the legacy option readable in old projects, but retire its separate
    // automatic route. No-tower sources and cleaning volume now belong to the
    // explicit I/S/K receiver selection and the unified transition budget.
    return false;
}

void Print::_make_wipe_tower(bool single_color_flush)
{
    // Query results belong to this synchronous planning pass, never a reslice.
    ScopedToolQueries::PlanningScope tool_query_scope(*this);
    m_regenerate_idle_purge_tower = {};
    m_normal_tower_purge_volumes.clear();
    m_wipe_tower_data.clear();
    m_wipe_tower_data.wipe_tower_mesh_data.reset();
    const bool active_tool_tower = single_color_flush || needs_timelapse_tower();
    const bool skeleton_packing_mode = flush_into_skeleton_packing_mode_enabled(*this);
    // A packed layer already has a geometry budget. Resizing it here would
    // invalidate the reservations made before tower generation.
    const bool resize_skeleton = with_tower_skeleton_capability(m_config) && !skeleton_packing_mode;

    // Get wiping matrix to get number of extruders and convert vector<double> to vector<float>:
    std::vector<float> flush_matrix(cast<float>(m_config.flush_volumes_matrix.values));

    // BBS
    const unsigned int number_of_extruders = (unsigned int)m_config.filament_diameter.size();
    if (flush_matrix.size() < size_t(number_of_extruders) * number_of_extruders)
        throw Slic3r::InvalidArgument("Invalid flush volume matrix.");
    // Extract purging volumes for each extruder pair:
    std::vector<std::vector<float>> wipe_volumes;
    for (unsigned int i = 0; i<number_of_extruders; ++i)
        wipe_volumes.push_back(std::vector<float>(flush_matrix.begin()+i*number_of_extruders, flush_matrix.begin()+(i+1)*number_of_extruders));
    std::vector<std::vector<float>> wipe_volumes_creatily = wipe_volumes;
    const auto bUseWipeTower2 = is_BBL_printer() ? false : true;
    // Orca: itertate over wipe_volumes and change the non-zero values to the prime_volume
     if (!m_config.purge_in_prime_tower && !is_BBL_printer()) {
        for (unsigned int i = 0; i < number_of_extruders; ++i) {
            for (unsigned int j = 0; j < number_of_extruders; ++j) {
                if (wipe_volumes[i][j] > 0) {
                    wipe_volumes[i][j] = std::max<float>(m_config.prime_volume,m_config.filament_minimal_purge_on_wipe_tower.get_at(j)); // m_config.prime_volume;
                }
            }
        }
    }


    // Let the ToolOrdering class know there will be initial priming extrusions at the start of the print.
    // BBS: priming logic is removed, so don't consider it in tool ordering
    m_wipe_tower_data.tool_ordering = ToolOrdering(*this, (unsigned int) -1, bUseWipeTower2, single_color_flush);
    if (m_wipe_tower_data.tool_ordering.empty() ||
        m_wipe_tower_data.tool_ordering.last_extruder() == unsigned(-1))
        throw SlicingError(L("The print is empty. The model is not printable with current print settings."));

    if (!m_wipe_tower_data.tool_ordering.has_wipe_tower())
        // Don't generate any wipe tower.
        return;

    // Check whether there are any layers in m_tool_ordering, which are marked with has_wipe_tower,
    // they print neither object, nor support. These layers are above the raft and below the object, and they
    // shall be added to the support layers to be printed.
    // see https://github.com/prusa3d/PrusaSlicer/issues/607
    {
        size_t idx_begin = size_t(-1);
        size_t idx_end   = m_wipe_tower_data.tool_ordering.layer_tools().size();
        // Find the first wipe tower layer, which does not have a counterpart in an object or a support layer.
        for (size_t i = 0; i < idx_end; ++ i) {
            const LayerTools &lt = m_wipe_tower_data.tool_ordering.layer_tools()[i];
            if (lt.has_wipe_tower && ! lt.has_object && ! lt.has_support) {
                idx_begin = i;
                break;
            }
        }
        if (idx_begin != size_t(-1)) {
            // Find the position in m_objects.first()->support_layers to insert these new support layers.
            double wipe_tower_new_layer_print_z_first = m_wipe_tower_data.tool_ordering.layer_tools()[idx_begin].print_z;
            auto it_layer = m_objects.front()->support_layers().begin();
            auto it_end   = m_objects.front()->support_layers().end();
            for (; it_layer != it_end && (*it_layer)->print_z - EPSILON < wipe_tower_new_layer_print_z_first; ++ it_layer);
            // Find the stopper of the sequence of wipe tower layers, which do not have a counterpart in an object or a support layer.
            for (size_t i = idx_begin; i < idx_end; ++ i) {
                LayerTools &lt = const_cast<LayerTools&>(m_wipe_tower_data.tool_ordering.layer_tools()[i]);
                if (! (lt.has_wipe_tower && ! lt.has_object && ! lt.has_support))
                    break;
                lt.has_support = true;
                // Insert the new support layer.
                double height    = lt.print_z - (i == 0 ? 0. : m_wipe_tower_data.tool_ordering.layer_tools()[i-1].print_z);
                //FIXME the support layer ID is set to -1, as Vojtech hopes it is not being used anyway.
                it_layer = m_objects.front()->insert_support_layer(it_layer, -1, 0, height, lt.print_z, lt.print_z - 0.5 * height);
                ++ it_layer;
            }
        }
    }
    this->throw_if_canceled();

    if (!bUseWipeTower2 && !active_tool_tower) {
        // in BBL machine, wipe tower is only use to prime extruder. So just use a global wipe volume.
        WipeTower wipe_tower(m_config, m_plate_index, m_origin, m_config.prime_volume, m_wipe_tower_data.tool_ordering.first_extruder(),
                             m_wipe_tower_data.tool_ordering.empty() ? 0.f : m_wipe_tower_data.tool_ordering.back().print_z);

        // wipe_tower.set_retract();
        // wipe_tower.set_zhop();

        // Set the extruder & material properties at the wipe tower object.
        for (size_t i = 0; i < number_of_extruders; ++i)
            wipe_tower.set_extruder(i, m_config);

        // BBS: remove priming logic, but must initialize priming to avoid null pointer crash in WipeTowerIntegration
        m_wipe_tower_data.priming = Slic3r::make_unique<std::vector<WipeTower::ToolChangeResult>>();
        // m_wipe_tower_data.priming = Slic3r::make_unique<std::vector<WipeTower::ToolChangeResult>>(
        //    wipe_tower.prime((float)this->skirt_first_layer_height(), m_wipe_tower_data.tool_ordering.all_extruders(), false));

        // Lets go through the wipe tower layers and determine pairs of extruder changes for each
        // to pass to wipe_tower (so that it can use it for planning the layout of the tower)
        {
            // BBS: priming logic is removed, so get the initial extruder by first_extruder()
            unsigned int current_extruder_id = m_wipe_tower_data.tool_ordering.first_extruder();
            for (auto &layer_tools : m_wipe_tower_data.tool_ordering.layer_tools()) { // for all layers
                if (!layer_tools.has_wipe_tower)
                    continue;

                // The BBL-compatible path can send purge to object infill.
                // Reserve half of the available purge for the skeleton and
                // size it for the largest transition on this layer.
                float max_layer_skeleton_flush_volume = 0.f;
                unsigned int planning_extruder_id = current_extruder_id;
                for (unsigned int extruder_id : layer_tools.extruders) {
                    if (planning_extruder_id < number_of_extruders && extruder_id < number_of_extruders &&
                        planning_extruder_id != extruder_id) {
                        max_layer_skeleton_flush_volume = std::max(
                            max_layer_skeleton_flush_volume,
                            (float)(wipe_volumes[planning_extruder_id][extruder_id] * m_config.flush_multiplier));
                    }
                    planning_extruder_id = extruder_id;
                }
                if (resize_skeleton)
                    replace_skeletons_for_flush_volume(*this, layer_tools.print_z, max_layer_skeleton_flush_volume);

                bool first_layer = &layer_tools == &m_wipe_tower_data.tool_ordering.front();
                wipe_tower.plan_toolchange((float) layer_tools.print_z, (float) layer_tools.wipe_tower_layer_height, current_extruder_id,
                                           current_extruder_id);

                for (size_t extruder_idx = 0; extruder_idx < layer_tools.extruders.size(); ++extruder_idx) {
                    const auto extruder_id = layer_tools.extruders[extruder_idx];
                    // BBS: priming logic is removed, so no need to do toolchange for first extruder
                    if (/*(first_layer && extruder_id == m_wipe_tower_data.tool_ordering.all_extruders().back()) || */ extruder_id !=
                        current_extruder_id) {
                        float volume_to_purge = wipe_volumes[current_extruder_id][extruder_id];
                        volume_to_purge *= m_config.flush_multiplier;

                        // Not all of that can be used for infill purging:
                        // volume_to_purge -= (float)m_config.filament_minimal_purge_on_wipe_tower.get_at(extruder_id);

                        // try to assign some infills/objects for the wiping:
                        volume_to_purge = layer_tools.wiping_extrusions().mark_wiping_extrusions(
                            *this, current_extruder_id, extruder_id, volume_to_purge,
                            kSkeletonFlushShare * volume_to_purge);

                        // add back the minimal amount toforce on the wipe tower:
                        // volume_to_purge += (float)m_config.filament_minimal_purge_on_wipe_tower.get_at(extruder_id);

                        // request a toolchange at the wipe tower with at least volume_to_wipe purging amount
                        wipe_tower.plan_toolchange((float) layer_tools.print_z, (float) layer_tools.wipe_tower_layer_height,
                                                   current_extruder_id, extruder_id, std::max<float>(m_config.prime_volume,m_config.filament_minimal_purge_on_wipe_tower.get_at(current_extruder_id)),
                                                   volume_to_purge);
                        current_extruder_id = extruder_id;
                    }
                }
                layer_tools.wiping_extrusions().ensure_perimeters_infills_order(*this);

                // if enable timelapse, slice all layer
                if (enable_timelapse_print()) {
                    if (layer_tools.wipe_tower_partitions == 0 && !layer_tools.extra_interlayer_wipe)
                        wipe_tower.set_last_layer_extruder_fill(false);
                    continue;
                }

                if (&layer_tools == &m_wipe_tower_data.tool_ordering.back() || (&layer_tools + 1)->wipe_tower_partitions == 0)
                    break;
            }
        }

        // Generate the wipe tower layers.
        m_wipe_tower_data.tool_changes.reserve(m_wipe_tower_data.tool_ordering.layer_tools().size());
        wipe_tower.generate(m_wipe_tower_data.tool_changes);
        m_wipe_tower_data.depth      = wipe_tower.get_depth();
        m_wipe_tower_data.brim_width = wipe_tower.get_brim_width();
       
        // Unload the current filament over the purge tower.
        coordf_t layer_height = m_objects.front()->slicing_parameters().layer_height;
        if (m_wipe_tower_data.tool_ordering.back().wipe_tower_partitions > 0) {
            // The wipe tower goes up to the last layer of the print.
            if (wipe_tower.layer_finished()) {
                // The wipe tower is printed to the top of the print and it has no space left for the final extruder purge.
                // Lift Z to the next layer.
                wipe_tower.set_layer(float(m_wipe_tower_data.tool_ordering.back().print_z + layer_height), float(layer_height), 0, false,
                                     true);
            } else {
                // There is yet enough space at this layer of the wipe tower for the final purge.
            }
        } else {
            // The wipe tower does not reach the last print layer, perform the pruge at the last print layer.
            assert(m_wipe_tower_data.tool_ordering.back().wipe_tower_partitions == 0);
            wipe_tower.set_layer(float(m_wipe_tower_data.tool_ordering.back().print_z), float(layer_height), 0, false, true);
        }
        m_wipe_tower_data.final_purge = Slic3r::make_unique<WipeTower::ToolChangeResult>(wipe_tower.tool_change((unsigned int) (-1)));

        m_wipe_tower_data.used_filament         = wipe_tower.get_used_filament();
        m_wipe_tower_data.number_of_toolchanges = wipe_tower.get_number_of_toolchanges();
        const Vec3d origin                      = this->get_plate_origin();
        m_fake_wipe_tower.set_fake_extrusion_data(wipe_tower.position(), wipe_tower.width(), wipe_tower.get_height(),
                                                  wipe_tower.get_layer_height(), m_wipe_tower_data.depth, m_wipe_tower_data.brim_width,
                                                  {scale_(origin.x()), scale_(origin.y())});
    }
    else if (active_tool_tower || m_machine_vender->is_firmwaresoft_mm_printer()) {
        if (!active_tool_tower && m_config.single_extruder_multi_material_priming && bUseWipeTower2) {
            WipeTower2 priming_wipe_tower(m_config, m_default_region_config, m_plate_index, m_origin, wipe_volumes,
                                          m_wipe_tower_data.tool_ordering.first_extruder());
            for (size_t i = 0; i < number_of_extruders; ++i)
                priming_wipe_tower.set_extruder(i, m_config);
            m_wipe_tower_data.priming = Slic3r::make_unique<std::vector<WipeTower::ToolChangeResult>>(
                priming_wipe_tower.prime((float) this->skirt_first_layer_height(), m_wipe_tower_data.tool_ordering.all_extruders(), false));
        } else {
            m_wipe_tower_data.priming = Slic3r::make_unique<std::vector<WipeTower::ToolChangeResult>>();
        }

        {
            // Initialize the wipe tower.
            WipeTowerCreality wipe_tower(m_config, m_default_region_config, m_plate_index, m_origin, wipe_volumes,
                                            m_wipe_tower_data.tool_ordering.first_extruder());

            // Set the extruder & material properties at the wipe tower object.
            for (size_t i = 0; i < number_of_extruders; ++i)
                wipe_tower.set_extruder(i, m_config);

            // Lets go through the wipe tower layers and determine pairs of extruder changes for each
            // to pass to wipe_tower (so that it can use it for planning the layout of the tower)
            {
                unsigned int current_extruder_id = active_tool_tower ?
                    m_wipe_tower_data.tool_ordering.first_extruder() :
                    m_wipe_tower_data.tool_ordering.all_extruders().back();
                const bool use_filament_change_topology = m_config.support_filament_nozzle_mapping.value &&
                                                          m_config.nozzle_diameter.size() > 1;
                PhysicalNozzleStateRecorder nozzle_state_recorder(m_config.nozzle_diameter.size());
                if (use_filament_change_topology) {
                    current_extruder_id = m_wipe_tower_data.tool_ordering.first_non_support_extruder(
                        m_config, current_extruder_id);
                    // The start G-code has already requested the first logical filament. Do not infer
                    // any other nozzle residency from filament_map: every other nozzle remains a
                    // first-use target until its own load transaction is planned.
                    if (!nozzle_state_recorder.seed(
                        static_cast<int>(get_physical_nozzle_index(m_config, current_extruder_id)),
                        static_cast<int>(current_extruder_id))) {
                        throw Slic3r::InvalidArgument("Failed to initialize physical nozzle filament state.");
                    }
                }
                using FilamentFlushMatrix = std::vector<std::vector<float>>;
                std::vector<FilamentFlushMatrix> wipe_volumes_by_nozzle;
                if (use_filament_change_topology) {
                    const std::vector<float> all_flush_volumes(cast<float>(m_config.flush_volumes_matrix.values));
                    const size_t matrix_size_per_nozzle = size_t(number_of_extruders) * number_of_extruders;
                    const size_t expected_matrix_size = matrix_size_per_nozzle * m_config.nozzle_diameter.size();
                    const bool has_per_nozzle_matrices = all_flush_volumes.size() == expected_matrix_size;
                    const bool has_legacy_matrix = all_flush_volumes.size() == matrix_size_per_nozzle;
                    if (!has_per_nozzle_matrices && !has_legacy_matrix)
                        throw Slic3r::InvalidArgument("Invalid flush volume matrix for filament change topology.");
                    wipe_volumes_by_nozzle.reserve(m_config.nozzle_diameter.size());
                    for (size_t physical_nozzle_id = 0; physical_nozzle_id < m_config.nozzle_diameter.size(); ++physical_nozzle_id) {
                        const size_t matrix_offset = has_per_nozzle_matrices ?
                                                         physical_nozzle_id * matrix_size_per_nozzle : 0;
                        FilamentFlushMatrix nozzle_wipe_volumes;
                        nozzle_wipe_volumes.reserve(number_of_extruders);
                        for (unsigned int source_id = 0; source_id < number_of_extruders; ++source_id)
                            nozzle_wipe_volumes.emplace_back(
                                all_flush_volumes.begin() + matrix_offset + source_id * number_of_extruders,
                                all_flush_volumes.begin() + matrix_offset + (source_id + 1) * number_of_extruders);
                        wipe_volumes_by_nozzle.emplace_back(std::move(nozzle_wipe_volumes));
                    }
                }
                auto layer_round_wipe_wall_enabled = [this](coordf_t print_z) {
                    if (!with_tower_skeleton_capability(m_config))
                        return false;
                    for (const PrintObject* object : m_objects)
                        if (object->config().flush_into_skeleton.value && object->get_layer_at_printz(print_z, EPSILON) != nullptr)
                            return true;
                    return false;
                };
                // Local to this pass. The finalized LayerTools vector stays in place during planning.
                LayerTools* previous_source = nullptr;
                SharedWipeTowerRange previous_range{};
                for (auto& layer_tools : m_wipe_tower_data.tool_ordering.layer_tools()) { // for all layers
                    layer_tools.shared_wipe_tower_range.reset();
                    if (!layer_tools.has_wipe_tower)
                        continue;

                    if (active_tool_tower) {
                        // The tower is printed with the active filament.
                        // Material purge remains on model paths when an
                        // explicit flush-into-infill/object/support option is
                        // enabled; the tower itself stays purge-free.
                        const float wipe_tower_extrusion_height = float(std::max(
                            layer_tools.wipe_tower_layer_height, layer_tools.layer_height));
                        const bool flush_into_model = legacy_wiping_extrusions_enabled(*this);
                        for (const unsigned int extruder_id : layer_tools.extruders) {
                            if (extruder_id == current_extruder_id)
                                continue;
                            if (current_extruder_id < wipe_volumes_creatily.size() &&
                                extruder_id < wipe_volumes_creatily[current_extruder_id].size()) {
                                const float purge_volume = wipe_volumes_creatily[current_extruder_id][extruder_id] *
                                    m_config.flush_multiplier;
                                if (flush_into_model && purge_volume > EPSILON)
                                    layer_tools.wiping_extrusions().mark_wiping_extrusions(
                                        *this, current_extruder_id, extruder_id, purge_volume, 0.f,
                                        false, false, false, false, false);
                            }
                            current_extruder_id = extruder_id;
                        }
                        if (flush_into_model)
                            layer_tools.wiping_extrusions().ensure_perimeters_infills_order(*this);
                        wipe_tower.plan_active_tool_layer((float) layer_tools.print_z, wipe_tower_extrusion_height,
                            current_extruder_id);
                        continue;
                    }

                    // Only the purge left after the mandatory wipe-tower
                    // minimum can be assigned to object skeletons. Use the
                    // largest available amount for this layer before marking
                    // any extrusion collection.
                    float max_layer_skeleton_flush_volume = 0.f;
                    unsigned int planning_extruder_id = current_extruder_id;
                    for (unsigned int extruder_id : layer_tools.extruders) {
                        if (planning_extruder_id < number_of_extruders && extruder_id < number_of_extruders &&
                            planning_extruder_id != extruder_id) {
                            const float purge_volume =
                                wipe_volumes_creatily[planning_extruder_id][extruder_id] * m_config.flush_multiplier;
                            const float volume_to_wipe_min = std::max<float>(
                                m_config.prime_volume,
                                m_config.filament_minimal_purge_on_wipe_tower.get_at(extruder_id));
                            const float skeleton_flush_volume = m_config.purge_in_prime_tower
                                ? 0.f
                                : std::max(purge_volume - volume_to_wipe_min, 0.f);
                            max_layer_skeleton_flush_volume = std::max(
                                max_layer_skeleton_flush_volume, skeleton_flush_volume);
                        }
                        planning_extruder_id = extruder_id;
                    }
                    if (resize_skeleton)
                        replace_skeletons_for_flush_volume(*this, layer_tools.print_z, max_layer_skeleton_flush_volume);

                    bool first_layer = &layer_tools == &m_wipe_tower_data.tool_ordering.front();
                    const bool round_wipe_wall = layer_round_wipe_wall_enabled(layer_tools.print_z);
                    const float wipe_tower_extrusion_height = float(std::max(
                        layer_tools.wipe_tower_layer_height, layer_tools.layer_height));
                    // Only the initial same-tool call registers this print layer.
                    const size_t layers_before = wipe_tower.planned_layer_count();
                    wipe_tower.plan_toolchange((float) layer_tools.print_z, wipe_tower_extrusion_height,
                                                current_extruder_id, current_extruder_id, 0.f, 0.f, false, round_wipe_wall,
                                                layer_tools.extra_interlayer_wipe);
                    const size_t layers_after = wipe_tower.planned_layer_count();
                    const size_t change_begin = wipe_tower.current_layer_change_count();
                    for (size_t extruder_idx = 0; extruder_idx < layer_tools.extruders.size(); ++extruder_idx) {
                        const auto extruder_id = layer_tools.extruders[extruder_idx];
                        if ((first_layer && extruder_id == m_wipe_tower_data.tool_ordering.all_extruders().back()) ||
                            extruder_id != current_extruder_id) {
                            float volume_to_wipe     = std::max<float>(m_config.prime_volume,
                                                                        m_config.filament_minimal_purge_on_wipe_tower.get_at(extruder_id));
                            float volume_to_wipe_min = volume_to_wipe;
                            float purge_volume       = 0.0;
                            std::optional<FilamentChangeTopology> filament_change_topology;
                            unsigned int flush_source_extruder_id = current_extruder_id;
                            if (use_filament_change_topology) {
                                const int previous_physical_nozzle_id = static_cast<int>(
                                    get_physical_nozzle_index(m_config, current_extruder_id));
                                const int next_physical_nozzle_id = static_cast<int>(
                                    get_physical_nozzle_index(m_config, extruder_id));
                                filament_change_topology = nozzle_state_recorder.evaluate(
                                    static_cast<int>(extruder_id), previous_physical_nozzle_id,
                                    next_physical_nozzle_id);
                                if (!filament_change_topology)
                                    throw Slic3r::InvalidArgument("Invalid physical nozzle in filament change topology.");
                                if (filament_change_topology->target_residency_known)
                                    flush_source_extruder_id = static_cast<unsigned int>(
                                        filament_change_topology->target_resident_filament_id);
                            }
                            // if (m_config.purge_in_prime_tower) {
                            if (!filament_change_topology || filament_change_topology->target_residency_known) {
                                if (filament_change_topology) {
                                    const size_t target_nozzle_id = static_cast<size_t>(
                                        filament_change_topology->next_physical_nozzle_id);
                                    purge_volume = wipe_volumes_by_nozzle[target_nozzle_id][flush_source_extruder_id][extruder_id];
                                } else {
                                    purge_volume = wipe_volumes_creatily[flush_source_extruder_id][extruder_id];
                                }
                                purge_volume *= m_config.flush_multiplier;
                            }
                            // Not all of that can be used for infill purging:

                            //(float) m_config.filament_minimal_purge_on_wipe_tower.get_at(extruder_id);

                            // try to assign some infills/objects for the wiping:
                            const bool force_external_fill_flush = skeleton_packing_mode &&
                                flush_into_skeleton_force_external_fill_flush(*this, layer_tools.print_z);
                            const bool packing_transition =
                                skeleton_packing_mode &&
                                layer_filament_wipe_packing_uses_infill(layer_tools.print_z, current_extruder_id, extruder_id);
                            if (purge_volume > 0 && !force_external_fill_flush &&
                                (!skeleton_packing_mode || packing_transition)) {
                                const float available_skeleton_flush_volume =
                                    m_config.purge_in_prime_tower ? 0.f :
                                    std::max(purge_volume - volume_to_wipe_min, 0.f);
                                const float skeleton_flush_volume = packing_transition ?
                                    available_skeleton_flush_volume :
                                    kSkeletonFlushShare * available_skeleton_flush_volume;
                                purge_volume = layer_tools.wiping_extrusions().mark_wiping_extrusions(
                                    *this, current_extruder_id, extruder_id, purge_volume, skeleton_flush_volume,
                                    packing_transition, false, false, false, packing_transition);
                            }
                            if (m_config.purge_in_prime_tower) {
                                volume_to_wipe = std::max<float>(purge_volume, volume_to_wipe_min);
                                purge_volume   = 0.0;
                            } else {
                                if (round_wipe_wall) {
                                    // Keep the existing tower geometry. The generated
                                    // serpentine extrusion will be deducted from the tail
                                    // of the segmented flush in GCode::set_extruder_new().
                                    volume_to_wipe = volume_to_wipe_min;
                                } else {
                                    purge_volume   = std::max<float>(purge_volume - volume_to_wipe_min, 0.0);
                                    volume_to_wipe = volume_to_wipe_min;
                                }
                            }

                            const bool flush_into_skeleton =
                                layer_tools.wiping_extrusions().skeleton_flush_volume(current_extruder_id, extruder_id) > EPSILON;
                            wipe_tower.plan_toolchange((float) layer_tools.print_z, wipe_tower_extrusion_height,
                                                        current_extruder_id, extruder_id, volume_to_wipe, purge_volume,
                                                        flush_into_skeleton, round_wipe_wall, filament_change_topology);
                            if (filament_change_topology &&
                                !nozzle_state_recorder.commit(*filament_change_topology)) {
                                throw Slic3r::InvalidArgument("Failed to commit physical nozzle filament state.");
                            }
                            current_extruder_id = extruder_id;
                        }
                    }
                    const SharedWipeTowerRange current_range{
                        layers_after - 1, change_begin, wipe_tower.current_layer_change_count(), true};
                    if (layers_before != 0 && layers_after == layers_before) {
                        if (!previous_source || previous_range.tower_layer_idx != current_range.tower_layer_idx ||
                            previous_range.change_end != current_range.change_begin)
                            throw Slic3r::SlicingError("Inconsistent shared wipe tower plan.");
                        // A second (or later) source retroactively closes the preceding range.
                        previous_range.last_in_group = false;
                        previous_source->shared_wipe_tower_range = previous_range;
                        layer_tools.shared_wipe_tower_range = current_range;
                        wipe_tower.mark_current_layer_shared();
                    }
                    previous_source = &layer_tools;
                    previous_range = current_range;

                    layer_tools.wiping_extrusions().ensure_perimeters_infills_order(*this);
                    // if enable timelapse, slice all layer
                    if (enable_timelapse_print()) {
                        if (layer_tools.wipe_tower_partitions == 0 && !layer_tools.extra_interlayer_wipe)
                            wipe_tower.set_last_layer_extruder_fill(false);
                        continue;
                    }
                    if (&layer_tools == &m_wipe_tower_data.tool_ordering.back() ||
                        ((&layer_tools + 1)->wipe_tower_partitions == 0 && !(&layer_tools + 1)->extra_interlayer_wipe))
                        break;
                }
            }

            std::vector<int> categories;
            for (size_t i = 0; i < m_config.filament_adhesiveness_category.values.size(); ++i) {
                categories.push_back(m_config.filament_adhesiveness_category.get_at(i));
            }
            wipe_tower.set_filament_categories(categories);

            // Capture before generate() mutates layout, iterators and counters.
            const auto idle_purge_plan = std::make_shared<WipeTowerCreality>(wipe_tower);
            auto regenerate = [this, idle_purge_plan, active_tool_tower, cache = WipeTowerCreality::IdlePurgeCache{}]
                              (const std::vector<float>& timed_volumes, std::function<void()>* deferred_mesh) mutable {
                WipeTowerCreality wipe_tower(*idle_purge_plan);
                auto& layers = m_wipe_tower_data.tool_changes;
                if (timed_volumes.empty()) {
                    cache = {};
                    wipe_tower.plan_idle_purges({}, &m_normal_tower_purge_volumes);
                    layers.clear();
                    layers.reserve(m_wipe_tower_data.tool_ordering.layer_tools().size());
                    wipe_tower.generate(layers);
                } else {
                    wipe_tower.regenerate_idle_purges(timed_volumes, layers, cache);
                }
                if (m_wipe_tower_data.tool_changes.empty()) {
                    if (deferred_mesh) *deferred_mesh = {};
                    // Keep the surviving model paths, but do not send G-code
                    // generation into an empty tower or emit a final tower purge.
                    for (LayerTools& layer : m_wipe_tower_data.tool_ordering.layer_tools()) {
                        layer.has_wipe_tower = false;
                        layer.wipe_tower_partitions = 0;
                    }
                    m_wipe_tower_data.clear();
                    m_wipe_tower_data.number_of_toolchanges = 0;
                    m_wipe_tower_data.height = 0.f;
                    m_wipe_tower_data.z_and_depth_pairs.clear();
                    m_wipe_tower_data.bbx.reset();
                    m_wipe_tower_data.stable_cone.points.clear();
                    m_wipe_tower_data.wipe_tower_mesh_data.reset();
                    m_fake_wipe_tower.set_fake_extrusion_data(wipe_tower.position(), 0.f, 0.f,
                        m_config.initial_layer_print_height, 0.f, {}, 0.f,
                        m_config.wipe_tower_rotation_angle, 0.f, Vec2d::Zero());
                    return;
                }
                m_wipe_tower_data.depth             = wipe_tower.get_depth();
                m_wipe_tower_data.z_and_depth_pairs = wipe_tower.get_z_and_depth_pairs();
                m_wipe_tower_data.brim_width        = wipe_tower.get_brim_width();
                m_wipe_tower_data.height            = wipe_tower.get_wipe_tower_height();
                m_wipe_tower_data.bbx               = wipe_tower.get_bbx();
                m_wipe_tower_data.stable_cone       = wipe_tower.get_wipe_tower_stable_cone();

                // Unload the current filament over the purge tower.
                coordf_t layer_height = m_objects.front()->slicing_parameters().layer_height;
                if (m_wipe_tower_data.tool_ordering.back().wipe_tower_partitions > 0) {
                    // The wipe tower goes up to the last layer of the print.
                    if (wipe_tower.layer_finished()) {
                        // The wipe tower is printed to the top of the print and it has no space left for the final extruder purge.
                        // Lift Z to the next layer.
                        wipe_tower.set_layer(float(m_wipe_tower_data.tool_ordering.back().print_z + layer_height), float(layer_height), 0,
                                                false, true);
                    } else {
                        // There is yet enough space at this layer of the wipe tower for the final purge.
                    }
                } else {
                    // The wipe tower does not reach the last print layer, perform the pruge at the last print layer.
                    assert(m_wipe_tower_data.tool_ordering.back().wipe_tower_partitions == 0);
                    wipe_tower.set_layer(float(m_wipe_tower_data.tool_ordering.back().print_z), float(layer_height), 0, false, true);
                }
                m_wipe_tower_data.final_purge = active_tool_tower ?
                    Slic3r::make_unique<WipeTower::ToolChangeResult>() :
                    Slic3r::make_unique<WipeTower::ToolChangeResult>(wipe_tower.tool_change((unsigned int) (-1)));

                m_wipe_tower_data.used_filament         = wipe_tower.get_used_filament();
                m_wipe_tower_data.number_of_toolchanges = wipe_tower.get_number_of_toolchanges();
                if (deferred_mesh) {
                    *deferred_mesh = [this, width = wipe_tower.width(), depth = wipe_tower.get_depth(),
                        height = wipe_tower.get_wipe_tower_height(), brim_width = wipe_tower.get_brim_width(),
                        cone = config().prime_tower_enhance_type == PrimeTowerEnhanceType::pteCone,
                        stable_cone = m_wipe_tower_data.stable_cone, outer_wall = wipe_tower.get_outer_wall()] {
                        m_wipe_tower_data.construct_mesh(width, depth, height, brim_width, cone, stable_cone, &outer_wall);
                    };
                } else {
                    m_wipe_tower_data.construct_mesh(wipe_tower.width(), wipe_tower.get_depth(), wipe_tower.get_wipe_tower_height(),
                                                        wipe_tower.get_brim_width(),
                                                        config().prime_tower_enhance_type == PrimeTowerEnhanceType::pteCone,
                                                        m_wipe_tower_data.stable_cone, &wipe_tower.get_outer_wall());
                }
                const Vec3d origin = this->get_plate_origin();
                if (config().prime_tower_enhance_type == PrimeTowerEnhanceType::pteCornerRib && m_wipe_tower_data.bbx.defined) {
                    const Vec2d collision_size = m_wipe_tower_data.bbx.size();
                    const Vec2f collision_pos = wipe_tower.position() +
                        (Eigen::Rotation2Dd(Geometry::deg2rad(config().wipe_tower_rotation_angle.value)) * m_wipe_tower_data.bbx.min).cast<float>();
                    m_fake_wipe_tower.set_fake_extrusion_data(
                        collision_pos, float(collision_size.x()),
                        wipe_tower.get_wipe_tower_height(), this->skirt_first_layer_height(), float(collision_size.y()), {}, 0.f,
                        config().wipe_tower_rotation_angle, 0.f, {scale_(origin.x()), scale_(origin.y())});
                } else {
                    m_fake_wipe_tower.set_fake_extrusion_data(wipe_tower.position(), wipe_tower.width(), wipe_tower.get_wipe_tower_height(),
                                                                this->skirt_first_layer_height(), m_wipe_tower_data.depth,
                                                                m_wipe_tower_data.z_and_depth_pairs, m_wipe_tower_data.brim_width,
                                                                config().wipe_tower_rotation_angle, config().wipe_tower_cone_angle,
                                                                {scale_(origin.x()), scale_(origin.y())});
                }
            };
            regenerate({}, nullptr);
            m_wipe_tower_data.single_color_time_flush = single_color_flush && !m_wipe_tower_data.tool_changes.empty();
            if (!active_tool_tower && !m_wipe_tower_data.tool_changes.empty())
                m_regenerate_idle_purge_tower = std::move(regenerate);
          }

    } else {
        // Initialize the wipe tower.
        WipeTower2 wipe_tower(m_config, m_default_region_config, m_plate_index, m_origin, wipe_volumes,
                              m_wipe_tower_data.tool_ordering.first_extruder());

        // wipe_tower.set_retract();
        // wipe_tower.set_zhop();

        // Set the extruder & material properties at the wipe tower object.
        for (size_t i = 0; i < number_of_extruders; ++i)
            wipe_tower.set_extruder(i, m_config);

        m_wipe_tower_data.priming = Slic3r::make_unique<std::vector<WipeTower::ToolChangeResult>>(
        wipe_tower.prime((float) this->skirt_first_layer_height(), m_wipe_tower_data.tool_ordering.all_extruders(), false));

        // Lets go through the wipe tower layers and determine pairs of extruder changes for each
        // to pass to wipe_tower (so that it can use it for planning the layout of the tower)
        {
            unsigned int current_extruder_id = m_wipe_tower_data.tool_ordering.all_extruders().back();
            for (auto &layer_tools : m_wipe_tower_data.tool_ordering.layer_tools()) { // for all layers
                if (!layer_tools.has_wipe_tower)
                    continue;

                // WipeTower2 can assign object infill only when purge is
                // configured for the prime tower. Reserve its mandatory tower
                // minimum and size the candidate skeleton for the remainder.
                float max_layer_skeleton_flush_volume = 0.f;
                unsigned int planning_extruder_id = current_extruder_id;
                for (unsigned int extruder_id : layer_tools.extruders) {
                    if (planning_extruder_id < number_of_extruders && extruder_id < number_of_extruders &&
                        planning_extruder_id != extruder_id && m_config.purge_in_prime_tower) {
                        const float purge_volume =
                            wipe_volumes[planning_extruder_id][extruder_id] * m_config.flush_multiplier;
                        const float tower_minimum = m_config.filament_minimal_purge_on_wipe_tower.get_at(extruder_id);
                        max_layer_skeleton_flush_volume = std::max(
                            max_layer_skeleton_flush_volume, std::max(purge_volume - tower_minimum, 0.f));
                    }
                    planning_extruder_id = extruder_id;
                }
                if (resize_skeleton)
                    replace_skeletons_for_flush_volume(*this, layer_tools.print_z, max_layer_skeleton_flush_volume);

                bool first_layer = &layer_tools == &m_wipe_tower_data.tool_ordering.front();
                wipe_tower.plan_toolchange((float) layer_tools.print_z, (float) layer_tools.wipe_tower_layer_height, current_extruder_id,
                                           current_extruder_id, false);
                for (size_t extruder_idx = 0; extruder_idx < layer_tools.extruders.size(); ++extruder_idx) {
                    const auto extruder_id = layer_tools.extruders[extruder_idx];
                    if ((first_layer && extruder_id == m_wipe_tower_data.tool_ordering.all_extruders().back()) ||  extruder_id !=
                        current_extruder_id) {
                        float volume_to_wipe = std::max<float>(m_config.prime_volume, m_config.filament_minimal_purge_on_wipe_tower.get_at(extruder_id)); // m_config.prime_volume;
                        if (m_config.purge_in_prime_tower) {
                            volume_to_wipe = wipe_volumes[current_extruder_id][extruder_id]; // total volume to wipe after this toolchange
                            volume_to_wipe *= m_config.flush_multiplier;
                            // Not all of that can be used for infill purging:
                            volume_to_wipe -= (float) m_config.filament_minimal_purge_on_wipe_tower.get_at(extruder_id);

                            // try to assign some infills/objects for the wiping:
                            volume_to_wipe = layer_tools.wiping_extrusions().mark_wiping_extrusions(
                                *this, current_extruder_id, extruder_id, volume_to_wipe,
                                kSkeletonFlushShare * volume_to_wipe);

                            // add back the minimal amount toforce on the wipe tower:
                            volume_to_wipe += (float) m_config.filament_minimal_purge_on_wipe_tower.get_at(extruder_id);
                        }

                        // request a toolchange at the wipe tower with at least volume_to_wipe purging amount
                        wipe_tower.plan_toolchange((float) layer_tools.print_z, (float) layer_tools.wipe_tower_layer_height,
                                                   current_extruder_id, extruder_id, volume_to_wipe);
                        current_extruder_id = extruder_id;
                    }
                }
                layer_tools.wiping_extrusions().ensure_perimeters_infills_order(*this);
                if (&layer_tools == &m_wipe_tower_data.tool_ordering.back() || (&layer_tools + 1)->wipe_tower_partitions == 0)
                    break;
            }
        }

        // Generate the wipe tower layers.
        m_wipe_tower_data.tool_changes.reserve(m_wipe_tower_data.tool_ordering.layer_tools().size());
        wipe_tower.generate(m_wipe_tower_data.tool_changes);
        m_wipe_tower_data.depth             = wipe_tower.get_depth();
        m_wipe_tower_data.z_and_depth_pairs = wipe_tower.get_z_and_depth_pairs();
        m_wipe_tower_data.brim_width        = wipe_tower.get_brim_width();
        m_wipe_tower_data.height            = wipe_tower.get_wipe_tower_height();

        // Unload the current filament over the purge tower.
        coordf_t layer_height = m_objects.front()->slicing_parameters().layer_height;
        if (m_wipe_tower_data.tool_ordering.back().wipe_tower_partitions > 0) {
            // The wipe tower goes up to the last layer of the print.
            if (wipe_tower.layer_finished()) {
                // The wipe tower is printed to the top of the print and it has no space left for the final extruder purge.
                // Lift Z to the next layer.
                wipe_tower.set_layer(float(m_wipe_tower_data.tool_ordering.back().print_z + layer_height), float(layer_height), 0, false,
                                     true);
            } else {
                // There is yet enough space at this layer of the wipe tower for the final purge.
            }
        } else {
            // The wipe tower does not reach the last print layer, perform the pruge at the last print layer.
            assert(m_wipe_tower_data.tool_ordering.back().wipe_tower_partitions == 0);
            wipe_tower.set_layer(float(m_wipe_tower_data.tool_ordering.back().print_z), float(layer_height), 0, false, true);
        }
        m_wipe_tower_data.final_purge = Slic3r::make_unique<WipeTower::ToolChangeResult>(wipe_tower.tool_change((unsigned int) (-1)));

        m_wipe_tower_data.used_filament         = wipe_tower.get_used_filament();
        m_wipe_tower_data.number_of_toolchanges = wipe_tower.get_number_of_toolchanges();
        const Vec3d origin                      = this->get_plate_origin();
        m_fake_wipe_tower.set_fake_extrusion_data(wipe_tower.position(), wipe_tower.width(), wipe_tower.get_wipe_tower_height(),
                                                  this->skirt_first_layer_height(), m_wipe_tower_data.depth,
                                                  m_wipe_tower_data.z_and_depth_pairs, m_wipe_tower_data.brim_width,
                                                  config().wipe_tower_rotation_angle, config().wipe_tower_cone_angle,
                                                  {scale_(origin.x()), scale_(origin.y())});
    }
}

// Generate a recommended G-code output file name based on the format template, default extension, and template parameters
// (timestamps, object placeholders derived from the model, current placeholder prameters and print statistics.
// Use the final print statistics if available, or just keep the print statistics placeholders if not available yet (before G-code is finalized).
std::string Print::output_filename(const std::string &filename_base) const
{
    // Set the placeholders for the data know first after the G-code export is finished.
    // These values will be just propagated into the output file name.
    DynamicConfig config = this->finished() ? this->print_statistics().config() : this->print_statistics().placeholders();
    config.set_key_value("num_filaments", new ConfigOptionInt((int)m_config.nozzle_diameter.size()));
    config.set_key_value("num_extruders", new ConfigOptionInt((int) m_config.nozzle_diameter.size()));
    config.set_key_value("plate_name", new ConfigOptionString(get_plate_name()));
    config.set_key_value("plate_number", new ConfigOptionString(get_plate_number_formatted()));
    config.set_key_value("model_name", new ConfigOptionString(get_model_name()));

    return this->PrintBase::output_filename(m_config.filename_format.value, ".gcode", filename_base, &config);
}

std::string Print::get_model_name() const
{
    if (model().model_info != nullptr)
    {
        return model().model_info->model_name;
    } else {
        return "";
    }
}

std::string Print::get_plate_number_formatted() const
{
    std::string plate_number = std::to_string(get_plate_index() + 1);
    static const size_t n_zero = 2;

    return std::string(n_zero - std::min(n_zero, plate_number.length()), '0') + plate_number;
}

//BBS: add gcode file preload logic
void Print::set_gcode_file_ready()
{
    m_gcode_export_uses_execution_plan = false;
    update_execution_tower_preview(nullptr);
    this->set_started(psGCodeExport);
	this->set_done(psGCodeExport);
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ <<  boost::format(": done");
}
//BBS: add gcode file preload logic
void Print::set_gcode_file_invalidated()
{
    this->invalidate_step(psGCodeExport);
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ <<  boost::format(": done");
}

//BBS: add gcode file preload logic
void Print::export_gcode_from_previous_file(const std::string& file, GCodeProcessorResult* result, ThumbnailsGeneratorCallback thumbnail_cb)
{
    wait_for_gcode_write();
    try {
        GCodeProcessor processor;
        const Vec3d origin = this->get_plate_origin();
        processor.set_xy_offset(origin(0), origin(1));
        //processor.enable_producers(true);
        processor.process_file(file);
        processor.result().uses_gradient_mixed_filament = uses_gradient_mixed_filament();

        //*result = std::move(processor.extract_result());
        std::lock_guard<std::mutex> result_lock(result->result_mutex);
        result->take(processor.extract_result()); //optimize:replace copy assign
        // Reopening a plate's temporary G-code cannot reconstruct swept-area conflicts.
        result->conflict_result = m_conflict_result;
    } catch (std::exception & /* ex */) {
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ <<  boost::format(": found errors when process gcode file %1%") %file.c_str();
        throw Slic3r::RuntimeError(
            std::string("Failed to process the G-code file ") + file + " from previous 3mf\n");
    }

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ <<  boost::format(":  process the G-code file %1% successfully")%file.c_str();
}

std::tuple<float, float> Print::object_skirt_offset(double margin_height) const
{
    if (config().skirt_loops == 0 || config().skirt_type != stPerObject)
        return std::make_tuple(0, 0);
    
    float max_layer_height    = *std::max_element(config().max_layer_height.values.begin(), config().max_layer_height.values.end());
    const Flow first = skirt_flow(m_objects.empty() ? nullptr : m_objects.front());
    float line_width          = first.width();
    float object_skirt_witdh  = first.width() + (config().skirt_loops - 1) * first.spacing();
    if (uses_per_object_sequential_layering()) {
        for (const PrintObject *object : m_objects) {
            const Flow flow = skirt_flow(object);
            line_width = std::max(line_width, flow.width());
            object_skirt_witdh = std::max(object_skirt_witdh, float(flow.width() + (config().skirt_loops - 1) * flow.spacing()));
        }
    }
    float object_skirt_offset = 0;

    if (is_all_objects_are_short())
        object_skirt_offset = config().skirt_distance + object_skirt_witdh;
    else if (config().draft_shield == dsEnabled || config().skirt_height * max_layer_height > config().nozzle_height - margin_height)
        object_skirt_offset = config().skirt_distance + line_width;
    else if (config().skirt_distance + object_skirt_witdh > config().extruder_clearance_radius/2)
        object_skirt_offset = (config().skirt_distance + object_skirt_witdh - config().extruder_clearance_radius/2);
    else
        return std::make_tuple(0, 0);

    return std::make_tuple(object_skirt_offset, object_skirt_witdh);
}

DynamicConfig PrintStatistics::config() const
{
    DynamicConfig config;
    std::string normal_print_time = short_time(this->estimated_normal_print_time);
    std::string silent_print_time = short_time(this->estimated_silent_print_time);
    config.set_key_value("print_time", new ConfigOptionString(normal_print_time));
    config.set_key_value("normal_print_time", new ConfigOptionString(normal_print_time));
    config.set_key_value("silent_print_time", new ConfigOptionString(silent_print_time));
    config.set_key_value("used_filament", new ConfigOptionFloat(round(this->total_used_filament / 10.) / 100.00));//?????????????????????2???
    config.set_key_value("extruded_volume",           new ConfigOptionFloat(this->total_extruded_volume));
    config.set_key_value("total_cost",                new ConfigOptionFloat(this->total_cost));
    config.set_key_value("total_toolchanges",         new ConfigOptionInt(this->total_toolchanges));
    config.set_key_value("total_weight",              new ConfigOptionFloat(this->total_weight));
    config.set_key_value("total_wipe_tower_cost",     new ConfigOptionFloat(this->total_wipe_tower_cost));
    config.set_key_value("total_wipe_tower_filament", new ConfigOptionFloat(this->total_wipe_tower_filament));
    config.set_key_value("initial_tool",              new ConfigOptionInt(static_cast<int>(this->initial_tool)));
    return config;
}

DynamicConfig PrintStatistics::placeholders()
{
    DynamicConfig config;
    for (const std::string &key : {
        "print_time", "normal_print_time", "silent_print_time",
        "used_filament", "extruded_volume", "total_cost", "total_weight",
        "total_toolchanges", "total_wipe_tower_cost", "total_wipe_tower_filament"})
        config.set_key_value(key, new ConfigOptionString(std::string("{") + key + "}"));
    // "initial_tool" is a zero-based extruder index and may be used to address a vector variable
    // in the filename template (e.g. "filament_type[initial_tool]"). Before the G-code export is
    // finished it must still be an integer so the placeholder parser can use it as an index,
    // otherwise it throws "Non-integer index is not allowed to address a vector variable.".
    config.set_key_value("initial_tool", new ConfigOptionInt(0));
    return config;
}

std::string PrintStatistics::finalize_output_path(const std::string &path_in) const
{
    std::string final_path;
    try {
        boost::filesystem::path path(path_in);
        DynamicConfig cfg = this->config();
        PlaceholderParser pp;
        std::string new_stem = pp.process(path.stem().string(), 0, &cfg);
        final_path = (path.parent_path() / (new_stem + path.extension().string())).string();
    } catch (const std::exception &ex) {
        BOOST_LOG_TRIVIAL(error) << "Failed to apply the print statistics to the export file name: " << ex.what();
        final_path = path_in;
    }
    return final_path;
}

namespace {

// Print::apply() holds the state mutex while it creates slicing parameters.
// Calling Print::extruders() from that path would re-lock the same non-recursive
// mutex through Print::is_step_done(posPerimeters). Slicing parameters precede
// perimeter generation, so use the conservative runtime-to-physical inventory.
std::vector<unsigned int> conservative_shrinkage_extruders(const Print &print)
{
    std::vector<unsigned int> physical =
        print.physical_extruders_for_runtime(print.object_runtime_extruders());
    for (const PrintObject *object : print.objects()) {
        if (!object->has_support_material())
            continue;

        const std::vector<unsigned int> object_physical =
            object->object_extruders();
        append(physical, print.physical_support_extruders_for_runtime(
            static_cast<unsigned int>(object->config().support_filament.value),
            object_physical));
        append(physical, print.physical_support_extruders_for_runtime(
            static_cast<unsigned int>(object->config().support_interface_filament.value),
            object_physical));
    }
    sort_remove_duplicates(physical);
    return physical;
}

bool have_same_shrinkage_compensations(
    const PrintConfig                &config,
    const std::vector<unsigned int> &extruders)
{
    if (extruders.empty())
        return false;

    const double xy = config.filament_shrink.get_at(extruders.front());
    const double z  = config.filament_shrinkage_compensation_z.get_at(extruders.front());
    for (const unsigned int extruder : extruders)
        if (xy != config.filament_shrink.get_at(extruder) ||
            z != config.filament_shrinkage_compensation_z.get_at(extruder))
            return false;
    return true;
}

} // namespace

// Orca: Implement prusa's filament shrink compensation approach.
// Returns whether all conservatively used physical filaments have equal values.
bool Print::has_same_shrinkage_compensations() const
{
    return have_same_shrinkage_compensations(
        m_config, conservative_shrinkage_extruders(*this));
}

// Orca: Implement prusa's filament shrink compensation approach, but amended so 100% from the user is the equivalent to 0 in orca.
// Returns scaling for each axis representing shrinkage compensations in each axis.
Vec3d Print::shrinkage_compensation() const
{
#ifdef CLOUD_SKIP_MESHBOOLEAN
    return Vec3d::Ones();
#else
    return this->shrinkage_compensation(conservative_shrinkage_extruders(*this));
#endif
}

Vec3d Print::shrinkage_compensation(const std::vector<unsigned int> &extruders) const
{
#ifdef CLOUD_SKIP_MESHBOOLEAN
    return Vec3d::Ones();
#else
    const size_t num_physical = m_config.filament_diameter.size();
    if (std::any_of(extruders.begin(), extruders.end(), [num_physical](unsigned int filament) {
            return size_t(filament) >= num_physical;
        }))
        throw SlicingError("Shrinkage compensation references an invalid physical filament.");
    if (!have_same_shrinkage_compensations(m_config, extruders))
        return Vec3d::Ones();

    const unsigned int first_extruder = extruders.front();
    const double xy_shrinkage_percent = m_config.filament_shrink.get_at(first_extruder);
    const double z_shrinkage_percent  = m_config.filament_shrinkage_compensation_z.get_at(first_extruder);

    const double xy_compensation = 100.0 / xy_shrinkage_percent;
    const double z_compensation  = 100.0 / z_shrinkage_percent;

    return { xy_compensation, xy_compensation, z_compensation };
#endif
}

const std::string PrintStatistics::FilamentUsedG     = "filament used [g]";
const std::string PrintStatistics::FilamentUsedGMask = "; filament used [g] =";

const std::string PrintStatistics::TotalFilamentUsedG          = "total filament used [g]";
const std::string PrintStatistics::TotalFilamentUsedGMask      = "; total filament used [g] =";
const std::string PrintStatistics::TotalFilamentUsedGValueMask = "; total filament used [g] = %.2lf\n";

const std::string PrintStatistics::FilamentUsedCm3     = "filament used [cm3]";
const std::string PrintStatistics::FilamentUsedCm3Mask = "; filament used [cm3] =";

const std::string PrintStatistics::FilamentUsedMm     = "filament used [mm]";
const std::string PrintStatistics::FilamentUsedMmMask = "; filament used [mm] =";

const std::string PrintStatistics::FilamentCost     = "filament cost";
const std::string PrintStatistics::FilamentCostMask = "; filament cost =";

const std::string PrintStatistics::TotalFilamentCost          = "total filament cost";
const std::string PrintStatistics::TotalFilamentCostMask      = "; total filament cost =";
const std::string PrintStatistics::TotalFilamentCostValueMask = "; total filament cost = %.2lf\n";

const std::string PrintStatistics::TotalFilamentUsedWipeTower     = "total filament used for wipe tower [g]";
const std::string PrintStatistics::TotalFilamentUsedWipeTowerValueMask = "; total filament used for wipe tower [g] = %.2lf\n";


/*add json export/import related functions */
#define JSON_POLYGON_CONTOUR                "contour"
#define JSON_POLYGON_HOLES                  "holes"
#define JSON_POINTS                 "points"
#define JSON_EXPOLYGON              "expolygon"
#define JSON_ARC_FITTING            "arc_fitting"
#define JSON_OBJECT_NAME            "name"
#define JSON_IDENTIFY_ID          "identify_id"


#define JSON_LAYERS                  "layers"
#define JSON_SUPPORT_LAYERS                  "support_layers"
#define JSON_TREE_SUPPORT_LAYERS                  "tree_support_layers"
#define JSON_LAYER_REGIONS                  "layer_regions"
#define JSON_FIRSTLAYER_GROUPS                  "first_layer_groups"

#define JSON_FIRSTLAYER_GROUP_ID                  "group_id"
#define JSON_FIRSTLAYER_GROUP_VOLUME_IDS          "volume_ids"
#define JSON_FIRSTLAYER_GROUP_SLICES               "slices"

#define JSON_LAYER_PRINT_Z            "print_z"
#define JSON_LAYER_SLICE_Z            "slice_z"
#define JSON_LAYER_HEIGHT             "height"
#define JSON_LAYER_OUTER_PERIMETER_WIDTH "outer_perimeter_width"
#define JSON_LAYER_ID                  "layer_id"
#define JSON_LAYER_SLICED_POLYGONS    "sliced_polygons"
#define JSON_LAYER_SLLICED_BBOXES      "sliced_bboxes"
#define JSON_LAYER_OVERHANG_POLYGONS    "overhang_polygons"
#define JSON_LAYER_OVERHANG_BBOX       "overhang_bbox"

#define JSON_SUPPORT_LAYER_ISLANDS                  "support_islands"
#define JSON_SUPPORT_LAYER_FILLS                    "support_fills"
#define JSON_SUPPORT_LAYER_INTERFACE_ID             "interface_id"
#define JSON_SUPPORT_LAYER_TYPE                     "support_type"

#define JSON_LAYER_REGION_CONFIG_HASH             "config_hash"
#define JSON_LAYER_REGION_SLICES                  "slices"
#define JSON_LAYER_REGION_RAW_SLICES              "raw_slices"
#define JSON_LAYER_REGION_UNMODULATED_RAW_SLICES  "unmodulated_raw_slices"
#define JSON_LAYER_REGION_PERIMETER_PATH_MODULATION_V2_APPLIED "perimeter_path_modulation_v2_applied"
#define JSON_LAYER_REGION_NATIVE_SLICES_REPAIRED "native_slices_repaired"
//#define JSON_LAYER_REGION_ENTITIES                "entities"
#define JSON_LAYER_REGION_THIN_FILLS                  "thin_fills"
#define JSON_LAYER_REGION_FILL_EXPOLYGONS             "fill_expolygons"
#define JSON_LAYER_REGION_FILL_SURFACES               "fill_surfaces"
#define JSON_LAYER_REGION_FILL_NO_OVERLAP             "fill_no_overlap_expolygons"
#define JSON_LAYER_REGION_UNSUPPORTED_BRIDGE_EDGES    "unsupported_bridge_edges"
#define JSON_LAYER_REGION_PERIMETERS                  "perimeters"
#define JSON_LAYER_REGION_FILLS                  "fills"



#define JSON_SURF_TYPE              "surface_type"
#define JSON_SURF_THICKNESS         "thickness"
#define JSON_SURF_THICKNESS_LAYER   "thickness_layers"
#define JSON_SURF_BRIDGE_ANGLE       "bridge_angle"
#define JSON_SURF_EXTRA_PERIMETERS   "extra_perimeters"

#define JSON_ARC_DATA                "arc_data"
#define JSON_ARC_START_INDEX         "start_index"
#define JSON_ARC_END_INDEX           "end_index"
#define JSON_ARC_PATH_TYPE           "path_type"

#define JSON_IS_ARC                  "is_arc"
#define JSON_ARC_LENGTH              "length"
#define JSON_ARC_ANGLE_RADIUS        "angle_radians"
#define JSON_ARC_POLAY_START_THETA   "polar_start_theta"
#define JSON_ARC_POLAY_END_THETA     "polar_end_theta"
#define JSON_ARC_START_POINT          "start_point"
#define JSON_ARC_END_POINT            "end_point"
#define JSON_ARC_DIRECTION            "direction"
#define JSON_ARC_RADIUS               "radius"
#define JSON_ARC_CENTER               "center"

//extrusions
#define JSON_EXTRUSION_ENTITY_TYPE             "entity_type"
#define JSON_EXTRUSION_NO_SORT                 "no_sort"
#define JSON_EXTRUSION_TEXTURE_MAPPING_TOOL    "texture_mapping_extruder_override"
#define JSON_EXTRUSION_PATHS                   "paths"
#define JSON_EXTRUSION_ENTITIES                "entities"
#define JSON_EXTRUSION_TYPE_PATH               "path"
#define JSON_EXTRUSION_TYPE_MULTIPATH          "multipath"
#define JSON_EXTRUSION_TYPE_LOOP               "loop"
#define JSON_EXTRUSION_TYPE_COLLECTION         "collection"
#define JSON_EXTRUSION_POLYLINE                "polyline"
#define JSON_EXTRUSION_OVERHANG_DEGREE         "overhang_degree"
#define JSON_EXTRUSION_CURVE_DEGREE            "curve_degree"
#define JSON_EXTRUSION_MM3_PER_MM              "mm3_per_mm"
#define JSON_EXTRUSION_WIDTH                   "width"
#define JSON_EXTRUSION_HEIGHT                  "height"
#define JSON_EXTRUSION_ROLE                    "role"
#define JSON_EXTRUSION_CUSTOMIZE_FLAG          "customize_flag"
#define JSON_EXTRUSION_NO_EXTRUSION            "no_extrusion"
#define JSON_EXTRUSION_LOCKED_ZAG_SKELETON    "locked_zag_skeleton"
#define JSON_EXTRUSION_LOOP_ROLE               "loop_role"
#define JSON_FLOATING_SHELL_CACHE                "floating_shell_cache"

// Bump when floating-shell path generation changes independently of its settings.
static constexpr int FLOATING_SHELL_PATH_ALGORITHM_REVISION = 9;

static json floating_shell_cache_signature(const PrintObject& object)
{
    return {
        {"path_algorithm_revision", FLOATING_SHELL_PATH_ALGORITHM_REVISION},
        {"detect_narrow_internal_solid_infill", object.config().detect_narrow_internal_solid_infill.value},
        {"detect_floating_vertical_shell", object.config().detect_floating_vertical_shell.value}
    };
}
#define JSON_TEXTURE_MAPPING_FINGERPRINT       "texture_mapping_fingerprint_v1"

namespace {

class TextureMappingCacheFingerprintBuilder
{
public:
    template<class T> void add_scalar(const T &value)
    {
        static_assert(std::is_trivially_copyable<T>::value,
                      "cache fingerprint values must have a stable byte representation");
        this->add_bytes(reinterpret_cast<const unsigned char *>(&value), sizeof(value));
    }

    void add_size(size_t value) { this->add_scalar(uint64_t(value)); }

    void add_string(const std::string &value)
    {
        this->add_size(value.size());
        this->add_bytes(reinterpret_cast<const unsigned char *>(value.data()), value.size());
    }

    template<class T> void add_pod_vector(const std::vector<T> &values)
    {
        static_assert(std::is_trivially_copyable<T>::value,
                      "cache fingerprint vectors must contain POD values");
        this->add_size(values.size());
        if (!values.empty())
            this->add_bytes(reinterpret_cast<const unsigned char *>(values.data()),
                            values.size() * sizeof(T));
    }

    void add_string_vector(const std::vector<std::string> &values)
    {
        this->add_size(values.size());
        for (const std::string &value : values)
            this->add_string(value);
    }

    std::string finish() const
    {
        const auto avalanche = [](uint64_t value) {
            value ^= value >> 30;
            value *= UINT64_C(0xbf58476d1ce4e5b9);
            value ^= value >> 27;
            value *= UINT64_C(0x94d049bb133111eb);
            return value ^ (value >> 31);
        };

        std::ostringstream stream;
        stream << std::hex << std::setfill('0')
               << std::setw(16) << avalanche(m_first)
               << std::setw(16) << avalanche(m_second);
        return stream.str();
    }

private:
    void add_bytes(const unsigned char *data, size_t size)
    {
        for (size_t index = 0; index < size; ++index) {
            const uint64_t byte = data[index];
            m_first ^= byte;
            m_first *= UINT64_C(1099511628211);
            m_second ^= byte + UINT64_C(0x9e3779b97f4a7c15);
            m_second *= UINT64_C(0x100000001b3);
            m_second ^= m_second >> 29;
        }
    }

    uint64_t m_first  { UINT64_C(14695981039346656037) };
    uint64_t m_second { UINT64_C(7809847782465536322) };
};

void add_surface_triangle_uv(TextureMappingCacheFingerprintBuilder &builder,
                             const SurfaceTriangleUv                &triangle_uv)
{
    builder.add_scalar(triangle_uv.valid);
    for (const Vec2f &uv : triangle_uv.uv) {
        builder.add_scalar(uv.x());
        builder.add_scalar(uv.y());
    }
}

void add_surface_color_fingerprint(TextureMappingCacheFingerprintBuilder &builder,
                                   const SurfaceColorData                 &data)
{
    builder.add_scalar(uint8_t(data.source_kind()));

    switch (data.source_kind()) {
    case SurfaceColorSourceKind::None:
        break;
    case SurfaceColorSourceKind::RgbaFacets: {
        const RgbaFacetsData *rgba = data.rgba_facets();
        const uint8_t present = rgba != nullptr;
        builder.add_scalar(present);
        if (rgba == nullptr)
            break;
        builder.add_size(rgba->triangles_to_split.size());
        for (const SurfaceColorFacetMapping &mapping : rgba->triangles_to_split) {
            builder.add_scalar(mapping.triangle_idx);
            builder.add_scalar(mapping.bitstream_start_idx);
            builder.add_scalar(mapping.color_start_idx);
        }
        builder.add_size(rgba->bitstream.size());
        for (bool bit : rgba->bitstream)
            builder.add_scalar(uint8_t(bit));
        builder.add_pod_vector(rgba->colors_rgba);
        builder.add_string(rgba->metadata_json);
        break;
    }
    case SurfaceColorSourceKind::ImageTexture: {
        const ImageTextureData *texture = data.image_texture();
        const uint8_t present = texture != nullptr;
        builder.add_scalar(present);
        if (texture == nullptr)
            break;
        builder.add_scalar(texture->image.width);
        builder.add_scalar(texture->image.height);
        builder.add_scalar(uint8_t(texture->image.alpha_mode));
        builder.add_pod_vector(texture->image.pixels_rgba);
        builder.add_size(texture->triangle_uvs.size());
        for (const SurfaceTriangleUv &triangle_uv : texture->triangle_uvs)
            add_surface_triangle_uv(builder, triangle_uv);
        builder.add_scalar(uint8_t(texture->sampling.address_u));
        builder.add_scalar(uint8_t(texture->sampling.address_v));
        builder.add_scalar(uint8_t(texture->sampling.filter));
        builder.add_scalar(uint8_t(texture->sampling.uv_origin));
        builder.add_scalar(texture->uv_map_generator_version);
        break;
    }
    case SurfaceColorSourceKind::VertexColors: {
        const VertexColorData *colors = data.vertex_colors();
        const uint8_t present = colors != nullptr;
        builder.add_scalar(present);
        if (colors != nullptr)
            builder.add_pod_vector(colors->colors_rgba);
        break;
    }
    case SurfaceColorSourceKind::RawAtlas: {
        const RawAtlasInput *atlas = data.raw_atlas();
        const uint8_t present = atlas != nullptr;
        builder.add_scalar(present);
        if (atlas == nullptr)
            break;
        builder.add_scalar(atlas->width);
        builder.add_scalar(atlas->height);
        builder.add_scalar(atlas->channels);
        builder.add_pod_vector(atlas->bytes);
        builder.add_string_vector(atlas->channel_semantics);
        builder.add_pod_vector(atlas->top_surface_slots);
        builder.add_pod_vector(atlas->top_surface_depths);
        builder.add_size(atlas->triangle_uvs.size());
        for (const SurfaceTriangleUv &triangle_uv : atlas->triangle_uvs)
            add_surface_triangle_uv(builder, triangle_uv);
        builder.add_string(atlas->metadata_json);
        break;
    }
    }
}

bool print_object_uses_texture_mapping(const Print &print, const PrintObject &object)
{
    const ModelObject *model_object = object.model_object();
    // A projected binding remains a Mapping dependency even before regions
    // expose its runtime role. An empty binding is only editor state.
    if (model_object != nullptr && has_texture_mapping_projection(*model_object)) {
        if (const ConfigOption *binding = model_object->config.option(kTextureMappingObjectBindingKey)) {
            const auto *binding_string = dynamic_cast<const ConfigOptionString *>(binding);
            if (binding_string == nullptr || !binding_string->value.empty())
                return true;
        }
    }
    const TextureMappingManager &manager = print.texture_mapping_manager();
    for (const PrintRegion &region : object.all_regions()) {
        const PrintRegionConfig &config = region.config();
        const std::array<int, 3> runtime_ids {
            config.wall_filament.value,
            config.sparse_infill_filament.value,
            config.solid_infill_filament.value
        };
        if (std::any_of(runtime_ids.begin(), runtime_ids.end(),
                        [&manager](int runtime_id) {
                            if (runtime_id < 0)
                                return true;
                            if (runtime_id == 0)
                                return false;
                            const size_t id = size_t(runtime_id);
                            const TextureMappingIdContext &context = manager.layout().id_context;
                            return manager.zone_from_runtime_id(unsigned(runtime_id)) != nullptr ||
                                (id > context.num_physical && id - context.num_physical > context.mixed_virtual_count);
                        }))
            return true;
    }
    return false;
}

struct TextureMappingCacheFingerprint {
    std::string value;
    bool reusable { false };
};

TextureMappingCacheFingerprint texture_mapping_cache_fingerprint(const Print       &print,
                                              const PrintObject &object)
{
    const ModelObject &model_object = *object.model_object();
    TextureMappingCacheFingerprintBuilder builder;
    builder.add_string("C3D-ImageMap-sidewall-cache-v11");

    const TextureMappingManager &manager = print.texture_mapping_manager();
    std::optional<std::string> dependencies;
    try {
        if (const auto used_zone_ids = texture_mapping_used_zone_ids(object, manager))
            dependencies = manager.slicing_dependency_signature(*used_zone_ids);
    } catch (const CanceledException &) {
        throw;
    } catch (const std::bad_alloc &) {
        throw;
    } catch (...) {
        // A dependency that cannot be established must never authorize reuse.
    }
    // Preserve the legacy full-definition fallback for diagnostics/persistence,
    // but never accept a cache produced without a complete scoped dependency.
    builder.add_string(dependencies ? *dependencies : manager.serialize_definitions());
    builder.add_scalar(uint8_t(manager.document_state()));
    builder.add_scalar(uint8_t(manager.layout().state));
    builder.add_size(manager.layout().id_context.num_physical);
    builder.add_size(manager.layout().id_context.mixed_virtual_count);
    builder.add_size(manager.layout().texture_zone_count);
    builder.add_scalar(uint8_t(manager.layout().total_runtime_channels.has_value()));
    if (manager.layout().total_runtime_channels)
        builder.add_size(*manager.layout().total_runtime_channels);

    builder.add_scalar(print.config().texture_mapping_global_strength.value);
    builder.add_scalar(print.config().texture_mapping_max_outer_wall_width.value);
    builder.add_scalar(print.config().texture_mapping_min_outer_wall_width.value);
    for (const char *key : {"texture_mapping_max_outer_wall_width",
                            "texture_mapping_min_outer_wall_width", "texture_mapping_global_strength"}) {
        const ConfigOption *option = model_object.config.option(key);
        builder.add_scalar(uint8_t(option != nullptr));
        if (option != nullptr)
            builder.add_string(option->serialize());
    }
    builder.add_string_vector(print.config().filament_colour.values);
    builder.add_size(model_object.volumes.size());
    for (const ModelVolume *volume : model_object.volumes) {
        builder.add_scalar(uint8_t(volume != nullptr));
        if (volume == nullptr)
            continue;
        builder.add_scalar(int32_t(volume->type()));
        add_surface_color_fingerprint(builder, volume->surface_color_data);
    }
    return {builder.finish(), dependencies.has_value()};
}

} // namespace

static void to_json(json& j, const Points& p_s) {
    for (const Point& p : p_s)
    {
        j.push_back(p.x());
        j.push_back(p.y());
    }
}

static void to_json(json& j, const BoundingBox& bb) {
    j.push_back(bb.min.x());
    j.push_back(bb.min.y());
    j.push_back(bb.max.x());
    j.push_back(bb.max.y());
}

static void to_json(json& j, const ExPolygon& polygon) {
    json contour_json = json::array(), holes_json = json::array();

    //contour
    const Polygon& slice_contour =   polygon.contour;
    contour_json = slice_contour.points;
    j[JSON_POLYGON_CONTOUR] = std::move(contour_json);

    //holes
    const Polygons& slice_holes =   polygon.holes;
    for (const Polygon& hole_polyon : slice_holes)
    {
        json hole_json = json::array();
        hole_json =  hole_polyon.points;
        holes_json.push_back(std::move(hole_json));
    }
    j[JSON_POLYGON_HOLES] = std::move(holes_json);
}

static void to_json(json& j, const Surface& surf) {
    j[JSON_EXPOLYGON] = surf.expolygon;
    j[JSON_SURF_TYPE] = surf.surface_type;
    j[JSON_SURF_THICKNESS] = surf.thickness;
    j[JSON_SURF_THICKNESS_LAYER] = surf.thickness_layers;
    j[JSON_SURF_BRIDGE_ANGLE] = surf.bridge_angle;
    j[JSON_SURF_EXTRA_PERIMETERS] = surf.extra_perimeters;
}

static void to_json(json& j, const ArcSegment& arc_seg) {
    json start_point_json = json::array(), end_point_json = json::array(), center_point_json = json::array();
    j[JSON_IS_ARC] = arc_seg.is_arc;
    j[JSON_ARC_LENGTH] = arc_seg.length;
    j[JSON_ARC_ANGLE_RADIUS] = arc_seg.angle_radians;
    j[JSON_ARC_POLAY_START_THETA] = arc_seg.polar_start_theta;
    j[JSON_ARC_POLAY_END_THETA] = arc_seg.polar_end_theta;
    start_point_json.push_back(arc_seg.start_point.x());
    start_point_json.push_back(arc_seg.start_point.y());
    j[JSON_ARC_START_POINT] = std::move(start_point_json);
    end_point_json.push_back(arc_seg.end_point.x());
    end_point_json.push_back(arc_seg.end_point.y());
    j[JSON_ARC_END_POINT] = std::move(end_point_json);
    j[JSON_ARC_DIRECTION] = arc_seg.direction;
    j[JSON_ARC_RADIUS] = arc_seg.radius;
    center_point_json.push_back(arc_seg.center.x());
    center_point_json.push_back(arc_seg.center.y());
    j[JSON_ARC_CENTER] = std::move(center_point_json);
}


static void to_json(json& j, const Polyline& poly_line) {
    json points_json = json::array(), fittings_json = json::array();
    points_json = poly_line.points;

    j[JSON_POINTS] = std::move(points_json);
    for (const PathFittingData& path_fitting : poly_line.fitting_result)
    {
        json fitting_json;
        fitting_json[JSON_ARC_START_INDEX] = path_fitting.start_point_index;
        fitting_json[JSON_ARC_END_INDEX] = path_fitting.end_point_index;
        fitting_json[JSON_ARC_PATH_TYPE] = path_fitting.path_type;
        if (path_fitting.arc_data.is_arc)
            fitting_json[JSON_ARC_DATA] = path_fitting.arc_data;

        fittings_json.push_back(std::move(fitting_json));
    }
    j[JSON_ARC_FITTING] = fittings_json;
}

static void to_json(json& j, const ExtrusionPath& extrusion_path) {
    j[JSON_EXTRUSION_POLYLINE] = extrusion_path.polyline;
    j[JSON_EXTRUSION_OVERHANG_DEGREE] = extrusion_path.overhang_degree;
    j[JSON_EXTRUSION_CURVE_DEGREE] = extrusion_path.curve_degree;
    j[JSON_EXTRUSION_MM3_PER_MM] = extrusion_path.mm3_per_mm;
    j[JSON_EXTRUSION_WIDTH] = extrusion_path.width;
    j[JSON_EXTRUSION_HEIGHT] = extrusion_path.height;
    j[JSON_EXTRUSION_ROLE] = extrusion_path.role();
    j[JSON_EXTRUSION_CUSTOMIZE_FLAG] = static_cast<int>(extrusion_path.get_customize_flag());
    j[JSON_EXTRUSION_NO_EXTRUSION] = extrusion_path.is_force_no_extrusion();
    j[JSON_EXTRUSION_LOCKED_ZAG_SKELETON] = extrusion_path.is_locked_zag_skeleton();
}

static bool convert_extrusion_to_json(json& entity_json, json& entity_paths_json, const ExtrusionEntity* extrusion_entity) {
    std::string path_type;
    const ExtrusionPath* path = NULL;
    const ExtrusionMultiPath* multipath = NULL;
    const ExtrusionLoop* loop = NULL;
    const ExtrusionEntityCollection* collection = dynamic_cast<const ExtrusionEntityCollection*>(extrusion_entity);

    if (!collection)
        path = dynamic_cast<const ExtrusionPath*>(extrusion_entity);

    if (!collection && !path)
        multipath = dynamic_cast<const ExtrusionMultiPath*>(extrusion_entity);

    if (!collection && !path && !multipath)
        loop = dynamic_cast<const ExtrusionLoop*>(extrusion_entity);

    path_type = path?JSON_EXTRUSION_TYPE_PATH:(multipath?JSON_EXTRUSION_TYPE_MULTIPATH:(loop?JSON_EXTRUSION_TYPE_LOOP:JSON_EXTRUSION_TYPE_COLLECTION));
    if (path_type.empty()) {
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(":invalid extrusion path type Found");
        return false;
    }

    entity_json[JSON_EXTRUSION_ENTITY_TYPE] = path_type;

    if (path) {
        json entity_path_json = *path;
        entity_paths_json.push_back(std::move(entity_path_json));
    }
    else if (multipath) {
        for (const ExtrusionPath& extrusion_path : multipath->paths)
        {
            json entity_path_json = extrusion_path;
            entity_paths_json.push_back(std::move(entity_path_json));
        }
    }
    else if (loop) {
        entity_json[JSON_EXTRUSION_LOOP_ROLE] = loop->loop_role();
        for (const ExtrusionPath& extrusion_path : loop->paths)
        {
            json entity_path_json = extrusion_path;
            entity_paths_json.push_back(std::move(entity_path_json));
        }
    }
    else {
        //recursive collections
        entity_json[JSON_EXTRUSION_NO_SORT] = collection->no_sort;
        entity_json[JSON_EXTRUSION_TEXTURE_MAPPING_TOOL] =
            collection->texture_mapping_extruder_override;
        for (const ExtrusionEntity* recursive_extrusion_entity : collection->entities) {
            json recursive_entity_json, recursive_entity_paths_json = json::array();
            bool ret = convert_extrusion_to_json(recursive_entity_json, recursive_entity_paths_json, recursive_extrusion_entity);
            if (!ret) {
                continue;
            }
            entity_paths_json.push_back(std::move(recursive_entity_json));
        }
    }

    if (collection)
        entity_json[JSON_EXTRUSION_ENTITIES] = std::move(entity_paths_json);
    else
        entity_json[JSON_EXTRUSION_PATHS] = std::move(entity_paths_json);
    return true;
}

static void to_json(json& j, const LayerRegion& layer_region) {
    json unsupported_bridge_edges_json = json::array(), slices_surfaces_json = json::array(), raw_slices_json = json::array(), unmodulated_raw_slices_json = json::array(), thin_fills_json, thin_fill_entities_json = json::array();
    json fill_expolygons_json = json::array(), fill_no_overlap_expolygons_json = json::array(), fill_surfaces_json = json::array(), perimeters_json, perimeter_entities_json = json::array(), fills_json, fill_entities_json = json::array();

    j[JSON_LAYER_REGION_CONFIG_HASH] = layer_region.region().identity_hash();
    //slices
    for (const Surface& slice_surface : layer_region.slices.surfaces) {
        json surface_json = slice_surface;
        slices_surfaces_json.push_back(std::move(surface_json));
    }
    j.push_back({JSON_LAYER_REGION_SLICES, std::move(slices_surfaces_json)});

    //raw_slices
    for (const ExPolygon& raw_slice_explogyon : layer_region.raw_slices) {
        json raw_polygon_json = raw_slice_explogyon;

        raw_slices_json.push_back(std::move(raw_polygon_json));
    }
    j.push_back({JSON_LAYER_REGION_RAW_SLICES, std::move(raw_slices_json)});

    // Stable source and state for idempotent V2 wall modulation after cache load.
    for (const ExPolygon &unmodulated_slice : layer_region.unmodulated_raw_slices) {
        json unmodulated_polygon_json = unmodulated_slice;
        unmodulated_raw_slices_json.push_back(std::move(unmodulated_polygon_json));
    }
    j.push_back({JSON_LAYER_REGION_UNMODULATED_RAW_SLICES, std::move(unmodulated_raw_slices_json)});
    j[JSON_LAYER_REGION_PERIMETER_PATH_MODULATION_V2_APPLIED] =
        layer_region.perimeter_path_modulation_v2_applied;
    j[JSON_LAYER_REGION_NATIVE_SLICES_REPAIRED] = layer_region.native_slices_repaired;

    //thin fills
    thin_fills_json[JSON_EXTRUSION_NO_SORT] = layer_region.thin_fills.no_sort;
    thin_fills_json[JSON_EXTRUSION_TEXTURE_MAPPING_TOOL] =
        layer_region.thin_fills.texture_mapping_extruder_override;
    thin_fills_json[JSON_EXTRUSION_ENTITY_TYPE] = JSON_EXTRUSION_TYPE_COLLECTION;
    for (const ExtrusionEntity* extrusion_entity : layer_region.thin_fills.entities) {
        json thinfills_entity_json, thinfill_entity_paths_json = json::array();
        bool ret = convert_extrusion_to_json(thinfills_entity_json, thinfill_entity_paths_json, extrusion_entity);
        if (!ret) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(":error found at print_z %1%") % layer_region.layer()->print_z;
            continue;
        }

        thin_fill_entities_json.push_back(std::move(thinfills_entity_json));
    }
    thin_fills_json[JSON_EXTRUSION_ENTITIES] = std::move(thin_fill_entities_json);
    j.push_back({JSON_LAYER_REGION_THIN_FILLS, std::move(thin_fills_json)});

    //fill_expolygons
    for (const ExPolygon& fill_expolygon : layer_region.fill_expolygons) {
        json fill_expolygon_json = fill_expolygon;

        fill_expolygons_json.push_back(std::move(fill_expolygon_json));
    }
    j.push_back({JSON_LAYER_REGION_FILL_EXPOLYGONS, std::move(fill_expolygons_json)});

    //fill_surfaces
    for (const Surface& fill_surface : layer_region.fill_surfaces.surfaces) {
        json surface_json = fill_surface;
        fill_surfaces_json.push_back(std::move(surface_json));
    }
    j.push_back({JSON_LAYER_REGION_FILL_SURFACES, std::move(fill_surfaces_json)});

    //fill_no_overlap_expolygons
    for (const ExPolygon& fill_no_overlap_expolygon : layer_region.fill_no_overlap_expolygons) {
        json fill_no_overlap_expolygon_json = fill_no_overlap_expolygon;

        fill_no_overlap_expolygons_json.push_back(std::move(fill_no_overlap_expolygon_json));
    }
    j.push_back({JSON_LAYER_REGION_FILL_NO_OVERLAP, std::move(fill_no_overlap_expolygons_json)});

    //unsupported_bridge_edges
    for (const Polyline& poly_line : layer_region.unsupported_bridge_edges)
    {
        json polyline_json = poly_line;

        unsupported_bridge_edges_json.push_back(std::move(polyline_json));
    }
    j.push_back({JSON_LAYER_REGION_UNSUPPORTED_BRIDGE_EDGES, std::move(unsupported_bridge_edges_json)});

    //perimeters
    perimeters_json[JSON_EXTRUSION_NO_SORT] = layer_region.perimeters.no_sort;
    perimeters_json[JSON_EXTRUSION_TEXTURE_MAPPING_TOOL] =
        layer_region.perimeters.texture_mapping_extruder_override;
    perimeters_json[JSON_EXTRUSION_ENTITY_TYPE] = JSON_EXTRUSION_TYPE_COLLECTION;
    for (const ExtrusionEntity* extrusion_entity : layer_region.perimeters.entities) {
        json perimeters_entity_json, perimeters_entity_paths_json = json::array();
        bool ret = convert_extrusion_to_json(perimeters_entity_json, perimeters_entity_paths_json, extrusion_entity);
        if (!ret)
            continue;

        perimeter_entities_json.push_back(std::move(perimeters_entity_json));
    }
    perimeters_json[JSON_EXTRUSION_ENTITIES] = std::move(perimeter_entities_json);
    j.push_back({JSON_LAYER_REGION_PERIMETERS, std::move(perimeters_json)});

    //fills
    fills_json[JSON_EXTRUSION_NO_SORT] = layer_region.fills.no_sort;
    fills_json[JSON_EXTRUSION_TEXTURE_MAPPING_TOOL] =
        layer_region.fills.texture_mapping_extruder_override;
    fills_json[JSON_EXTRUSION_ENTITY_TYPE] = JSON_EXTRUSION_TYPE_COLLECTION;
    for (const ExtrusionEntity* extrusion_entity : layer_region.fills.entities) {
        json fill_entity_json, fill_entity_paths_json = json::array();
        bool ret = convert_extrusion_to_json(fill_entity_json, fill_entity_paths_json, extrusion_entity);
        if (!ret)
            continue;

        fill_entities_json.push_back(std::move(fill_entity_json));
    }
    fills_json[JSON_EXTRUSION_ENTITIES] = std::move(fill_entities_json);
    j.push_back({JSON_LAYER_REGION_FILLS, std::move(fills_json)});

    return;
}

static void to_json(json& j, const groupedVolumeSlices& first_layer_group) {
    json volumes_json = json::array(), slices_json = json::array();
    j[JSON_FIRSTLAYER_GROUP_ID] = first_layer_group.groupId;

    for (const ObjectID& obj_id : first_layer_group.volume_ids)
    {
        volumes_json.push_back(obj_id.id);
    }
    j[JSON_FIRSTLAYER_GROUP_VOLUME_IDS] = std::move(volumes_json);

    for (const ExPolygon& slice_expolygon : first_layer_group.slices) {
        json slice_expolygon_json = slice_expolygon;

        slices_json.push_back(std::move(slice_expolygon_json));
    }
    j[JSON_FIRSTLAYER_GROUP_SLICES] = std::move(slices_json);
}

//load apis from json
static void from_json(const json& j, Points& p_s) {
    int array_size = j.size();
    for (int index = 0; index < array_size/2; index++)
    {
        coord_t x = j[2*index], y = j[2*index+1];
        Point p(x, y);
        p_s.push_back(std::move(p));
    }
    return;
}

static void from_json(const json& j, BoundingBox& bbox) {
    bbox.min[0] = j[0];
    bbox.min[1] = j[1];
    bbox.max[0] = j[2];
    bbox.max[1] = j[3];
    bbox.defined = true;

    return;
}

static void from_json(const json& j, ExPolygon& polygon) {
    polygon.contour.points = j[JSON_POLYGON_CONTOUR];

    int holes_count = j[JSON_POLYGON_HOLES].size();
    for (int holes_index = 0; holes_index < holes_count; holes_index++)
    {
        Polygon poly;

        poly.points = j[JSON_POLYGON_HOLES][holes_index];
        polygon.holes.push_back(std::move(poly));
    }
    return;
}

static void from_json(const json& j, Surface& surf) {
    surf.expolygon = j[JSON_EXPOLYGON];
    surf.surface_type = j[JSON_SURF_TYPE];
    surf.thickness = j[JSON_SURF_THICKNESS];
    surf.thickness_layers = j[JSON_SURF_THICKNESS_LAYER];
    surf.bridge_angle = j[JSON_SURF_BRIDGE_ANGLE];
    surf.extra_perimeters = j[JSON_SURF_EXTRA_PERIMETERS];

    return;
}

static void from_json(const json& j, ArcSegment& arc_seg) {
    arc_seg.is_arc = j[JSON_IS_ARC];
    arc_seg.length = j[JSON_ARC_LENGTH];
    arc_seg.angle_radians = j[JSON_ARC_ANGLE_RADIUS];
    arc_seg.polar_start_theta = j[JSON_ARC_POLAY_START_THETA];
    arc_seg.polar_end_theta = j[JSON_ARC_POLAY_END_THETA];
    arc_seg.start_point.x() = j[JSON_ARC_START_POINT][0];
    arc_seg.start_point.y() = j[JSON_ARC_START_POINT][1];
    arc_seg.end_point.x() = j[JSON_ARC_END_POINT][0];
    arc_seg.end_point.y() = j[JSON_ARC_END_POINT][1];
    arc_seg.direction = j[JSON_ARC_DIRECTION];
    arc_seg.radius    = j[JSON_ARC_RADIUS];
    arc_seg.center.x() = j[JSON_ARC_CENTER][0];
    arc_seg.center.y() = j[JSON_ARC_CENTER][1];

    return;
}


static void from_json(const json& j, Polyline& poly_line) {
    poly_line.points = j[JSON_POINTS];

    int arc_fitting_count = j[JSON_ARC_FITTING].size();
    for (int arc_fitting_index = 0; arc_fitting_index < arc_fitting_count; arc_fitting_index++)
    {
        const json& fitting_json = j[JSON_ARC_FITTING][arc_fitting_index];
        PathFittingData path_fitting;
        path_fitting.start_point_index = fitting_json[JSON_ARC_START_INDEX];
        path_fitting.end_point_index = fitting_json[JSON_ARC_END_INDEX];
        path_fitting.path_type = fitting_json[JSON_ARC_PATH_TYPE];

        if (fitting_json.contains(JSON_ARC_DATA)) {
            path_fitting.arc_data = fitting_json[JSON_ARC_DATA];
        }

        poly_line.fitting_result.push_back(std::move(path_fitting));
    }
    return;
}

static void from_json(const json& j, ExtrusionPath& extrusion_path) {
    extrusion_path.polyline               =    j[JSON_EXTRUSION_POLYLINE];
    extrusion_path.overhang_degree        =    j[JSON_EXTRUSION_OVERHANG_DEGREE];
    extrusion_path.curve_degree           =    j[JSON_EXTRUSION_CURVE_DEGREE];
    extrusion_path.mm3_per_mm             =    j[JSON_EXTRUSION_MM3_PER_MM];
    extrusion_path.width                  =    j[JSON_EXTRUSION_WIDTH];
    extrusion_path.height                 =    j[JSON_EXTRUSION_HEIGHT];
    extrusion_path.set_extrusion_role(j[JSON_EXTRUSION_ROLE]);
    extrusion_path.set_customize_flag(static_cast<CustomizeFlag>(
        j.value(JSON_EXTRUSION_CUSTOMIZE_FLAG, static_cast<int>(CustomizeFlag::cfNone))));
    extrusion_path.set_force_no_extrusion(j[JSON_EXTRUSION_NO_EXTRUSION]);
    if (j.contains(JSON_EXTRUSION_LOCKED_ZAG_SKELETON))
        extrusion_path.set_locked_zag_skeleton(j[JSON_EXTRUSION_LOCKED_ZAG_SKELETON]);
}

static bool convert_extrusion_from_json(const json& entity_json, ExtrusionEntityCollection& entity_collection) {
    std::string path_type = entity_json[JSON_EXTRUSION_ENTITY_TYPE];
    bool ret = false;

    if (path_type == JSON_EXTRUSION_TYPE_PATH) {
        ExtrusionPath* path = new ExtrusionPath();
        if (!path) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(": oom when new ExtrusionPath");
            return false;
        }
        *path = entity_json[JSON_EXTRUSION_PATHS][0];
        entity_collection.entities.push_back(path);
    }
    else if (path_type == JSON_EXTRUSION_TYPE_MULTIPATH) {
        ExtrusionMultiPath* multipath = new ExtrusionMultiPath();
        if (!multipath) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(": oom when new ExtrusionMultiPath");
            return false;
        }
        int paths_count = entity_json[JSON_EXTRUSION_PATHS].size();
        for (int path_index = 0; path_index < paths_count; path_index++)
        {
            ExtrusionPath path;
            path = entity_json[JSON_EXTRUSION_PATHS][path_index];
            multipath->paths.push_back(std::move(path));
        }
        entity_collection.entities.push_back(multipath);
    }
    else if (path_type == JSON_EXTRUSION_TYPE_LOOP) {
        ExtrusionLoop* loop = new ExtrusionLoop();
        if (!loop) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(": oom when new ExtrusionLoop");
            return false;
        }
        loop->set_loop_role(entity_json[JSON_EXTRUSION_LOOP_ROLE]);
        int paths_count = entity_json[JSON_EXTRUSION_PATHS].size();
        for (int path_index = 0; path_index < paths_count; path_index++)
        {
            ExtrusionPath path;
            path = entity_json[JSON_EXTRUSION_PATHS][path_index];
            loop->paths.push_back(std::move(path));
        }
        entity_collection.entities.push_back(loop);
    }
    else if (path_type == JSON_EXTRUSION_TYPE_COLLECTION) {
        ExtrusionEntityCollection* collection = new ExtrusionEntityCollection();
        if (!collection) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(": oom when new ExtrusionEntityCollection");
            return false;
        }
        collection->no_sort = entity_json[JSON_EXTRUSION_NO_SORT];
        if (entity_json.contains(JSON_EXTRUSION_TEXTURE_MAPPING_TOOL))
            collection->texture_mapping_extruder_override =
                entity_json[JSON_EXTRUSION_TEXTURE_MAPPING_TOOL].get<int>();
        int entities_count = entity_json[JSON_EXTRUSION_ENTITIES].size();
        for (int entity_index = 0; entity_index < entities_count; entity_index++)
        {
            const json& entity_item_json = entity_json[JSON_EXTRUSION_ENTITIES][entity_index];
            ret = convert_extrusion_from_json(entity_item_json, *collection);
            if (!ret) {
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(": convert_extrusion_from_json failed");
                return false;
            }
        }
        entity_collection.entities.push_back(collection);
    }
    else {
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(": unknown path type %1%")%path_type;
        return false;
    }

    return true;
}

static void convert_layer_region_from_json(const json& j, LayerRegion& layer_region) {
    //slices
    int slices_count = j[JSON_LAYER_REGION_SLICES].size();
    for (int slices_index = 0; slices_index < slices_count; slices_index++)
    {
        Surface surface;

        surface = j[JSON_LAYER_REGION_SLICES][slices_index];
        layer_region.slices.surfaces.push_back(std::move(surface));
    }

    //raw_slices
    int raw_slices_count = j[JSON_LAYER_REGION_RAW_SLICES].size();
    for (int raw_slices_index = 0; raw_slices_index < raw_slices_count; raw_slices_index++)
    {
        ExPolygon polygon;

        polygon = j[JSON_LAYER_REGION_RAW_SLICES][raw_slices_index];
        layer_region.raw_slices.push_back(std::move(polygon));
    }

    // Stable source and state for idempotent V2 wall modulation after cache load.
    int unmodulated_raw_slices_count = j[JSON_LAYER_REGION_UNMODULATED_RAW_SLICES].size();
    for (int unmodulated_index = 0; unmodulated_index < unmodulated_raw_slices_count; ++unmodulated_index)
    {
        ExPolygon polygon;
        polygon = j[JSON_LAYER_REGION_UNMODULATED_RAW_SLICES][unmodulated_index];
        layer_region.unmodulated_raw_slices.push_back(std::move(polygon));
    }
    layer_region.perimeter_path_modulation_v2_applied =
        j[JSON_LAYER_REGION_PERIMETER_PATH_MODULATION_V2_APPLIED].get<bool>();
    layer_region.native_slices_repaired = j.value(JSON_LAYER_REGION_NATIVE_SLICES_REPAIRED, false);

    //thin fills
    layer_region.thin_fills.no_sort = j[JSON_LAYER_REGION_THIN_FILLS][JSON_EXTRUSION_NO_SORT];
    if (j[JSON_LAYER_REGION_THIN_FILLS].contains(JSON_EXTRUSION_TEXTURE_MAPPING_TOOL))
        layer_region.thin_fills.texture_mapping_extruder_override =
            j[JSON_LAYER_REGION_THIN_FILLS][JSON_EXTRUSION_TEXTURE_MAPPING_TOOL].get<int>();
    int thinfills_entities_count = j[JSON_LAYER_REGION_THIN_FILLS][JSON_EXTRUSION_ENTITIES].size();
    for (int thinfills_entities_index = 0; thinfills_entities_index < thinfills_entities_count; thinfills_entities_index++)
    {
        const json& extrusion_entity_json =  j[JSON_LAYER_REGION_THIN_FILLS][JSON_EXTRUSION_ENTITIES][thinfills_entities_index];
        bool ret = convert_extrusion_from_json(extrusion_entity_json, layer_region.thin_fills);
        if (!ret) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(":error parsing thin_fills found at layer %1%, print_z %2%") %layer_region.layer()->id() %layer_region.layer()->print_z;
            char error_buf[1024];
            ::sprintf(error_buf, "Error while parsing thin_fills at layer %zd, print_z %f", layer_region.layer()->id(), layer_region.layer()->print_z);
            throw Slic3r::FileIOError(error_buf);
        }
    }

    //fill_expolygons
    int fill_expolygons_count = j[JSON_LAYER_REGION_FILL_EXPOLYGONS].size();
    for (int fill_expolygons_index = 0; fill_expolygons_index < fill_expolygons_count; fill_expolygons_index++)
    {
        ExPolygon polygon;

        polygon = j[JSON_LAYER_REGION_FILL_EXPOLYGONS][fill_expolygons_index];
        layer_region.fill_expolygons.push_back(std::move(polygon));
    }

    //fill_surfaces
    int fill_surfaces_count = j[JSON_LAYER_REGION_FILL_SURFACES].size();
    for (int fill_surfaces_index = 0; fill_surfaces_index < fill_surfaces_count; fill_surfaces_index++)
    {
        Surface surface;

        surface = j[JSON_LAYER_REGION_FILL_SURFACES][fill_surfaces_index];
        layer_region.fill_surfaces.surfaces.push_back(std::move(surface));
    }

    //fill_no_overlap_expolygons
    int fill_no_overlap_expolygons_count = j[JSON_LAYER_REGION_FILL_NO_OVERLAP].size();
    for (int fill_no_overlap_expolygons_index = 0; fill_no_overlap_expolygons_index < fill_no_overlap_expolygons_count; fill_no_overlap_expolygons_index++)
    {
        ExPolygon polygon;

        polygon = j[JSON_LAYER_REGION_FILL_NO_OVERLAP][fill_no_overlap_expolygons_index];
        layer_region.fill_no_overlap_expolygons.push_back(std::move(polygon));
    }

    //unsupported_bridge_edges
    int unsupported_bridge_edges_count = j[JSON_LAYER_REGION_UNSUPPORTED_BRIDGE_EDGES].size();
    for (int unsupported_bridge_edges_index = 0; unsupported_bridge_edges_index < unsupported_bridge_edges_count; unsupported_bridge_edges_index++)
    {
        Polyline polyline;

        polyline = j[JSON_LAYER_REGION_UNSUPPORTED_BRIDGE_EDGES][unsupported_bridge_edges_index];
        layer_region.unsupported_bridge_edges.push_back(std::move(polyline));
    }

    //perimeters
    layer_region.perimeters.no_sort = j[JSON_LAYER_REGION_PERIMETERS][JSON_EXTRUSION_NO_SORT];
    if (j[JSON_LAYER_REGION_PERIMETERS].contains(JSON_EXTRUSION_TEXTURE_MAPPING_TOOL))
        layer_region.perimeters.texture_mapping_extruder_override =
            j[JSON_LAYER_REGION_PERIMETERS][JSON_EXTRUSION_TEXTURE_MAPPING_TOOL].get<int>();
    int perimeters_entities_count = j[JSON_LAYER_REGION_PERIMETERS][JSON_EXTRUSION_ENTITIES].size();
    for (int perimeters_entities_index = 0; perimeters_entities_index < perimeters_entities_count; perimeters_entities_index++)
    {
        const json& extrusion_entity_json =  j[JSON_LAYER_REGION_PERIMETERS][JSON_EXTRUSION_ENTITIES][perimeters_entities_index];
        bool ret = convert_extrusion_from_json(extrusion_entity_json, layer_region.perimeters);
        if (!ret) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(": error parsing perimeters found at layer %1%, print_z %2%") %layer_region.layer()->id() %layer_region.layer()->print_z;
            char error_buf[1024];
            ::sprintf(error_buf, "Error while parsing perimeters at layer %zd, print_z %f", layer_region.layer()->id(), layer_region.layer()->print_z);
            throw Slic3r::FileIOError(error_buf);
        }
    }

    //fills
    layer_region.fills.no_sort = j[JSON_LAYER_REGION_FILLS][JSON_EXTRUSION_NO_SORT];
    if (j[JSON_LAYER_REGION_FILLS].contains(JSON_EXTRUSION_TEXTURE_MAPPING_TOOL))
        layer_region.fills.texture_mapping_extruder_override =
            j[JSON_LAYER_REGION_FILLS][JSON_EXTRUSION_TEXTURE_MAPPING_TOOL].get<int>();
    int fills_entities_count = j[JSON_LAYER_REGION_FILLS][JSON_EXTRUSION_ENTITIES].size();
    for (int fills_entities_index = 0; fills_entities_index < fills_entities_count; fills_entities_index++)
    {
        const json& extrusion_entity_json =  j[JSON_LAYER_REGION_FILLS][JSON_EXTRUSION_ENTITIES][fills_entities_index];
        bool ret = convert_extrusion_from_json(extrusion_entity_json, layer_region.fills);
        if (!ret) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(": error parsing fills found at layer %1%, print_z %2%") %layer_region.layer()->id() %layer_region.layer()->print_z;
            char error_buf[1024];
            ::sprintf(error_buf, "Error while parsing fills at layer %zd, print_z %f", layer_region.layer()->id(), layer_region.layer()->print_z);
            throw Slic3r::FileIOError(error_buf);
        }
    }

    return;
}


void extract_layer(const json& layer_json, Layer& layer) {
    //slice_polygons
    int slice_polygons_count = layer_json[JSON_LAYER_SLICED_POLYGONS].size();
    for (int polygon_index = 0; polygon_index < slice_polygons_count; polygon_index++)
    {
        ExPolygon polygon;

        polygon = layer_json[JSON_LAYER_SLICED_POLYGONS][polygon_index];
        layer.lslices.push_back(std::move(polygon));
    }

    //slice_bboxes
    int sliced_bboxes_count = layer_json[JSON_LAYER_SLLICED_BBOXES].size();
    for (int bbox_index = 0; bbox_index < sliced_bboxes_count; bbox_index++)
    {
        BoundingBox bbox;

        bbox = layer_json[JSON_LAYER_SLLICED_BBOXES][bbox_index];
        layer.lslices_bboxes.push_back(std::move(bbox));
    }

    //overhang_polygons
    int overhang_polygons_count = layer_json[JSON_LAYER_OVERHANG_POLYGONS].size();
    for (int polygon_index = 0; polygon_index < overhang_polygons_count; polygon_index++)
    {
        ExPolygon polygon;

        polygon = layer_json[JSON_LAYER_OVERHANG_POLYGONS][polygon_index];
        layer.loverhangs.push_back(std::move(polygon));
    }

    //overhang_box
    layer.loverhangs_bbox = layer_json[JSON_LAYER_OVERHANG_BBOX];

    //layer_regions
    int layer_region_count = layer.region_count();
    for (int layer_region_index = 0; layer_region_index < layer_region_count; layer_region_index++)
    {
        LayerRegion* layer_region = layer.get_region(layer_region_index);
        const json& layer_region_json = layer_json[JSON_LAYER_REGIONS][layer_region_index];
        convert_layer_region_from_json(layer_region_json, *layer_region);

        //LayerRegion layer_region = layer_json[JSON_LAYER_REGIONS][layer_region_index];
    }

    return;
}

// Cache source tags are optional qualification data. Invalid, future or
// incorrectly typed fields must never manufacture permission for existing
// geometry, and must not prevent the same paths from printing normally.
static int support_cache_small_integer(const json& entity, const char* key)
{
    const auto field = entity.find(key);
    if (field == entity.end() || !field->is_number_integer())
        return -1;
    if (field->is_number_unsigned()) {
        const auto value = field->get<json::number_unsigned_t>();
        return value <= static_cast<json::number_unsigned_t>(SupportFlushPathSource::TreeRepair) ? int(value) : -1;
    }
    const auto value = field->get<json::number_integer_t>();
    return value >= 0 && value <= static_cast<json::number_integer_t>(SupportFlushPathSource::TreeRepair) ? int(value) : -1;
}

static SupportFlushPathSource support_source_from_cache(const json& entity)
{
    const int schema = support_cache_small_integer(entity, "support_flush_source_schema");
    const int source = support_cache_small_integer(entity, "support_flush_source");
    if ((schema != 1 && schema != 2) ||
        (schema == 1 && source > int(SupportFlushPathSource::Mixed)))
        return SupportFlushPathSource::Unknown;
    // Persisted source values are a whitelist, not a range ending at whichever
    // enum happened to be last when the original cache reader was written.
    switch (source) {
    case int(SupportFlushPathSource::Unknown):
    case int(SupportFlushPathSource::BodyInfill):
    case int(SupportFlushPathSource::BodyShell):
    case int(SupportFlushPathSource::TopContact):
    case int(SupportFlushPathSource::BottomContact):
    case int(SupportFlushPathSource::Interface):
    case int(SupportFlushPathSource::InterfaceAsBase):
    case int(SupportFlushPathSource::BaseInterface):
    case int(SupportFlushPathSource::Raft):
    case int(SupportFlushPathSource::FirstLayerFlange):
    case int(SupportFlushPathSource::TreeBranch):
    case int(SupportFlushPathSource::OrganicContour):
    case int(SupportFlushPathSource::Transition):
    case int(SupportFlushPathSource::Ironing):
    case int(SupportFlushPathSource::Mixed):
    case int(SupportFlushPathSource::TreeBodyInfill):
    case int(SupportFlushPathSource::TreeBranchShell):
    case int(SupportFlushPathSource::TreeRepair):
        return SupportFlushPathSource(source);
    default:
        return SupportFlushPathSource::Unknown;
    }
}

void extract_support_layer(const json& support_layer_json, SupportLayer& support_layer) {
    // Schema 2 stores provenance only. Base domains, entity pointers, source
    // generations and execution proofs remain generation-local. Even a cache
    // claiming to contain proof cannot resurrect it: missing metadata gives zero
    // tree credit, or toggling the tree policy regenerates the object's support.
    support_layer.tree_receiver_metadata.reset();
    support_layer.ordinary_receiver_metadata.reset();
    support_layer.organic_receiver_metadata.reset();
    extract_layer(support_layer_json, support_layer);

    support_layer.support_type = support_layer_json[JSON_SUPPORT_LAYER_TYPE];
    //support_islands
    int islands_count = support_layer_json[JSON_SUPPORT_LAYER_ISLANDS].size();
    for (int islands_index = 0; islands_index < islands_count; islands_index++)
    {
        ExPolygon polygon;

        polygon = support_layer_json[JSON_SUPPORT_LAYER_ISLANDS][islands_index];
        support_layer.support_islands.push_back(std::move(polygon));
    }

    //support_fills
    support_layer.support_fills.no_sort = support_layer_json[JSON_SUPPORT_LAYER_FILLS][JSON_EXTRUSION_NO_SORT];
    int support_fills_entities_count = support_layer_json[JSON_SUPPORT_LAYER_FILLS][JSON_EXTRUSION_ENTITIES].size();
    std::vector<SupportFlushPathSource> cached_sources;
    cached_sources.reserve(support_layer.support_fills.size() + support_fills_entities_count);
    for (size_t index = 0; index < support_layer.support_fills.size(); ++index)
        cached_sources.push_back(support_layer.support_fills.support_flush_source(index));
    for (int support_fills_entities_index = 0; support_fills_entities_index < support_fills_entities_count; support_fills_entities_index++)
    {
        const json& extrusion_entity_json =  support_layer_json[JSON_SUPPORT_LAYER_FILLS][JSON_EXTRUSION_ENTITIES][support_fills_entities_index];
        const size_t first_entity = support_layer.support_fills.entities.size();
        bool ret = convert_extrusion_from_json(extrusion_entity_json, support_layer.support_fills);
        if (!ret) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(": error parsing fills found at support_layer %1%, print_z %2%")%support_layer.id() %support_layer.print_z;
            char error_buf[1024];
            ::sprintf(error_buf, "Error while parsing fills at support_layer %zd, print_z %f", support_layer.id(), support_layer.print_z);
            throw Slic3r::FileIOError(error_buf);
        }
        cached_sources.insert(cached_sources.end(), support_layer.support_fills.size() - first_entity,
                              support_source_from_cache(extrusion_entity_json));
    }
    // Conversion appends raw entities. Setting each tag during that growth
    // would resize the sidecar and erase previously restored tags. Bind only
    // after the final child vector has its stable length, including Unknown.
    for (size_t index = 0; index < cached_sources.size(); ++index)
        support_layer.support_fills.set_support_flush_source(index, index + 1, cached_sources[index]);

    return;
}

static void from_json(const json& j, groupedVolumeSlices& firstlayer_group)
{
    firstlayer_group.groupId               =   j[JSON_FIRSTLAYER_GROUP_ID];

    int volume_count = j[JSON_FIRSTLAYER_GROUP_VOLUME_IDS].size();
    for (int volume_index = 0; volume_index < volume_count; volume_index++)
    {
        ObjectID obj_id;

        obj_id.id = j[JSON_FIRSTLAYER_GROUP_VOLUME_IDS][volume_index];
        firstlayer_group.volume_ids.push_back(std::move(obj_id));
    }

    int slices_count = j[JSON_FIRSTLAYER_GROUP_SLICES].size();
    for (int slice_index = 0; slice_index < slices_count; slice_index++)
    {
        ExPolygon polygon;

        polygon = j[JSON_FIRSTLAYER_GROUP_SLICES][slice_index];
        firstlayer_group.slices.push_back(std::move(polygon));
    }
}

int Print::export_cached_data(const std::string& directory, bool with_space)
{
    int ret = 0;
    boost::filesystem::path directory_path(directory);

    auto convert_layer_to_json = [](json& layer_json, const Layer* layer) {
        json slice_polygons_json = json::array(), slice_bboxs_json = json::array(), overhang_polygons_json = json::array(), layer_regions_json = json::array();
        layer_json[JSON_LAYER_PRINT_Z] = layer->print_z;
        layer_json[JSON_LAYER_HEIGHT] = layer->height;
        layer_json[JSON_LAYER_OUTER_PERIMETER_WIDTH] = layer->outer_perimeter_width();
        layer_json[JSON_LAYER_SLICE_Z] = layer->slice_z;
        layer_json[JSON_LAYER_ID] = layer->id();
        //layer_json["slicing_errors"] = layer->slicing_errors;

        //sliced_polygons
        for (const ExPolygon& slice_polygon : layer->lslices) {
            json slice_polygon_json = slice_polygon;
            slice_polygons_json.push_back(std::move(slice_polygon_json));
        }
        layer_json[JSON_LAYER_SLICED_POLYGONS] = std::move(slice_polygons_json);

        //sliced_bbox
        for (const BoundingBox& slice_bbox : layer->lslices_bboxes) {
            json bbox_json = json::array();

            bbox_json = slice_bbox;
            slice_bboxs_json.push_back(std::move(bbox_json));
        }
        layer_json[JSON_LAYER_SLLICED_BBOXES] = std::move(slice_bboxs_json);

        //overhang_polygons
        for (const ExPolygon& overhang_polygon : layer->loverhangs) {
            json overhang_polygon_json = overhang_polygon;
            overhang_polygons_json.push_back(std::move(overhang_polygon_json));
        }
        layer_json[JSON_LAYER_OVERHANG_POLYGONS] = std::move(overhang_polygons_json);

        //overhang_box
        layer_json[JSON_LAYER_OVERHANG_BBOX] = layer->loverhangs_bbox;

        for (const LayerRegion *layer_region : layer->regions()) {
            json region_json = *layer_region;

            layer_regions_json.push_back(std::move(region_json));
        }
        layer_json[JSON_LAYER_REGIONS] = std::move(layer_regions_json);

        return;
    };

    //firstly clear this directory
    if (fs::exists(directory_path)) {
        fs::remove_all(directory_path);
    }
    try {
        if (!fs::create_directory(directory_path)) {
            BOOST_LOG_TRIVIAL(error) << boost::format("create directory %1% failed")%directory;
            return CLI_EXPORT_CACHE_DIRECTORY_CREATE_FAILED;
        }
    }
    catch (...)
    {
        BOOST_LOG_TRIVIAL(error) << boost::format("create directory %1% failed")%directory;
        return CLI_EXPORT_CACHE_DIRECTORY_CREATE_FAILED;
    }

    int count = 0;
    std::vector<std::string> filename_vector;
    std::vector<json> json_vector;
    for (PrintObject *obj : m_objects) {
        const ModelObject* model_obj = obj->model_object();
        if (obj->get_shared_object()) {
            BOOST_LOG_TRIVIAL(info) << boost::format("shared object %1%, skip directly")%model_obj->name;
            continue;
        }

        const PrintInstance &print_instance = obj->instances()[0];
        const ModelInstance *model_instance = print_instance.model_instance;
        size_t identify_id = (model_instance->loaded_id > 0)?model_instance->loaded_id: model_instance->id().id;
        std::string file_name = directory +"/obj_"+std::to_string(identify_id)+".json";

        BOOST_LOG_TRIVIAL(info) << boost::format("begin to dump object %1%, identify_id %2% to %3%")%model_obj->name %identify_id %file_name;

        try {
            json root_json, layers_json = json::array(), support_layers_json = json::array(), first_layer_groups = json::array();

            root_json[JSON_OBJECT_NAME] = model_obj->name;
            root_json[JSON_IDENTIFY_ID] = identify_id;
            root_json[JSON_FLOATING_SHELL_CACHE] = floating_shell_cache_signature(*obj);
            // Layer-region hashes do not cover ImageMap payloads or the physical
            // colors used by the solver. Keep a complete compact fingerprint at
            // the cache root and reject legacy/mismatched caches on import.
            if (print_object_uses_texture_mapping(*this, *obj)) {
                root_json[JSON_TEXTURE_MAPPING_FINGERPRINT] =
                    texture_mapping_cache_fingerprint(*this, *obj).value;
            }

            //export the layers
            std::vector<json> layers_json_vector(obj->layer_count());
            tbb::parallel_for(
                tbb::blocked_range<size_t>(0, obj->layer_count()),
                [&layers_json_vector, obj, convert_layer_to_json](const tbb::blocked_range<size_t>& layer_range) {
                    for (size_t layer_index = layer_range.begin(); layer_index < layer_range.end(); ++ layer_index) {
                        const Layer *layer = obj->get_layer(layer_index);
                        json layer_json;
                        convert_layer_to_json(layer_json, layer);
                        layers_json_vector[layer_index] = std::move(layer_json);
                    }
                }
            );
            for (int l_index = 0; l_index < layers_json_vector.size(); l_index++) {
                layers_json.push_back(std::move(layers_json_vector[l_index]));
            }
            layers_json_vector.clear();
            /*for (const Layer *layer : obj->layers()) {
                // for each layer
                json layer_json;

                convert_layer_to_json(layer_json, layer);

                layers_json.push_back(std::move(layer_json));
            }*/

            root_json[JSON_LAYERS] = std::move(layers_json);

            //export the support layers
            std::vector<json> support_layers_json_vector(obj->support_layer_count());
            tbb::parallel_for(
                tbb::blocked_range<size_t>(0, obj->support_layer_count()),
                [&support_layers_json_vector, obj, convert_layer_to_json](const tbb::blocked_range<size_t>& support_layer_range) {
                    for (size_t s_layer_index = support_layer_range.begin(); s_layer_index < support_layer_range.end(); ++ s_layer_index) {
                        const SupportLayer *support_layer = obj->get_support_layer(s_layer_index);
                        json support_layer_json, support_islands_json = json::array(), support_fills_json, supportfills_entities_json = json::array();

                        convert_layer_to_json(support_layer_json, support_layer);

                        support_layer_json[JSON_SUPPORT_LAYER_INTERFACE_ID] = support_layer->interface_id();
                        support_layer_json[JSON_SUPPORT_LAYER_TYPE] = support_layer->support_type;
                        // Cached trees retain normal paths, but never persist
                        // generation-local receiver proof or duplicate Base domains.
                        support_layer_json["tree_receiver_proof_schema"] = 0;

                        //support_islands
                        for (const ExPolygon& support_island : support_layer->support_islands) {
                            json support_island_json = support_island;
                            support_islands_json.push_back(std::move(support_island_json));
                        }
                        support_layer_json[JSON_SUPPORT_LAYER_ISLANDS] = std::move(support_islands_json);

                        //support_fills
                        support_fills_json[JSON_EXTRUSION_NO_SORT] = support_layer->support_fills.no_sort;
                        support_fills_json[JSON_EXTRUSION_ENTITY_TYPE] = JSON_EXTRUSION_TYPE_COLLECTION;
                        for (size_t entity_index = 0; entity_index < support_layer->support_fills.entities.size(); ++entity_index) {
                            const ExtrusionEntity* extrusion_entity = support_layer->support_fills.entities[entity_index];
                            json supportfill_entity_json, supportfill_entity_paths_json = json::array();
                            bool ret = convert_extrusion_to_json(supportfill_entity_json, supportfill_entity_paths_json, extrusion_entity);
                            if (!ret)
                                continue;

                            supportfill_entity_json["support_flush_source_schema"] = 2;
                            supportfill_entity_json["support_flush_source"] =
                                int(support_layer->support_fills.support_flush_source(entity_index));
                            supportfills_entities_json.push_back(std::move(supportfill_entity_json));
                        }
                        support_fills_json[JSON_EXTRUSION_ENTITIES] = std::move(supportfills_entities_json);
                        support_layer_json[JSON_SUPPORT_LAYER_FILLS] = std::move(support_fills_json);

                        support_layers_json_vector[s_layer_index] = std::move(support_layer_json);
                    }
                }
            );
            for (int s_index = 0; s_index < support_layers_json_vector.size(); s_index++) {
                support_layers_json.push_back(std::move(support_layers_json_vector[s_index]));
            }
            support_layers_json_vector.clear();

            /*for (const SupportLayer *support_layer : obj->support_layers()) {
                json support_layer_json, support_islands_json = json::array(), support_fills_json, supportfills_entities_json = json::array();

                convert_layer_to_json(support_layer_json, support_layer);

                support_layer_json[JSON_SUPPORT_LAYER_INTERFACE_ID] = support_layer->interface_id();

                //support_islands
                for (const ExPolygon& support_island : support_layer->support_islands.expolygons) {
                    json support_island_json = support_island;
                    support_islands_json.push_back(std::move(support_island_json));
                }
                support_layer_json[JSON_SUPPORT_LAYER_ISLANDS] = std::move(support_islands_json);

                //support_fills
                support_fills_json[JSON_EXTRUSION_NO_SORT] = support_layer->support_fills.no_sort;
                support_fills_json[JSON_EXTRUSION_ENTITY_TYPE] = JSON_EXTRUSION_TYPE_COLLECTION;
                for (const ExtrusionEntity* extrusion_entity : support_layer->support_fills.entities) {
                    json supportfill_entity_json, supportfill_entity_paths_json = json::array();
                    bool ret = convert_extrusion_to_json(supportfill_entity_json, supportfill_entity_paths_json, extrusion_entity);
                    if (!ret)
                        continue;

                    supportfills_entities_json.push_back(std::move(supportfill_entity_json));
                }
                support_fills_json[JSON_EXTRUSION_ENTITIES] = std::move(supportfills_entities_json);
                support_layer_json[JSON_SUPPORT_LAYER_FILLS] = std::move(support_fills_json);

                support_layers_json.push_back(std::move(support_layer_json));
            } // for each layer*/
            root_json[JSON_SUPPORT_LAYERS] = std::move(support_layers_json);

            const std::vector<groupedVolumeSlices> &first_layer_obj_groups =  obj->firstLayerObjGroups();
            for (size_t s_group_index = 0; s_group_index < first_layer_obj_groups.size(); ++ s_group_index) {
                groupedVolumeSlices group = first_layer_obj_groups[s_group_index];

                //convert the id
                for (ObjectID& obj_id : group.volume_ids)
                {
                    const ModelVolume* currentModelVolumePtr = nullptr;
                    //BBS: support shared object logic
                    const PrintObject* shared_object = obj->get_shared_object();
                    if (!shared_object)
                        shared_object = obj;
                    const ModelVolumePtrs& volumes_ptr = shared_object->model_object()->volumes;
                    size_t volume_count = volumes_ptr.size();
                    for (size_t index = 0; index < volume_count; index ++) {
                        currentModelVolumePtr = volumes_ptr[index];
                        if (currentModelVolumePtr->id() == obj_id) {
                            obj_id.id = index;
                            break;
                        }
                    }
                }

                json first_layer_group_json;

                first_layer_group_json = group;
                first_layer_groups.push_back(std::move(first_layer_group_json));
            }
            root_json[JSON_FIRSTLAYER_GROUPS] = std::move(first_layer_groups);

            filename_vector.push_back(file_name);
            json_vector.push_back(std::move(root_json));
            /*boost::nowide::ofstream c;
            c.open(file_name, std::ios::out | std::ios::trunc);
            if (with_space)
                c << std::setw(4) << root_json << std::endl;
            else
                c << root_json.dump(0) << std::endl;
            c.close();*/
            count ++;
            BOOST_LOG_TRIVIAL(info) << boost::format("will dump object %1%'s json to %2%.")%model_obj->name%file_name;
        }
        catch(std::exception &err) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__<< ": save to "<<file_name<<" got a generic exception, reason = " << err.what();
            ret = CLI_EXPORT_CACHE_WRITE_FAILED;
        }
    }

    boost::mutex mutex;
    tbb::parallel_for(
        tbb::blocked_range<size_t>(0, filename_vector.size()),
        [filename_vector, &json_vector, with_space, &ret, &mutex](const tbb::blocked_range<size_t>& output_range) {
            for (size_t object_index = output_range.begin(); object_index < output_range.end(); ++ object_index) {
                try {
                    boost::nowide::ofstream c;
                    c.open(filename_vector[object_index], std::ios::out | std::ios::trunc);
                    if (with_space)
                        c << std::setw(4) << json_vector[object_index] << std::endl;
                    else
                        c << json_vector[object_index].dump(0) << std::endl;
                    c.close();
                }
                catch(std::exception &err) {
                    BOOST_LOG_TRIVIAL(error) << __FUNCTION__<< ": save to "<<filename_vector[object_index]<<" got a generic exception, reason = " << err.what();
                    boost::unique_lock l(mutex);
                    ret = CLI_EXPORT_CACHE_WRITE_FAILED;
                }
            }
        }
    );

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__<< boost::format(": total printobject count %1%, saved %2%, ret=%3%")%m_objects.size() %count %ret;
    return ret;
}


int Print::load_cached_data(const std::string& directory)
{
    if (is_multi_diameter_execution_candidate(m_config)) {
        // The on-disk cache has neither current nozzle-route nor band/source
        // metadata. A cache miss asks the existing caller to slice normally.
        BOOST_LOG_TRIVIAL(warning) << "[K3 plate cache] unversioned sliced cache skipped; normal reslice required";
        return CLI_IMPORT_CACHE_NOT_FOUND;
    }
    int ret = 0;
    boost::filesystem::path directory_path(directory);

    if (!fs::exists(directory_path)) {
        BOOST_LOG_TRIVIAL(info) << boost::format("directory %1% not exist.")%directory;
        return CLI_IMPORT_CACHE_NOT_FOUND;
    }

    auto find_region = [this](PrintObject* object, size_t config_hash) -> const PrintRegion* {
        int regions_count = object->num_printing_regions();
        for (int index = 0; index < regions_count; index++ )
        {
            const PrintRegion&  print_region = object->printing_region(index);
            if (print_region.identity_hash() == config_hash ) {
                return &print_region;
            }
        }
        return NULL;
    };

    int count = 0;
    std::vector<std::pair<std::string, PrintObject*>> object_filenames;
    for (PrintObject *obj : m_objects) {
        const ModelObject* model_obj = obj->model_object();
        const PrintInstance &print_instance = obj->instances()[0];
        const ModelInstance *model_instance = print_instance.model_instance;

        obj->clear_layers();
        obj->clear_support_layers();

        int identify_id = model_instance->loaded_id;
        if (identify_id <= 0) {
            //for old 3mf
            identify_id = model_instance->id().id;
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__<< boost::format(": object %1%'s loaded_id is 0, need to use the instance_id %2%")%model_obj->name %identify_id;
            //continue;
        }
        std::string file_name = directory +"/obj_"+std::to_string(identify_id)+".json";

        if (!fs::exists(file_name)) {
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__<<boost::format(": file %1% not exist, maybe a shared object, skip it")%file_name;
            continue;
        }
        object_filenames.push_back({file_name, obj});
    }

    boost::mutex mutex;
    std::vector<json> object_jsons(object_filenames.size());
    tbb::parallel_for(
        tbb::blocked_range<size_t>(0, object_filenames.size()),
        [object_filenames, &ret, &object_jsons, &mutex](const tbb::blocked_range<size_t>& filename_range) {
            for (size_t filename_index = filename_range.begin(); filename_index < filename_range.end(); ++ filename_index) {
                try {
                    json root_json;
                    boost::nowide::ifstream ifs(object_filenames[filename_index].first);
                    ifs >> root_json;
                    object_jsons[filename_index] = std::move(root_json);
                }
                catch(std::exception &err) {
                    BOOST_LOG_TRIVIAL(error) << __FUNCTION__<< ": load from "<<object_filenames[filename_index].first<<" got a generic exception, reason = " << err.what();
                    boost::unique_lock l(mutex);
                    ret = CLI_IMPORT_CACHE_LOAD_FAILED;
                }
            }
        }
    );

    if (ret) {
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__<< boost::format(": load json failed.");
        return ret;
    }

    for (int obj_index = 0; obj_index < object_jsons.size(); obj_index++) {
        json& root_json = object_jsons[obj_index];
        PrintObject *obj = object_filenames[obj_index].second;

        try {
            if (!root_json.contains(JSON_FLOATING_SHELL_CACHE) ||
                root_json.at(JSON_FLOATING_SHELL_CACHE) != floating_shell_cache_signature(*obj)) {
                BOOST_LOG_TRIVIAL(warning) << __FUNCTION__
                    << ": floating-shell cache settings or path revision differ, re-slice required";
                return CLI_IMPORT_CACHE_DATA_CAN_NOT_USE;
            }

            std::string name = root_json.at(JSON_OBJECT_NAME);
            int identify_id = root_json.at(JSON_IDENTIFY_ID);
            const auto fingerprint_it = root_json.find(JSON_TEXTURE_MAPPING_FINGERPRINT);
            const bool uses_texture_mapping =
                print_object_uses_texture_mapping(*this, *obj);
            const TextureMappingCacheFingerprint expected_texture_fingerprint = uses_texture_mapping ?
                texture_mapping_cache_fingerprint(*this, *obj) : TextureMappingCacheFingerprint{};
            const bool texture_fingerprint_matches =
                uses_texture_mapping && expected_texture_fingerprint.reusable &&
                fingerprint_it != root_json.end() &&
                fingerprint_it->is_string() &&
                fingerprint_it->get<std::string>() ==
                    expected_texture_fingerprint.value;
            const bool stale_texture_cache_for_plain_object =
                !uses_texture_mapping && fingerprint_it != root_json.end();
            if ((uses_texture_mapping && !texture_fingerprint_matches) ||
                stale_texture_cache_for_plain_object) {
                BOOST_LOG_TRIVIAL(info)
                    << __FUNCTION__
                    << boost::format(": ImageMap state changed or cache predates its fingerprint for object %1%; reslicing")
                           % name;
                return CLI_IMPORT_CACHE_DATA_CAN_NOT_USE;
            }

            int layer_count = 0, support_layer_count = 0, firstlayer_group_count = 0;

            layer_count = root_json[JSON_LAYERS].size();
            support_layer_count = root_json[JSON_SUPPORT_LAYERS].size();
            firstlayer_group_count = root_json[JSON_FIRSTLAYER_GROUPS].size();

            BOOST_LOG_TRIVIAL(info) << __FUNCTION__<<boost::format(":will load %1%, identify_id %2%, layer_count %3%, support_layer_count %4%, firstlayer_group_count %5%")
                %name %identify_id %layer_count %support_layer_count %firstlayer_group_count;

            // Older caches omit the per-layer width needed to reconstruct the effective Flow.
            // Only objects using optimized widths need a full re-slice when that input is absent.
            const json& cached_layers = root_json[JSON_LAYERS];
            if (obj->config().overhang_optimization &&
                std::any_of(cached_layers.begin(), cached_layers.end(), [](const json& layer_json) {
                    return !layer_json.contains(JSON_LAYER_OUTER_PERIMETER_WIDTH);
                })) {
                obj->invalidate_all_steps_without_cancel();
                BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ": re-slice cached object " << name
                                       << " because optimized layer widths are missing";
                continue;
            }

            // Cached overhangs may have been computed using the old object-wide nozzle heuristic.
            obj->invalidate_steps_without_cancel({posDetectOverhangsForLift});
            Layer* previous_layer = NULL;
            //create layer and layer regions
            for (int index = 0; index < layer_count; index++)
            {
                json& layer_json = root_json[JSON_LAYERS][index];
                Layer* new_layer = obj->add_layer(layer_json[JSON_LAYER_ID], layer_json[JSON_LAYER_HEIGHT],
                    layer_json[JSON_LAYER_PRINT_Z], layer_json[JSON_LAYER_SLICE_Z],
                    layer_json.value(JSON_LAYER_OUTER_PERIMETER_WIDTH, 0.f));
                if (!new_layer) {
                    BOOST_LOG_TRIVIAL(error) <<__FUNCTION__<< boost::format(":create_layer failed, out of memory");
                    return CLI_OUT_OF_MEMORY;
                }
                if (previous_layer) {
                    previous_layer->upper_layer = new_layer;
                    new_layer->lower_layer = previous_layer;
                }
                previous_layer = new_layer;

                //layer regions
                int layer_regions_count = layer_json[JSON_LAYER_REGIONS].size();
                for (int region_index = 0; region_index < layer_regions_count; region_index++)
                {
                    json& region_json = layer_json[JSON_LAYER_REGIONS][region_index];
                    size_t config_hash = region_json[JSON_LAYER_REGION_CONFIG_HASH];
                    const PrintRegion *print_region = find_region(obj, config_hash);

                    if (!print_region){
                        BOOST_LOG_TRIVIAL(error) <<__FUNCTION__<< boost::format(":can not find print region of object %1%, layer %2%, print_z %3%, layer_region %4%")
                            %name % index %new_layer->print_z %region_index;
                        //delete new_layer;
                        return CLI_IMPORT_CACHE_DATA_CAN_NOT_USE;
                    }

                    new_layer->add_region(print_region);
                }

            }

            //load the layer data parallel
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__<<boost::format(": load the layers in parallel");
            tbb::parallel_for(
                tbb::blocked_range<size_t>(0, obj->layer_count()),
                [&root_json, &obj](const tbb::blocked_range<size_t>& layer_range) {
                    for (size_t layer_index = layer_range.begin(); layer_index < layer_range.end(); ++ layer_index) {
                        const json& layer_json = root_json[JSON_LAYERS][layer_index];
                        Layer* layer = obj->get_layer(layer_index);
                        extract_layer(layer_json, *layer);
                    }
                }
            );

            //support layers
            Layer* previous_support_layer = NULL;
            //create support_layers
            for (int index = 0; index < support_layer_count; index++)
            {
                json& layer_json = root_json[JSON_SUPPORT_LAYERS][index];
                SupportLayer* new_support_layer = obj->add_support_layer(layer_json[JSON_LAYER_ID], layer_json[JSON_SUPPORT_LAYER_INTERFACE_ID], layer_json[JSON_LAYER_HEIGHT], layer_json[JSON_LAYER_PRINT_Z]);
                if (!new_support_layer) {
                    BOOST_LOG_TRIVIAL(error) <<__FUNCTION__<< boost::format(":add_support_layer failed, out of memory");
                    return CLI_OUT_OF_MEMORY;
                }
                if (previous_support_layer) {
                    previous_support_layer->upper_layer = new_support_layer;
                    new_support_layer->lower_layer = previous_support_layer;
                }
                previous_support_layer = new_support_layer;
            }

            BOOST_LOG_TRIVIAL(info) << __FUNCTION__<< boost::format(": finished load layers, start to load support_layers.");
            tbb::parallel_for(
                tbb::blocked_range<size_t>(0, obj->support_layer_count()),
                [&root_json, &obj](const tbb::blocked_range<size_t>& support_layer_range) {
                    for (size_t layer_index = support_layer_range.begin(); layer_index < support_layer_range.end(); ++ layer_index) {
                        const json& layer_json = root_json[JSON_SUPPORT_LAYERS][layer_index];
                        SupportLayer* support_layer = obj->get_support_layer(layer_index);
                        extract_support_layer(layer_json, *support_layer);
                    }
                }
            );

            //load first group volumes
            std::vector<groupedVolumeSlices>& firstlayer_objgroups = obj->firstLayerObjGroupsMod();
            for (int index = 0; index < firstlayer_group_count; index++)
            {
                json& firstlayer_group_json = root_json[JSON_FIRSTLAYER_GROUPS][index];
                groupedVolumeSlices firstlayer_group = firstlayer_group_json;
                //convert the id
                for (ObjectID& obj_id : firstlayer_group.volume_ids)
                {
                    ModelVolume* currentModelVolumePtr = nullptr;
                    ModelVolumePtrs& volumes_ptr = obj->model_object()->volumes;
                    size_t volume_count = volumes_ptr.size();
                    if (obj_id.id < volume_count) {
                        currentModelVolumePtr = volumes_ptr[obj_id.id];
                        obj_id = currentModelVolumePtr->id();
                    }
                    else {
                        BOOST_LOG_TRIVIAL(error) << __FUNCTION__<< boost::format(": can not find volume_id %1% from object file %2% in firstlayer groups, volume_count %3%!")
                            %obj_id.id %object_filenames[obj_index].first %volume_count;
                        return CLI_IMPORT_CACHE_LOAD_FAILED;
                    }
                }
                firstlayer_objgroups.push_back(std::move(firstlayer_group));
            }

            count ++;
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__<< boost::format(": load object %1% from %2% successfully.")%count%object_filenames[obj_index].first;
        }
        catch(nlohmann::detail::parse_error &err) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__<< ": parse "<<object_filenames[obj_index].first<<" got a nlohmann::detail::parse_error, reason = " << err.what();
            return CLI_IMPORT_CACHE_LOAD_FAILED;
        }
        catch(std::exception &err) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__<< ": load from "<<object_filenames[obj_index].first<<" got a generic exception, reason = " << err.what();
            ret = CLI_IMPORT_CACHE_LOAD_FAILED;
        }
    }

    object_jsons.clear();
    object_filenames.clear();
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__<< boost::format(": total printobject count %1%, loaded %2%, ret=%3%")%m_objects.size() %count %ret;
    return ret;
}

BoundingBoxf3 PrintInstance::get_bounding_box() {
    return print_object->model_object()->instance_bounding_box(*model_instance, false);
}

Polygon PrintInstance::get_convex_hull_2d() {
    Polygon poly = print_object->model_object()->convex_hull_2d(model_instance->get_matrix());
    if (!poly.empty())
    {
        poly.douglas_peucker(0.1);
    }
    return poly;
}

//BBS: instance_shift is too large because of multi-plate, apply without plate offset.
Point PrintInstance::shift_without_plate_offset() const
{
    const Print* print = print_object->print();
    const Vec3d plate_offset = print->get_plate_origin();
    return shift - Point(scaled(plate_offset.x()), scaled(plate_offset.y()));
}

PrintRegion *PrintObjectRegions::FuzzySkinPaintedRegion::parent_print_object_region(const LayerRangeRegions &layer_range) const
{
    using FuzzySkinParentType = PrintObjectRegions::FuzzySkinPaintedRegion::ParentType;

    if (this->parent_type == FuzzySkinParentType::PaintedRegion) {
        return layer_range.painted_regions[this->parent].region;
    }

    assert(this->parent_type == FuzzySkinParentType::VolumeRegion);
    return layer_range.volume_regions[this->parent].region;
}

int PrintObjectRegions::FuzzySkinPaintedRegion::parent_print_object_region_id(const LayerRangeRegions &layer_range) const
{
    return this->parent_print_object_region(layer_range)->print_object_region_id();
}

// FakeWipeTower
std::vector<ExtrusionPaths> FakeWipeTower::getFakeExtrusionPathsFromWipeTower() const
{
    int   d         = scale_(depth);
    int   w         = scale_(width);
    int   bd        = scale_(brim_width);
    Point minCorner = {scale_(pos.x()), scale_(pos.y())};
    Point maxCorner = {minCorner.x() + w, minCorner.y() + d};

    std::vector<ExtrusionPaths> paths;
    for (float h = 0.f; h < height; h += layer_height) {
        ExtrusionPath path(ExtrusionRole::erWipeTower, 0.0, 0.0, layer_height);
        path.polyline = {minCorner, {maxCorner.x(), minCorner.y()}, maxCorner, {minCorner.x(), maxCorner.y()}, minCorner};
        paths.push_back({path});

        if (h == 0.f) { // add brim
            ExtrusionPath fakeBrim(ExtrusionRole::erBrim, 0.0, 0.0, layer_height);
            Point         wtbminCorner = {minCorner - Point{bd, bd}};
            Point         wtbmaxCorner = {maxCorner + Point{bd, bd}};
            fakeBrim.polyline          = {wtbminCorner, {wtbmaxCorner.x(), wtbminCorner.y()}, wtbmaxCorner, {wtbminCorner.x(), wtbmaxCorner.y()}, wtbminCorner};
            paths.back().push_back(fakeBrim);
        }
    }
    return paths;
}

std::vector<ExtrusionPaths> FakeWipeTower::getFakeExtrusionPathsFromWipeTower2() const
{
    float h = height;
    float lh = layer_height;
    int   d = scale_(depth);
    int   w = scale_(width);
    int   bd = scale_(brim_width);
    Point minCorner = { -bd, -bd };
    Point maxCorner = { minCorner.x() + w + bd, minCorner.y() + d + bd };

    const auto [cone_base_R, cone_scale_x] = WipeTower2::get_wipe_tower_cone_base(width, height, depth, cone_angle);

    std::vector<ExtrusionPaths> paths;
    for (float hh = 0.f; hh < h; hh += lh) {
        
        if (hh != 0.f) {
            // The wipe tower may be getting smaller. Find the depth for this layer.
            int i = 0;
            int    len = z_and_depth_pairs.size();
            if (len > 0) {
                for (i = 0; i < len - 1; ++i)
                    if (hh >= z_and_depth_pairs[i].first && hh < z_and_depth_pairs[i + 1].first)
                        break;
                d         = scale_(z_and_depth_pairs[i].second);
                minCorner = {0.f, -d / 2 + scale_(z_and_depth_pairs.front().second / 2.f)};
                maxCorner = {minCorner.x() + w, minCorner.y() + d};
            }
        }


        ExtrusionPath path(ExtrusionRole::erWipeTower, 0.0, 0.0, lh);
        path.polyline = { minCorner, {maxCorner.x(), minCorner.y()}, maxCorner, {minCorner.x(), maxCorner.y()}, minCorner };
        paths.push_back({ path });

        // We added the border, now add several parallel lines so we can detect an object that is fully inside the tower.
        // For now, simply use fixed spacing of 3mm.
        for (coord_t y=minCorner.y()+scale_(3.); y<maxCorner.y(); y+=scale_(3.)) {
            path.polyline = { {minCorner.x(), y}, {maxCorner.x(), y} };
            paths.back().emplace_back(path);
        }

        // And of course the stabilization cone and its base...
        if (cone_base_R > 0.) {
            path.polyline.clear();
            double r = cone_base_R * (1 - hh/height);
            for (double alpha=0; alpha<2.01*M_PI; alpha+=2*M_PI/20.)
                path.polyline.points.emplace_back(Point::new_scale(width/2. + r * std::cos(alpha)/cone_scale_x, depth/2. + r * std::sin(alpha)));
            paths.back().emplace_back(path);
            if (hh == 0.f) { // Cone brim.
                for (float bw=brim_width; bw>0.f; bw-=3.f) {
                    path.polyline.clear();
                    for (double alpha=0; alpha<2.01*M_PI; alpha+=2*M_PI/20.) // see load_wipe_tower_preview, where the same is a bit clearer
                        path.polyline.points.emplace_back(Point::new_scale(
                            width/2. + cone_base_R * std::cos(alpha)/cone_scale_x * (1. + cone_scale_x*bw/cone_base_R),
                            depth/2. + cone_base_R * std::sin(alpha) * (1. + bw/cone_base_R))
                        );
                    paths.back().emplace_back(path);
                }
            }
        }

        // Only the first layer has brim.
        if (hh == 0.f) {
            minCorner = minCorner + Point(bd, bd);
            maxCorner = maxCorner - Point(bd, bd);
        }
    }

    // Rotate and translate the tower into the final position.
    for (ExtrusionPaths& ps : paths) {
        for (ExtrusionPath& p : ps) {
            p.polyline.rotate(Geometry::deg2rad(rotation_angle));
            p.polyline.translate(scale_(pos.x()), scale_(pos.y()));
        }
    }

    return paths;
}


} // namespace Slic3r
