// [FORMATTED BY CLANG-FORMAT 2026-05-11 19:07:20]
#include "AABBMesh.hpp"
#include "Exception.hpp"
#include "Print.hpp"
#include "BoundingBox.hpp"
#include "ClipperUtils.hpp"
#include "ElephantFootCompensation.hpp"
#include "Geometry.hpp"
#include "I18N.hpp"
#include "Layer.hpp"
#include "MutablePolygon.hpp"
#include "PrintConfig.hpp"
#include "support_new/SupportMaterial.hpp"
#include "SupportMergePlan.hpp"
#include "support_new/TreeSupport.hpp"
#include "Surface.hpp"
#include "SurfaceColorData.hpp"
#include "TextureMappingOffset.hpp"
#include "Slicing.hpp"
#include "Tesselate.hpp"
#include "TriangleMeshSlicer.hpp"
#include "Utils.hpp"
#include "Fill/FillAdaptive.hpp"
#include "Fill/FillLightning.hpp"
#include "cr_FillTensor_library.h"
#include "OpenVDBUtils.hpp"
#include "Format/STL.hpp"
#include "TreeSupport.hpp"
#include "format.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/AABBTreeLines.hpp"
#include "MixedFilament.hpp"
#include "VirtualFilamentResolver.hpp"
#include "TextureMappingTargetColor.hpp"
#include "Diagnostics/Fingerprint.hpp"
#include "Diagnostics/LayerModuleFingerprint.hpp"
#include "Diagnostics/Performance.hpp"

#include <float.h>
#include <atomic>
#include <chrono>
#include <limits>
#include <optional>
#include <tuple>
#include <unordered_set>
#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/concurrent_vector.h>
#include <oneapi/tbb/parallel_for.h>
#include <openvdb/openvdb.h>
#include <openvdb/tools/Interpolation.h>
#include <openvdb/tools/MeshToVolume.h>
#include <algorithm>
#include <cmath>
#include <string_view>
#include <utility>

#include <boost/log/trivial.hpp>

#include <tbb/parallel_for.h>

#include <Shiny/Shiny.h>

using namespace std::literals;

//! macro used to mark string used at localization,
//! return same string
#define L(s) Slic3r::I18N::translate(s)

// #define PRINT_OBJECT_TIMING

#ifdef PRINT_OBJECT_TIMING
// time limit for one ClipperLib operation (union / diff / offset), in ms
#define PRINT_OBJECT_TIME_LIMIT_DEFAULT 50
#include <boost/current_function.hpp>
#include "Timer.hpp"
#define PRINT_OBJECT_TIME_LIMIT_SECONDS(limit) \
    Timing::TimeLimitAlarm time_limit_alarm(uint64_t(limit) * 1000000000l, BOOST_CURRENT_FUNCTION)
#define PRINT_OBJECT_TIME_LIMIT_MILLIS(limit) Timing::TimeLimitAlarm time_limit_alarm(uint64_t(limit) * 1000000l, BOOST_CURRENT_FUNCTION)
#else
#define PRINT_OBJECT_TIME_LIMIT_SECONDS(limit) \
    do { \
    } while (false)
#define PRINT_OBJECT_TIME_LIMIT_MILLIS(limit) \
    do { \
    } while (false)
#endif // PRINT_OBJECT_TIMING

#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
#define SLIC3R_DEBUG
#endif

// #define SLIC3R_DEBUG
// Make assert active if SLIC3R_DEBUG
#ifdef SLIC3R_DEBUG
#undef NDEBUG
#define DEBUG
#define _DEBUG
#include "SVG.hpp"
#undef assert
#include <cassert>
#endif

// #define BOTTOM_SHELL_LAYERS 7
#define BOTTOM_SHELL_THICKNESS 0.6

namespace Slic3r {
namespace {

void collect_zaa_candidate_paths(ExtrusionEntity &entity, std::vector<ExtrusionPath *> &paths)
{
    if (auto *collection = dynamic_cast<ExtrusionEntityCollection *>(&entity)) {
        for (ExtrusionEntity *child : collection->entities)
            collect_zaa_candidate_paths(*child, paths);
    } else if (auto *multipath = dynamic_cast<ExtrusionMultiPath *>(&entity)) {
        for (ExtrusionPath &path : multipath->paths)
            collect_zaa_candidate_paths(path, paths);
    } else if (auto *loop = dynamic_cast<ExtrusionLoop *>(&entity)) {
        for (ExtrusionPath &path : loop->paths)
            collect_zaa_candidate_paths(path, paths);
    } else if (auto *path = dynamic_cast<ExtrusionPath *>(&entity)) {
        if (path->zaa_path_policy() == ZaaPathPolicy::ZaaLinearCandidate)
            paths.emplace_back(path);
    } else {
        throw LogicError(_u8L("ZAA planning encountered an unsupported extrusion entity"));
    }
}

void collect_zaa_candidate_paths(const ExtrusionEntity &entity, std::vector<const ExtrusionPath *> &paths)
{
    if (const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(&entity)) {
        for (const ExtrusionEntity *child : collection->entities)
            collect_zaa_candidate_paths(*child, paths);
    } else if (const auto *multipath = dynamic_cast<const ExtrusionMultiPath *>(&entity)) {
        for (const ExtrusionPath &path : multipath->paths)
            collect_zaa_candidate_paths(path, paths);
    } else if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(&entity)) {
        for (const ExtrusionPath &path : loop->paths)
            collect_zaa_candidate_paths(path, paths);
    } else if (const auto *path = dynamic_cast<const ExtrusionPath *>(&entity)) {
        if (path->zaa_path_policy() == ZaaPathPolicy::ZaaLinearCandidate)
            paths.emplace_back(path);
    } else {
        throw LogicError(_u8L("ZAA planning encountered an unsupported extrusion entity"));
    }
}

struct ZaaPathPlanWorkItem {
    ExtrusionPath *target{nullptr};
    ZaaPathPlanRequest request;
};

} // namespace

// debug
void debug_perimeters(Print* print, PrintObject* object);
void debug_estimate_curled_extrusions(Print* print, PrintObject* object);

void debug_surfaces_type(Print* print, PrintObject* object);
void debug_infill_surfaces_type(Print* print, PrintObject* object, int step);
void debug_infills(Print* print, PrintObject* object);
// debug

// Constructor is called from the main thread, therefore all Model / ModelObject / ModelIntance data are valid.
PrintObject::PrintObject(Print* print, ModelObject* model_object, const Transform3d& trafo, PrintInstances&& instances)
    : PrintObjectBaseWithState(print, model_object)
    , m_trafo(trafo)
    ,
    // BBS
    m_tree_support_preview_cache(nullptr)
    , m_has_support_outside(false)
{
    // Compute centering offet to be applied to our meshes so that we work with smaller coordinates
    // requiring less bits to represent Clipper coordinates.

    // Snug bounding box of a rotated and scaled object by the 1st instantion, without the instance translation applied.
    // All the instances share the transformation matrix with the exception of translation in XY and rotation by Z,
    // therefore a bounding box from 1st instance of a ModelObject is good enough for calculating the object center,
    // snug height and an approximate bounding box in XY.
    BoundingBoxf3 bbox        = model_object->raw_bounding_box();
    Vec3d         bbox_center = bbox.center();

    // We may need to rotate the bbox / bbox_center from the original instance to the current instance.
    double z_diff = Geometry::rotation_diff_z(model_object->instances.front()->get_rotation(),
                                              instances.front().model_instance->get_rotation());
    if (std::abs(z_diff) > EPSILON) {
        auto z_rot  = Eigen::AngleAxisd(z_diff, Vec3d::UnitZ());
        bbox        = bbox.transformed(Transform3d(z_rot));
        bbox_center = (z_rot * bbox_center).eval();
    }

    // Center of the transformed mesh (without translation).
    m_center_offset = Point::new_scale(bbox_center.x(), bbox_center.y());
    // Size of the transformed mesh. This bounding may not be snug in XY plane, but it is snug in Z.
    m_size  = (bbox.size() * (1. / SCALING_FACTOR)).cast<coord_t>();
    m_max_z = scaled(model_object->instance_bounding_box(0).max(2));

    this->set_instances(std::move(instances));
}

PrintObject::~PrintObject()
{
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": this=%1%, m_shared_object %2%") % this % m_shared_object;
    if (m_shared_regions && --m_shared_regions->m_ref_cnt == 0)
        delete m_shared_regions;
    clear_layers();
    clear_support_layers();
}

PrintBase::ApplyStatus PrintObject::set_instances(PrintInstances&& instances)
{
    for (PrintInstance& i : instances)
        // Add the center offset, which will be subtracted from the mesh when slicing.
        i.shift += m_center_offset;
    // Invalidate and set copies.
    PrintBase::ApplyStatus status       = PrintBase::APPLY_STATUS_UNCHANGED;
    bool                   equal_length = instances.size() == m_instances.size();
    bool                   equal        = equal_length && std::equal(instances.begin(), instances.end(), m_instances.begin(),
                                                                     [](const PrintInstance& lhs, const PrintInstance& rhs) {
                                                return lhs.model_instance == rhs.model_instance && lhs.shift == rhs.shift;
                                            });
    if (!equal) {
        status = PrintBase::APPLY_STATUS_CHANGED;
        if (m_print->invalidate_steps({psSkirtBrim, psGCodeExport}) || (!equal_length && m_print->invalidate_step(psWipeTower)))
            status = PrintBase::APPLY_STATUS_INVALIDATED;
        m_instances = std::move(instances);
        for (PrintInstance& i : m_instances)
            i.print_object = this;
    }
    return status;
}

std::vector<std::reference_wrapper<const PrintRegion>> PrintObject::all_regions() const
{
    std::vector<std::reference_wrapper<const PrintRegion>> out;
    if (!m_shared_regions)
        return out;

    out.reserve(m_shared_regions->all_regions.size());
    for (const std::unique_ptr<Slic3r::PrintRegion>& region : m_shared_regions->all_regions)
        out.emplace_back(*region.get());
    return out;
}

Polygons create_polyholes(const Point center, const coord_t radius, const coord_t nozzle_diameter, bool multiple)
{
    // n = max(round(2 * d), 3); // for 0.4mm nozzle
    size_t nb_edges = (int) std::max(3, (int) std::round(4.0 * unscaled(radius) * 0.4 / unscaled(nozzle_diameter)));
    // cylinder(h = h, r = d / cos (180 / n), $fn = n);
    // create x polyholes by rotation if multiple
    int   nb_polyhole = 1;
    float rotation    = 0;
    if (multiple) {
        nb_polyhole = 5;
        rotation    = 2 * float(PI) / (nb_edges * nb_polyhole);
    }
    Polygons list;
    for (int i_poly = 0; i_poly < nb_polyhole; i_poly++)
        list.emplace_back();
    for (int i_poly = 0; i_poly < nb_polyhole; i_poly++) {
        Polygon&    pts        = (((i_poly % 2) == 0) ? list[i_poly / 2] : list[(nb_polyhole + 1) / 2 + i_poly / 2]);
        const float new_radius = radius / float(std::cos(PI / nb_edges));
        for (size_t i_edge = 0; i_edge < nb_edges; ++i_edge) {
            float angle = rotation * i_poly + (float(PI) * 2 * (float) i_edge) / nb_edges;
            pts.points.emplace_back(center.x() + new_radius * cos(angle), center.y() + new_radius * sin(angle));
        }
        pts.make_clockwise();
    }
    // alternate
    return list;
}

// Detect and convert holes to polyholes, implementation is ported from SuperSlicer
void PrintObject::_transform_hole_to_polyholes()
{
    // get all circular holes for each layer
    // the id is center-diameter-extruderid
    // the tuple is Point center; float diameter_max; int extruder_id; coord_t max_variation; bool twist;
    std::vector<std::vector<std::pair<std::tuple<Point, float, int, coord_t, bool>, Polygon*>>> layerid2center;
    for (size_t i = 0; i < this->m_layers.size(); i++)
        layerid2center.emplace_back();
    tbb::parallel_for(tbb::blocked_range<size_t>(0, m_layers.size()), [this, &layerid2center](const tbb::blocked_range<size_t>& range) {
        for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++layer_idx) {
            m_print->throw_if_canceled();
            Layer* layer = m_layers[layer_idx];
            for (size_t region_idx = 0; region_idx < layer->m_regions.size(); ++region_idx) {
                if (layer->m_regions[region_idx]->region().config().hole_to_polyhole) {
                    for (Surface& surf : layer->m_regions[region_idx]->slices.surfaces) {
                        for (Polygon& hole : surf.expolygon.holes) {
                            // test if convex (as it's clockwise bc it's a hole, we have to do the opposite)
                            if (hole.convex_points(PI).empty() && hole.points.size() > 8) {
                                // Computing circle center
                                Point  center       = hole.centroid();
                                double diameter_min = std::numeric_limits<float>::max(), diameter_max = 0;
                                double diameter_sum = 0;
                                for (int i = 0; i < hole.points.size(); ++i) {
                                    double dist  = hole.points[i].distance_to(center);
                                    diameter_min = std::min(diameter_min, dist);
                                    diameter_max = std::max(diameter_max, dist);
                                    diameter_sum += dist;
                                }
                                // also use center of lines to check it's not a rectangle
                                double diameter_line_min = std::numeric_limits<float>::max(), diameter_line_max = 0;
                                Lines  hole_lines = hole.lines();
                                for (Line l : hole_lines) {
                                    Point  midline    = (l.a + l.b) / 2;
                                    double dist       = center.distance_to(midline);
                                    diameter_line_min = std::min(diameter_line_min, dist);
                                    diameter_line_max = std::max(diameter_line_max, dist);
                                }

                                // SCALED_EPSILON was a bit too harsh. Now using a config, as some may want some harsh setting and some don't.
                                coord_t max_variation = std::max(SCALED_EPSILON,
                                                                 scale_(this->m_layers[layer_idx]
                                                                            ->m_regions[region_idx]
                                                                            ->region()
                                                                            .config()
                                                                            .hole_to_polyhole_threshold.get_abs_value(
                                                                                unscaled(diameter_sum / hole.points.size()))));
                                bool    twist =
                                    this->m_layers[layer_idx]->m_regions[region_idx]->region().config().hole_to_polyhole_twisted.value;
                                if (diameter_max - diameter_min < max_variation * 2 &&
                                    diameter_line_max - diameter_line_min < max_variation * 2) {
                                    layerid2center[layer_idx]
                                        .emplace_back(std::tuple<Point, float, int, coord_t,
                                                                 bool>{center, diameter_max,
                                                                       layer->m_regions[region_idx]->region().config().wall_filament.value,
                                                                       max_variation, twist},
                                                      &hole);
                                }
                            }
                        }
                    }
                }
            }
            // for layer->slices, it will be also replaced later.
        }
    });
    // sort holes per center-diameter
    std::map<std::tuple<Point, float, int, coord_t, bool>, std::vector<std::pair<Polygon*, int>>> id2layerz2hole;

    // search & find hole that span at least X layers
    const size_t min_nb_layers = 2;
    for (size_t layer_idx = 0; layer_idx < this->m_layers.size(); ++layer_idx) {
        for (size_t hole_idx = 0; hole_idx < layerid2center[layer_idx].size(); ++hole_idx) {
            // get all other same polygons
            std::tuple<Point, float, int, coord_t, bool>& id    = layerid2center[layer_idx][hole_idx].first;
            float                                         max_z = layers()[layer_idx]->print_z;
            std::vector<std::pair<Polygon*, int>>         holes;
            holes.emplace_back(layerid2center[layer_idx][hole_idx].second, layer_idx);
            for (size_t search_layer_idx = layer_idx + 1; search_layer_idx < this->m_layers.size(); ++search_layer_idx) {
                if (layers()[search_layer_idx]->print_z - layers()[search_layer_idx]->height - max_z > EPSILON)
                    break;
                // search an other polygon with same id
                for (size_t search_hole_idx = 0; search_hole_idx < layerid2center[search_layer_idx].size(); ++search_hole_idx) {
                    std::tuple<Point, float, int, coord_t, bool>& search_id = layerid2center[search_layer_idx][search_hole_idx].first;
                    if (std::get<2>(id) == std::get<2>(search_id) &&
                        std::get<0>(id).distance_to(std::get<0>(search_id)) < std::get<3>(id) &&
                        std::abs(std::get<1>(id) - std::get<1>(search_id)) < std::get<3>(id)) {
                        max_z = layers()[search_layer_idx]->print_z;
                        holes.emplace_back(layerid2center[search_layer_idx][search_hole_idx].second, search_layer_idx);
                        layerid2center[search_layer_idx].erase(layerid2center[search_layer_idx].begin() + search_hole_idx);
                        search_hole_idx--;
                        break;
                    }
                }
            }
            // check if strait hole or first layer hole (cause of first layer compensation)
            if (holes.size() >= min_nb_layers || (holes.size() == 1 && holes[0].second == 0)) {
                id2layerz2hole.emplace(std::move(id), std::move(holes));
            }
        }
    }
    // create a polyhole per id and replace holes points by it.
    for (auto entry : id2layerz2hole) {
        Polygons polyholes = create_polyholes(std::get<0>(entry.first), std::get<1>(entry.first),
                                              scale_(get_physical_nozzle_diameter(print()->config(), std::get<2>(entry.first) - 1)),
                                              std::get<4>(entry.first));
        for (auto& poly_to_replace : entry.second) {
            Polygon polyhole = polyholes[poly_to_replace.second % polyholes.size()];
            // search the clone in layers->slices
            for (ExPolygon& explo_slice : m_layers[poly_to_replace.second]->lslices) {
                for (Polygon& poly_slice : explo_slice.holes) {
                    if (poly_slice.points == poly_to_replace.first->points) {
                        poly_slice.points = polyhole.points;
                    }
                }
            }
            // copy
            poly_to_replace.first->points = polyhole.points;
        }
    }
}

void PrintObject::merge_layer_node(const size_t layer_id, int& max_merged_id, std::map<int, std::vector<std::pair<int, int>>>& node_record)
{
    Layer*                 this_layer = m_layers[layer_id];
    std::vector<LoopNode>& loop_nodes = this_layer->loop_nodes;
    for (size_t idx = 0; idx < loop_nodes.size(); ++idx) {
        // new cool node
        if (loop_nodes[idx].lower_node_id.empty()) {
            max_merged_id++;
            loop_nodes[idx].merged_id = max_merged_id;
            std::vector<std::pair<int, int>> node_pos;
            node_pos.emplace_back(layer_id, idx);
            node_record.emplace(max_merged_id, node_pos);
            continue;
        }

        // it should finds key in map
        if (loop_nodes[idx].lower_node_id.size() == 1) {
            loop_nodes[idx].merged_id = m_layers[layer_id - 1]->loop_nodes[loop_nodes[idx].lower_node_id.front()].merged_id;
            node_record[loop_nodes[idx].merged_id].emplace_back(layer_id, idx);
            continue;
        }

        // min index
        int              min_merged_id = -1;
        std::vector<int> appear_id;
        for (size_t lower_idx = 0; lower_idx < loop_nodes[idx].lower_node_id.size(); ++lower_idx) {
            int id = m_layers[layer_id - 1]->loop_nodes[loop_nodes[idx].lower_node_id[lower_idx]].merged_id;
            if (min_merged_id == -1 || min_merged_id > id)
                min_merged_id = id;
            appear_id.push_back(id);
        }

        loop_nodes[idx].merged_id = min_merged_id;
        node_record[min_merged_id].emplace_back(layer_id, idx);

        // update other node merged id
        for (size_t appear_node_idx = 0; appear_node_idx < appear_id.size(); ++appear_node_idx) {
            if (appear_id[appear_node_idx] == min_merged_id)
                continue;

            auto it = node_record.find(appear_id[appear_node_idx]);
            // protect
            if (it == node_record.end())
                continue;

            std::vector<std::pair<int, int>>& appear_node_pos = it->second;

            for (size_t node_idx = 0; node_idx < appear_node_pos.size(); ++node_idx) {
                int node_layer = appear_node_pos[node_idx].first;
                int node_pos   = appear_node_pos[node_idx].second;

                LoopNode& node = m_layers[node_layer]->loop_nodes[node_pos];

                node.merged_id = min_merged_id;
                node_record[min_merged_id].emplace_back(node_layer, node_pos);
            }
            node_record.erase(it);
        }
    }
}

static bool uses_multi_diameter_geometry(const PrintConfig &config)
{
    return has_nozzle_type_parameters(config) &&
           multi_nozzle_diameter_mode_enabled(config);
}

static int effective_wall_loops(const PrintObject &object, const PrintRegionConfig &config)
{
    const PrintConfig &print_config = object.print()->config();
    return uses_multi_diameter_geometry(print_config) && !object.print()->uses_per_object_vase_layering() ?
        multi_nozzle_wall_loops(print_config, get_physical_nozzle_diameter(print_config, config.wall_filament.value - 1), config.wall_loops.value) :
        config.wall_loops.value;
}

struct EffectiveShellParameters
{
    int layers;
    double thickness;
};

static EffectiveShellParameters effective_shell_parameters(
    const PrintObject &object, const PrintRegionConfig &config, double grid_height, bool top)
{
    EffectiveShellParameters out { top ? config.top_shell_layers.value : config.bottom_shell_layers.value,
                                   top ? config.top_shell_thickness.value : config.bottom_shell_thickness.value };
    const PrintConfig &print_config = object.print()->config();
    if (uses_multi_diameter_geometry(print_config) && !object.print()->uses_per_object_vase_layering()) {
        const double diameter = get_physical_nozzle_diameter(print_config, config.solid_infill_filament.value - 1);
        out.layers = top ? multi_nozzle_top_shell_layers(print_config, diameter, out.layers) : multi_nozzle_bottom_shell_layers(print_config, diameter, out.layers);
        // Direct layering already counts deposited layers; only fine-grid
        // surface discovery needs to expand one shell layer into band steps.
        if (!object.slicing_parameters().single_diameter_layering)
            out.layers *= nozzle_layer_band_size(print_config, diameter, grid_height);
        out.thickness = top ? multi_nozzle_top_shell_thickness(diameter, out.thickness) :
                              multi_nozzle_bottom_shell_thickness(diameter, out.thickness);
    }
    return out;
}

// 1) Merges typed region slices into stInternal type.
// 2) Increases an "extra perimeters" counter at region slices where needed.
// 3) Generates perimeters, gap fills and fill regions (fill regions of type stInternal).
void PrintObject::make_perimeters()
{
    // prerequisites
    // DEFINE_PERFORMANCE_TEST("Generating walls 15%");
    BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " start memory info " << log_memory_info();
    system_memory_stats(__FUNCTION__);

    this->slice();

    if (!this->set_started(posPerimeters))
        return;

    Diagnostics::fingerprint_layer_module(*this, Diagnostics::LayerModule::Wall, true, m_typed_slices);
    auto wall_performance = Diagnostics::performance("path.wall.total", *this);

    const TextureMappingManager &texture_manager = m_print->texture_mapping_manager();
    for (const Layer *layer : m_layers) {
        if (layer == nullptr)
            continue;
        for (const LayerRegion *layerm : layer->regions()) {
            if (layerm == nullptr || layerm->region().config().wall_loops.value <= 0)
                continue;
            const int wall_filament = layerm->region().config().wall_filament.value;
            const unsigned int runtime_id =
                wall_filament > 0 ? static_cast<unsigned int>(wall_filament) : 0u;
            const TextureMappingZone *zone =
                texture_manager.zone_from_runtime_id(runtime_id);
            if (zone == nullptr)
                continue;
            const TextureMappingModulationMode mode =
                zone->sidewall_options.modulation_mode;
            if (mode != TextureMappingModulationMode::LineWidth &&
                mode != TextureMappingModulationMode::PerimeterPathV2)
                continue;

            const auto parameters = texture_mapping_process_parameters(
                m_print->config(), mode, &this->model_object()->config.get());
            const double minimum_width_mm = parameters.minimum_outer_width_mm;
            const double maximum_width_mm = parameters.maximum_outer_width_mm;
            const char *mode_name = mode == TextureMappingModulationMode::LineWidth ?
                "line_width" : "perimeter_path_v2";
            const ModelObject *source_object = this->model_object();
            const std::string object_name = source_object != nullptr ?
                source_object->name : std::string("N/A");
            const auto throw_preflight_error =
                [&, mode_name](const char *cause) -> void {
                    throw SlicingError(
                        std::string("Texture Mapping configuration invalid: mode=") + mode_name +
                        ", zone_stable_id=" + std::to_string(zone->stable_id) +
                        ", zone_runtime_id=" + std::to_string(runtime_id) +
                        ", object=" + object_name +
                        ", region=" + std::to_string(layerm->region().print_object_region_id()) +
                        ", layer=" + std::to_string(layer->id()) +
                        ", slice_z=" + std::to_string(layer->slice_z) +
                        ", stage=wall preflight; " + cause);
                };

            if (!std::isfinite(minimum_width_mm) ||
                !std::isfinite(maximum_width_mm) ||
                minimum_width_mm < 0.05 || maximum_width_mm > 2.0 ||
                minimum_width_mm > maximum_width_mm) {
                throw_preflight_error(
                    "outer-wall widths must satisfy 0.05 <= minimum <= maximum <= 2.00 mm");
            }
            const double layer_height_mm = layer->height;
            if (!std::isfinite(layer_height_mm) || layer_height_mm <= 0.0)
                throw_preflight_error("actual layer height must be finite and positive");
            constexpr double geometry_epsilon_mm = 0.0001;
            if (minimum_width_mm <=
                layer_height_mm * (1.0 - double(PI) / 4.0) + geometry_epsilon_mm) {
                throw_preflight_error(
                    "minimum outer-wall width violates the positive rounded-rectangle cross-section constraint");
            }
        }
    }

    m_print->set_status(15, L("Generating walls"));
    BOOST_LOG_TRIVIAL(error) << "Generating walls..." << log_memory_info();

    // Revert the typed slices into untyped slices.
    if (m_typed_slices) {
        for (Layer* layer : m_layers) {
            layer->restore_untyped_slices();
            m_print->throw_if_canceled();
        }
        m_typed_slices = false;
    }

    const size_t total_wall_layers = m_layers.size();
    const size_t wall_progress_step = std::max<size_t>(1, total_wall_layers / 100);
    const auto wall_progress_percent = [](int min_percent, int max_percent,
                                          size_t current, size_t total) {
        if (total == 0)
            return min_percent;
        const double progress = std::min(1.0, double(current) / double(total));
        return min_percent + int(std::floor(double(max_percent - min_percent) * progress));
    };
    const auto should_report_wall_layer = [wall_progress_step, total_wall_layers](size_t current) {
        return current == 1 || current == total_wall_layers || current % wall_progress_step == 0;
    };

    bool report_texture_preparation = false;
    for (const Layer *layer : m_layers) {
        for (const LayerRegion *layerm : layer->regions()) {
            if (layerm == nullptr)
                continue;
            const int wall_filament = layerm->region().config().wall_filament.value;
            const unsigned int runtime_id = wall_filament > 0 ?
                static_cast<unsigned int>(wall_filament) : 0u;
            const TextureMappingZone *zone = texture_manager.zone_from_runtime_id(runtime_id);
            if (layerm->perimeter_path_modulation_v2_applied ||
                (layerm->region().config().wall_loops.value > 0 &&
                 zone != nullptr &&
                 zone->sidewall_options.modulation_mode == TextureMappingModulationMode::PerimeterPathV2)) {
                report_texture_preparation = true;
                break;
            }
        }
        if (report_texture_preparation)
            break;
    }

    // Prepare Texture Mapping wall geometry from top to bottom. Top-visible
    // protection uses unmodulated source slices, so the image's own insets do
    // not protect the next layer from modulation. Later wall analysis sees the
    // rebuilt layer-wide outlines. Resolver compilation is cached only for this
    // prepass, so immutable RGBA facet trees are validated once per source.
    const auto texture_preparation_start = std::chrono::steady_clock::now();
    size_t prepared_wall_layers = 0;
    size_t cached_surface_sources = 0;
    size_t cached_candidate_sets = 0;
    if (report_texture_preparation) {
        SurfaceColorSourceResolverCache resolver_cache;
        TextureMappingCandidateSetCache candidate_set_cache;
        for (auto layer_it = m_layers.rbegin(); layer_it != m_layers.rend(); ++layer_it) {
            m_print->throw_if_canceled();
            if (report_texture_preparation && should_report_wall_layer(prepared_wall_layers + 1)) {
                m_print->set_status(
                    wall_progress_percent(15, 18, prepared_wall_layers, total_wall_layers),
                    Slic3r::format(L("Generating walls: preparing layer %1%/%2%"),
                                   prepared_wall_layers + 1, total_wall_layers));
            }
            (*layer_it)->apply_perimeter_path_modulation_v2(&resolver_cache, &candidate_set_cache);
            ++prepared_wall_layers;
        }
        cached_surface_sources = resolver_cache.resolver_count();
        cached_candidate_sets = candidate_set_cache.entry_count();
    }
    if (report_texture_preparation) {
        m_print->set_status(
            18,
            Slic3r::format(L("Generating walls: preparing layer %1%/%2%"),
                           prepared_wall_layers, total_wall_layers));
        const auto preparation_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - texture_preparation_start).count();
        BOOST_LOG_TRIVIAL(info) << "[TEXTURE_MAPPING_PERF] wall prepass layers="
                                << prepared_wall_layers
                                << " cached_surface_sources=" << cached_surface_sources
                                << " cached_candidate_sets=" << cached_candidate_sets
                                << " elapsed_ms=" << preparation_ms;
    }

    // compare each layer to the one below, and mark those slices needing
    // one additional inner perimeter, like the top of domed objects-

    // this algorithm makes sure that at least one perimeter is overlapping
    // but we don't generate any extra perimeter if fill density is zero, as they would be floating
    // inside the object - infill_only_where_needed should be the method of choice for printing
    // hollow objects
    for (size_t region_id = 0; region_id < this->num_printing_regions(); ++region_id) {
        const PrintRegion& region = this->printing_region(region_id);
        // BBS: remove extra_perimeters, always false
        // if (! region.config().extra_perimeters || region.config().wall_loops == 0 || region.config().sparse_infill_density == 0 ||
        // this->layer_count() < 2)
        continue;

        BOOST_LOG_TRIVIAL(debug) << "Generating extra perimeters for region " << region_id << " in parallel - start";
        tbb::parallel_for(tbb::blocked_range<size_t>(0, m_layers.size() - 1), [this, &region,
                                                                               region_id](const tbb::blocked_range<size_t>& range) {
            for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++layer_idx) {
                m_print->throw_if_canceled();
                LayerRegion&       layerm                = *m_layers[layer_idx]->get_region(region_id);
                const LayerRegion& upper_layerm          = *m_layers[layer_idx + 1]->get_region(region_id);
                const Polygons     upper_layerm_polygons = to_polygons(upper_layerm.slices.surfaces);
                // Filter upper layer polygons in intersection_ppl by their bounding boxes?
                // my $upper_layerm_poly_bboxes= [ map $_->bounding_box, @{$upper_layerm_polygons} ];
                const double  total_loop_length     = total_length(upper_layerm_polygons);
                const coord_t perimeter_spacing     = layerm.flow(frPerimeter).scaled_spacing();
                const Flow    ext_perimeter_flow    = layerm.flow(frExternalPerimeter);
                const coord_t ext_perimeter_width   = ext_perimeter_flow.scaled_width();
                const coord_t ext_perimeter_spacing = ext_perimeter_flow.scaled_spacing();

                for (Surface& slice : layerm.slices.surfaces) {
                    for (;;) {
                        // compute the total thickness of perimeters
                        const coord_t perimeters_thickness = ext_perimeter_width / 2 + ext_perimeter_spacing / 2 +
                                                             (region.config().wall_loops - 1 + slice.extra_perimeters) * perimeter_spacing;
                        // define a critical area where we don't want the upper slice to fall into
                        // (it should either lay over our perimeters or outside this area)
                        const coord_t  critical_area_depth = coord_t(perimeter_spacing * 1.5);
                        const Polygons critical_area       = diff(offset(slice.expolygon, float(-perimeters_thickness)),
                                                                  offset(slice.expolygon, float(-perimeters_thickness - critical_area_depth)));
                        // check whether a portion of the upper slices falls inside the critical area
                        const Polylines intersection = intersection_pl(to_polylines(upper_layerm_polygons), critical_area);
                        // only add an additional loop if at least 30% of the slice loop would benefit from it
                        if (total_length(intersection) <= total_loop_length * 0.3)
                            break;
                        /*
                        if (0) {
                            require "Slic3r/SVG.pm";
                            Slic3r::SVG::output(
                                "extra.svg",
                                no_arrows   => 1,
                                expolygons  => union_ex($critical_area),
                                polylines   => [ map $_->split_at_first_point, map $_->p, @{$upper_layerm->slices} ],
                            );
                        }
                        */
                        ++slice.extra_perimeters;
                    }
#ifdef DEBUG
                    if (slice.extra_perimeters > 0)
                        printf("  adding %d more perimeter(s) at layer %zu\n", slice.extra_perimeters, layer_idx);
#endif
                }
            }
        });
        m_print->throw_if_canceled();
        BOOST_LOG_TRIVIAL(debug) << "Generating extra perimeters for region " << region_id << " in parallel - end";
    }

    BOOST_LOG_TRIVIAL(error) << "Generating perimeters in parallel - start";
    constexpr int64_t progress_report_interval_ms = 5000;
    const size_t total_perimeter_layers = m_layers.size();
    if (total_perimeter_layers > 0) {
        m_print->set_status(
            19, Slic3r::format(L("Generating walls: layer %1%/%2%"),
                               size_t(0), total_perimeter_layers));
    }
    std::atomic<size_t> completed_perimeter_layers { 0 };
    std::atomic<int64_t> next_progress_report_ms {
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count() + progress_report_interval_ms
    };
    const auto report_perimeter_progress = [this, total_perimeter_layers, progress_report_interval_ms,
                                            &completed_perimeter_layers, &next_progress_report_ms,
                                            &wall_progress_percent]() {
        const int64_t current_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        int64_t next_ms = next_progress_report_ms.load(std::memory_order_relaxed);
        if (current_ms < next_ms ||
            !next_progress_report_ms.compare_exchange_strong(
                next_ms, current_ms + progress_report_interval_ms, std::memory_order_relaxed))
            return;

        const size_t completed = completed_perimeter_layers.load(std::memory_order_relaxed);
        const std::string message = Slic3r::format(
            L("Generating walls: layer %1%/%2%"), completed, total_perimeter_layers);
        m_print->set_status(
            wall_progress_percent(19, 24, completed, total_perimeter_layers), message);
        BOOST_LOG_TRIVIAL(info) << "[PERIMETER_PROGRESS] " << message;
    };
    tbb::parallel_for(tbb::blocked_range<size_t>(0, total_perimeter_layers),
                      [this, &completed_perimeter_layers, &report_perimeter_progress](const tbb::blocked_range<size_t>& range) {
        for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++layer_idx) {
            m_print->throw_if_canceled();
            m_layers[layer_idx]->make_perimeters();
            completed_perimeter_layers.fetch_add(1, std::memory_order_relaxed);
            report_perimeter_progress();
        }
    });
    if (total_perimeter_layers > 0) {
        m_print->set_status(
            24, Slic3r::format(L("Generating walls: layer %1%/%2%"),
                               total_perimeter_layers, total_perimeter_layers));
    }
    debug_perimeters(m_print, this);

    m_print->throw_if_canceled();
    BOOST_LOG_TRIVIAL(error) << "Generating perimeters in parallel - end  memory info ;" << log_memory_info();

    if (this->m_print->m_config.z_direction_outwall_speed_continuous) {
        // BBS: get continuity of nodes
        BOOST_LOG_TRIVIAL(debug) << "Calculating perimeters connection in parallel - start";
        tbb::parallel_for(tbb::blocked_range<size_t>(0, m_layers.size()), [this](const tbb::blocked_range<size_t>& range) {
            for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++layer_idx) {
                m_print->throw_if_canceled();
                if (layer_idx > 1) {
                    // Layer& prev_layer = *m_layers[layer_idx - 1];
                    m_layers[layer_idx]->calculate_perimeter_continuity(m_layers[layer_idx - 1]->loop_nodes);
                }
            }
        });

        m_print->throw_if_canceled();
        BOOST_LOG_TRIVIAL(debug) << "Calculating perimeters connection in parallel - end";

        BOOST_LOG_TRIVIAL(debug) << "Calculating cooling nodes - start";

        int                                             max_merged_id = -1;
        std::map<int, std::vector<std::pair<int, int>>> node_record;
        for (size_t layer_idx = 1; layer_idx < m_layers.size(); ++layer_idx) {
            m_print->throw_if_canceled();
            merge_layer_node(layer_idx, max_merged_id, node_record);
        }
        m_print->throw_if_canceled();
        BOOST_LOG_TRIVIAL(debug) << "Calculating cooling nodes - end";

        // write merged node to each perimeter
        BOOST_LOG_TRIVIAL(debug) << "Record cooling_node id for each extrusion in parallel - start";
        tbb::parallel_for(tbb::blocked_range<size_t>(0, m_layers.size()), [this](const tbb::blocked_range<size_t>& range) {
            for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++layer_idx) {
                m_print->throw_if_canceled();
                if (layer_idx >= 1) {
                    // Layer& prev_layer = *m_layers[layer_idx - 1];
                    m_layers[layer_idx]->record_cooling_node_for_each_extrusion();
                }
            }
        });

        m_print->throw_if_canceled();
        BOOST_LOG_TRIVIAL(debug) << "Record cooling_node id for each extrusion in parallel - end";
    }
    Diagnostics::fingerprint_layer_module(*this, Diagnostics::LayerModule::Wall, false, m_typed_slices);
    this->set_done(posPerimeters);
    system_memory_stats(__FUNCTION__);
}

// Merge only whole, unchanged regions. Boundary, bridge and thin-wall geometry keeps the fine grid.
// Unlike changing Layer::height, rebuilding the terminal walls and setting fill thickness preserves
// both the deposited volume and the support/topology information on all intermediate slice layers.
static void merge_multi_diameter_region_bands(PrintObject &object)
{
    const PrintConfig &print_config = object.print()->config();
    // The execution planner owns coarse bands and needs the original fine grid.
    if (object.print()->uses_multi_diameter_execution() ||
        !uses_multi_diameter_geometry(print_config) || object.slicing_parameters().single_diameter_layering ||
        print_config.spiral_mode.value ||
        print_config.z_direction_outwall_speed_continuous.value ||
        // A no-sparse tower has its own lower-Z schedule, which assumes every object grid layer is printed.
        (print_config.enable_prime_tower.value && print_config.wipe_tower_no_sparse_layers.value))
        return;
    LayerPtrs &layers = object.layers();
    if (layers.size() < 4)
        return;

    auto same_geometry = [](const ExPolygons &left, const ExPolygons &right) {
        return diff_ex(left, right).empty() && diff_ex(right, left).empty();
    };
    auto can_merge_region = [](const LayerRegion &region, SurfaceType type) {
        if (region.perimeters_shared_with_regions || region.slices.empty() || region.fill_surfaces.empty() || !region.thin_fills.empty() ||
            !region.unsupported_bridge_edges.empty())
            return false;
        for (const Surface &surface : region.slices.surfaces)
            if (surface.surface_type != stInternal || surface.extra_perimeters != 0)
                return false;
        for (const Surface &surface : region.fill_surfaces.surfaces)
            if (surface.surface_type != type || surface.thickness != -1. || surface.thickness_layers != 1 ||
                surface.bridge_angle >= 0.)
                return false;
        return true;
    };

    size_t merged_bands = 0;
    size_t covered_region_layers = 0;
    for (size_t region_id = 0; region_id < object.num_printing_regions(); ++region_id) {
        const PrintRegionConfig &config = object.printing_region(region_id).config();
        // Mixed sublayers currently schedule Z/flow from the fine Layer::height.
        const MixedFilamentManager &mixed = object.print()->mixed_filament_manager();
        const size_t physical_filaments = print_config.filament_diameter.size();
        if (mixed.is_mixed(unsigned(config.wall_filament.value), physical_filaments) ||
            mixed.is_mixed(unsigned(config.sparse_infill_filament.value), physical_filaments) ||
            mixed.is_mixed(unsigned(config.solid_infill_filament.value), physical_filaments))
            continue;
        // All-solid ironing and alternating-wall policies depend on individual grid layer indices.
        if (config.ironing_type.value != IroningType::NoIroning || config.alternate_extra_wall.value)
            continue;
        const double diameter = std::min({
            get_physical_nozzle_diameter(print_config, config.wall_filament.value - 1),
            get_physical_nozzle_diameter(print_config, config.sparse_infill_filament.value - 1),
            get_physical_nozzle_diameter(print_config, config.solid_infill_filament.value - 1)});
        const double maximum_height = nozzle_layer_band_max_height(print_config, diameter);
        for (size_t first = 1; first + 1 < layers.size();) {
            if (object.print()->canceled())
                throw CanceledException();
            const double grid_height = layers[first]->height;
            const size_t count = size_t(nozzle_layer_band_size(print_config, diameter, grid_height));
            if (count < 2 || first + count >= layers.size()) {
                ++first;
                continue;
            }
            const size_t last = first + count - 1;
            const double height = layers[last]->print_z - layers[first]->bottom_z();
            LayerRegion &initial = *layers[first]->regions()[region_id];
            if (height > maximum_height + EPSILON || initial.fill_surfaces.empty()) {
                ++first;
                continue;
            }
            const SurfaceType type = initial.fill_surfaces.surfaces.front().surface_type;
            if (type != stInternal && type != stInternalSolid) {
                ++first;
                continue;
            }
            const ExPolygons footprint = to_expolygons(initial.slices.surfaces);
            bool eligible = true;
            // Require stable geometry below and above too: never bridge a step or erase a top/bottom surface.
            for (size_t index = first - 1; index <= last + 1 && eligible; ++index) {
                const LayerRegion &region = *layers[index]->regions()[region_id];
                eligible = same_geometry(footprint, to_expolygons(region.slices.surfaces)) &&
                           same_geometry(layers[first]->lslices, layers[index]->lslices);
                if (index >= first && index <= last)
                    eligible = eligible && std::abs(layers[index]->height - grid_height) < EPSILON &&
                               can_merge_region(region, type);
            }
            if (!eligible) {
                ++first;
                continue;
            }

            LayerRegion &terminal = *layers[last]->regions()[region_id];
            ExtrusionEntityCollection saved_perimeters(std::move(terminal.perimeters));
            ExtrusionEntityCollection saved_thin_fills(std::move(terminal.thin_fills));
            const size_t saved_node_count = layers[last]->loop_nodes.size();
            SurfaceCollection fill;
            ExPolygons fill_no_overlap;
            terminal.make_perimeters(terminal.slices, {&terminal}, &fill, &fill_no_overlap,
                                     layers[last]->loop_nodes, height, layers[first - 1]);
            // Regenerating at the band height changes spacing; retain the original fine paths if thin areas appear.
            if (fill.empty() || !terminal.thin_fills.empty()) {
                terminal.perimeters.clear();
                terminal.thin_fills.clear();
                terminal.perimeters = std::move(saved_perimeters);
                terminal.thin_fills = std::move(saved_thin_fills);
                layers[last]->loop_nodes.resize(saved_node_count);
                ++first;
                continue;
            }
            for (Surface &surface : fill.surfaces) {
                surface.surface_type = type;
                surface.thickness = height;
                surface.thickness_layers = static_cast<unsigned short>(count);
            }
            terminal.fill_surfaces = std::move(fill);
            terminal.fill_expolygons = to_expolygons(terminal.fill_surfaces.surfaces);
            terminal.fill_no_overlap_expolygons = std::move(fill_no_overlap);
            for (size_t index = first; index < last; ++index) {
                LayerRegion &covered = *layers[index]->regions()[region_id];
                covered.perimeters.clear();
                covered.thin_fills.clear();
                covered.fill_surfaces.clear();
                covered.fills.clear();
            }
            ++merged_bands;
            covered_region_layers += count - 1;
            first = last + 1;
        }
    }
    BOOST_LOG_TRIVIAL(info) << "[MultiNozzle] whole-region bands=" << merged_bands
                            << ", covered region layers=" << covered_region_layers;
}

void PrintObject::prepare_infill()
{
    if (uses_multi_diameter_geometry(m_print->config()))
        this->make_perimeters();
    if (!this->set_started(posPrepareInfill))
        return;
    Diagnostics::fingerprint_layer_module(*this, Diagnostics::LayerModule::Infill, true, m_typed_slices);
    auto infill_prepare_performance = Diagnostics::performance("path.infill.prepare", *this);
    m_has_variable_section = false;
    // DEFINE_PERFORMANCE_TEST("Generating infill regions 25%");
    auto report_prepare_infill_stage = [this](int stage) {
        const std::string message = (
            boost::format("%1%: %2% / %3%")
            % L("Generating infill regions")
            % stage
            % 8
        ).str();
        m_print->set_status(25, message);
        BOOST_LOG_TRIVIAL(warning) << "[INFILL_PROGRESS] " << message;
    };
    report_prepare_infill_stage(1);
    if (m_typed_slices) {
        // To improve robustness of detect_surfaces_type() when reslicing (working with typed slices), see GH issue #7442.
        // The preceding step (perimeter generator) only modifies extra_perimeters and the extra perimeters are only used by
        // discover_vertical_shells() with more than a single region. If this step does not use Surface::extra_perimeters or
        // Surface::extra_perimeters is always zero, it is safe to reset to the untyped slices before re-runnning detect_surfaces_type().
        for (Layer* layer : m_layers) {
            layer->restore_untyped_slices_no_extra_perimeters();
            m_print->throw_if_canceled();
        }
    }

    // This will assign a type (top/bottom/internal) to $layerm->slices.
    // Then the classifcation of $layerm->slices is transfered onto
    // the $layerm->fill_surfaces by clipping $layerm->fill_surfaces
    // by the cummulative area of the previous $layerm->fill_surfaces.
    this->detect_surfaces_type();
    m_print->throw_if_canceled();

    // Decide what surfaces are to be filled.
    // Here the stTop / stBottomBridge / stBottom infill is turned to just stInternal if zero top / bottom infill layers are configured.
    // Also tiny stInternal surfaces are turned to stInternalSolid.
    report_prepare_infill_stage(2);
    BOOST_LOG_TRIVIAL(info) << "Preparing fill surfaces..." << log_memory_info();
    for (auto* layer : m_layers) {
        for (auto* region : layer->m_regions) {
            region->prepare_fill_surfaces();
            m_print->throw_if_canceled();
        }

        // Build connected components across sparse-infill-capable LayerRegions for the area test.
        // The actual region geometries and their process parameters stay unchanged.
        ExPolygons sparse_internal_components;
        if (layer->regions().size() > 1) {
            Polygons layer_internal;
            for (const LayerRegion *region : layer->regions()) {
                const double density = region->region().config().sparse_infill_density.value;
                if (density > 0. && fabs(density - 100.) >= EPSILON)
                    polygons_append(layer_internal, to_polygons(region->fill_surfaces.filter_by_type(stInternal)));
            }
            sparse_internal_components = closing_ex(layer_internal, float(SCALED_EPSILON));
        }

        for (LayerRegion *region : layer->m_regions) {
            region->classify_internal_fill_surfaces(sparse_internal_components);
            m_print->throw_if_canceled();
        }
    }

    debug_surfaces_type(m_print, this);

    // Add solid fills to ensure the shell vertical thickness.
    report_prepare_infill_stage(3);
    this->discover_vertical_shells();
    m_print->throw_if_canceled();

    // Debugging output.
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
    for (size_t region_id = 0; region_id < this->num_printing_regions(); ++region_id) {
        for (const Layer* layer : m_layers) {
            LayerRegion* layerm = layer->m_regions[region_id];
            layerm->export_region_slices_to_svg_debug("3_discover_vertical_shells-final");
            layerm->export_region_fill_surfaces_to_svg_debug("3_discover_vertical_shells-final");
        } // for each layer
    } // for each region
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

    // Debugging output.
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
    for (size_t region_id = 0; region_id < this->num_printing_regions(); ++region_id) {
        for (const Layer* layer : m_layers) {
            LayerRegion* layerm = layer->m_regions[region_id];
            layerm->export_region_slices_to_svg_debug("3_process_external_surfaces-final");
            layerm->export_region_fill_surfaces_to_svg_debug("3_process_external_surfaces-final");
        } // for each layer
    } // for each region
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

    // Detect, which fill surfaces are near external layers.
    // They will be split in internal and internal-solid surfaces.
    // The purpose is to add a configurable number of solid layers to support the TOP surfaces
    // and to add a configurable number of solid layers above the BOTTOM / BOTTOMBRIDGE surfaces
    // to close these surfaces reliably.
    // FIXME Vojtech: Is this a good place to add supporting infills below sloping perimeters?
    // Orca: Brought this function call before the process_external_surfaces, to allow bridges over holes to expand more than
    // one perimeter. Example of this is the bridge over the benchy lettering.
    report_prepare_infill_stage(4);
    this->discover_horizontal_shells();
    m_print->throw_if_canceled();

    debug_infill_surfaces_type(m_print, this, 0);
    // this will detect bridges and reverse bridges
    // and rearrange top/bottom/internal surfaces
    // It produces enlarged overlapping bridging areas.
    //
    // 1) stBottomBridge / stBottom infill is grown by 3mm and clipped by the total infill area. Bridges are detected. The areas may
    // overlap. 2) stTop is grown by 3mm and clipped by the grown bottom areas. The areas may overlap. 3) Clip the internal surfaces by the
    // grown top/bottom surfaces. 4) Merge surfaces with the same style. This will mostly get rid of the overlaps.
    // FIXME This does not likely merge surfaces, which are supported by a material with different colors, but same properties.
    report_prepare_infill_stage(5);
    this->process_external_surfaces();
    m_print->throw_if_canceled();

    debug_infill_surfaces_type(m_print, this, 1);
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
    for (size_t region_id = 0; region_id < this->num_printing_regions(); ++region_id) {
        for (const Layer* layer : m_layers) {
            LayerRegion* layerm = layer->m_regions[region_id];
            layerm->export_region_slices_to_svg_debug("7_discover_horizontal_shells-final");
            layerm->export_region_fill_surfaces_to_svg_debug("7_discover_horizontal_shells-final");
        } // for each layer
    } // for each region
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

    // Only active if config->infill_only_where_needed. This step trims the sparse infill,
    // so it acts as an internal support. It maintains all other infill types intact.
    // Here the internal surfaces and perimeters have to be supported by the sparse infill.
    // FIXME The surfaces are supported by a sparse infill, but the sparse infill is only as large as the area to support.
    // Likely the sparse infill will not be anchored correctly, so it will not work as intended.
    // Also one wishes the perimeters to be supported by a full infill.
    report_prepare_infill_stage(6);
    this->clip_fill_surfaces();
    m_print->throw_if_canceled();

    debug_infill_surfaces_type(m_print, this, 2);
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
    for (size_t region_id = 0; region_id < this->num_printing_regions(); ++region_id) {
        for (const Layer* layer : m_layers) {
            LayerRegion* layerm = layer->m_regions[region_id];
            layerm->export_region_slices_to_svg_debug("8_clip_surfaces-final");
            layerm->export_region_fill_surfaces_to_svg_debug("8_clip_surfaces-final");
        } // for each layer
    } // for each region
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

    // the following step needs to be done before combination because it may need
    // to remove only half of the combined infill
    report_prepare_infill_stage(7);
    this->bridge_over_infill();
    m_print->throw_if_canceled();

    detect_variable_section();
    m_print->throw_if_canceled();
    debug_infill_surfaces_type(m_print, this, 3);

    // combine fill surfaces to honor the "infill every N layers" option
    report_prepare_infill_stage(8);
    // Keep the fine surfaces intact for support and the multi-diameter fill planner.
    if (!m_print->uses_multi_diameter_execution())
        this->combine_infill();
    merge_multi_diameter_region_bands(*this);
    m_print->throw_if_canceled();
    debug_infill_surfaces_type(m_print, this, 4);

#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
    for (size_t region_id = 0; region_id < this->num_printing_regions(); ++region_id) {
        for (const Layer* layer : m_layers) {
            LayerRegion* layerm = layer->m_regions[region_id];
            layerm->export_region_slices_to_svg_debug("9_prepare_infill-final");
            layerm->export_region_fill_surfaces_to_svg_debug("9_prepare_infill-final");
        } // for each layer
    } // for each region
    for (const Layer* layer : m_layers) {
        layer->export_region_slices_to_svg_debug("9_prepare_infill-final");
        layer->export_region_fill_surfaces_to_svg_debug("9_prepare_infill-final");
    } // for each layertemp_region_config
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

    this->set_done(posPrepareInfill);
}

void PrintObject::infill()
{
    system_memory_stats(__FUNCTION__);
    PrintRegionConfig                           temp_region_config;
    const PrintObjectRegions::LayerRangeRegions layer_range = m_shared_regions->layer_ranges.front();
    auto                                        it          = layer_range.volume_regions.begin();
    temp_region_config                                      = it->region->config();
    if (m_config.overhang_optimization.value) {
        temp_region_config                      = it->region->config();
        PrintRegionConfig new_config            = temp_region_config;
        new_config.bottom_shell_thickness.value = BOTTOM_SHELL_THICKNESS;
        // new_config.bottom_shell_layers.value    = BOTTOM_SHELL_LAYERS;
        it->region->set_config(new_config);
    }

    // prerequisites
    this->prepare_infill();

    if (this->set_started(posInfill)) {
        Diagnostics::fingerprint_prepared_infill_if_needed(*this, m_typed_slices);
        auto infill_generate_performance = Diagnostics::performance("path.infill.generate", *this);
        // DEFINE_PERFORMANCE_TEST("Generating infill toolpath 35%");
        m_print->set_status(35, L("Generating infill toolpath"));
        const auto& adaptive_fill_octree = this->m_adaptive_fill_octrees.first;
        const auto& support_fill_octree  = this->m_adaptive_fill_octrees.second;

        BOOST_LOG_TRIVIAL(error) << "Filling layers in parallel - start";
        // Precompute the OpenVDB SDF and tensor field for FillField before parallel infill generation.
        this->m_field_sdf_grid.reset();
        {
            bool needs_field = false;
            for (size_t region_id = 0; region_id < this->num_printing_regions(); ++region_id) {
                if (this->printing_region(region_id).config().sparse_infill_pattern == ipField) {
                    needs_field = true;
                    break;
                }
            }
            if (needs_field) {
                BOOST_LOG_TRIVIAL(info) << "FillField: Computing OpenVDB SDF...";
                indexed_triangle_set its = this->model_object()->raw_indexed_triangle_set();
                its_transform(its, this->trafo_centered(), true);

                std::vector<openvdb::Vec3s> vdb_points;
                std::vector<openvdb::Vec3I> vdb_triangles;
                vdb_points.reserve(its.vertices.size());
                for (const auto& v : its.vertices)
                    vdb_points.emplace_back(v.x(), v.y(), v.z());
                vdb_triangles.reserve(its.indices.size());
                for (const auto& f : its.indices)
                    vdb_triangles.emplace_back(f[0], f[1], f[2]);
                std::vector<openvdb::Vec4I> vdb_quads;

                openvdb::initialize();

                if (!vdb_points.empty()) {
                    BoundingBox3Base<Vec3f> mesh_bb(its.vertices);

                    float size_x       = mesh_bb.max.x() - mesh_bb.min.x();
                    float size_y       = mesh_bb.max.y() - mesh_bb.min.y();
                    float size_z       = mesh_bb.max.z() - mesh_bb.min.z();
                    float max_size     = std::max({size_x, size_y, size_z});
                    float min_box_edge = std::min({size_x, size_y, size_z});
                    float gap          = (max_size > 60.0f) ? (max_size / 60.0f) : 1.0f;

                    const int MAX_TOTAL_POINTS = 40000;
                    int       est_nx           = 2 * (int) std::ceil(size_x * 0.5f / gap) + 1;
                    int       est_ny           = 2 * (int) std::ceil(size_y * 0.5f / gap) + 1;
                    int       est_nz           = 2 * (int) std::ceil(size_z * 0.5f / gap) + 1;
                    while (est_nx * est_ny * est_nz > MAX_TOTAL_POINTS) {
                        gap *= 1.2f;
                        est_nx = 2 * (int) std::ceil(size_x * 0.5f / gap) + 1;
                        est_ny = 2 * (int) std::ceil(size_y * 0.5f / gap) + 1;
                        est_nz = 2 * (int) std::ceil(size_z * 0.5f / gap) + 1;
                    }

                    float voxel_size = gap;
                    float half_diag  = std::sqrt(size_x * size_x + size_y * size_y + size_z * size_z) * 0.5f;
                    float band_width = std::ceil(half_diag / voxel_size) + 2.0f;

                    openvdb::math::Transform::Ptr xform =
                        openvdb::math::Transform::createLinearTransform(voxel_size);
                    auto grid = openvdb::tools::meshToSignedDistanceField<openvdb::FloatGrid>(
                        *xform, vdb_points, vdb_triangles, vdb_quads, band_width, band_width);

                    if (grid) {
                        openvdb::tools::GridSampler<openvdb::FloatGrid, openvdb::tools::BoxSampler> sampler(*grid);

                        float center_x = (mesh_bb.min.x() + mesh_bb.max.x()) * 0.5f;
                        float center_y = (mesh_bb.min.y() + mesh_bb.max.y()) * 0.5f;
                        float center_z = (mesh_bb.min.z() + mesh_bb.max.z()) * 0.5f;
                        int   half_nx  = (int) std::ceil(size_x * 0.5f / gap);
                        int   half_ny  = (int) std::ceil(size_y * 0.5f / gap);
                        int   half_nz  = (int) std::ceil(size_z * 0.5f / gap);
                        int   nx       = 2 * half_nx + 1;
                        int   ny       = 2 * half_ny + 1;
                        int   nz       = 2 * half_nz + 1;
                        float min_x    = center_x - half_nx * gap;
                        float min_y    = center_y - half_ny * gap;
                        float min_z    = center_z - half_nz * gap;

                        std::vector<float> sdf_grid(nx * ny * nz, 1.0f);
                        for (int i = 0; i < nx; ++i)
                            for (int j = 0; j < ny; ++j)
                                for (int k = 0; k < nz; ++k) {
                                    float x = min_x + i * gap;
                                    float y = min_y + j * gap;
                                    float z = min_z + k * gap;
                                    sdf_grid[i * ny * nz + j * nz + k] =
                                        sampler.wsSample(openvdb::Vec3R(x, y, z));
                                }

                        BOOST_LOG_TRIVIAL(info) << "FillField: SDF sampled (" << nx << "x" << ny << "x" << nz
                                                << "), computing tensor field...";

                        float surface_density  = 30.0f;
                        float interior_density = 5.0f;
                        float sw_factor        = 3.0f;
                        int   cell_type        = 0;
                        for (size_t region_id = 0; region_id < this->num_printing_regions(); ++region_id) {
                            const PrintRegionConfig& cfg = this->printing_region(region_id).config();
                            if (cfg.sparse_infill_pattern == ipField) {
                                interior_density = cfg.interior_coefficient.value;
                                surface_density  = cfg.surface_coefficient.value;
                                cell_type        = cfg.cell_type.value;
                                break;
                            }
                        }

                        const float density_scale_ref_mm = 60.0f;
                        float       box_density_scale    = std::sqrt(std::max(0.0f, min_box_edge) / density_scale_ref_mm);
                        box_density_scale                = std::max(0.35f, std::min(1.0f, box_density_scale));
                        interior_density                 = std::max(1.0f, std::min(99.0f, interior_density * box_density_scale));
                        surface_density                  = std::max(1.0f, std::min(99.0f, surface_density * box_density_scale));

                        FillTensorHandle field_tensor_handle = FillTensor_Create(cell_type);
                        if (field_tensor_handle) {
                            FillTensor_SetParams(field_tensor_handle, surface_density, interior_density, sw_factor);

                            int ret = FillTensor_SetFieldAndCompute(field_tensor_handle, sdf_grid.data(), nx, ny, nz, gap,
                                                                    min_x, min_y, min_z);
                            if (ret != 0) {
                                FillTensor_Destroy(field_tensor_handle);
                                BOOST_LOG_TRIVIAL(error) << "FillField: Tensor field computation failed.";
                            } else {
                                this->m_field_sdf_grid = std::shared_ptr<void>(
                                    field_tensor_handle, [](void* p) {
                                        if (p)
                                            FillTensor_Destroy(p);
                                    });
                            }
                        }
                    }
                }
            }
        }
        tbb::parallel_for(tbb::blocked_range<size_t>(0, m_layers.size()),
                          [this, &adaptive_fill_octree = adaptive_fill_octree,
                           &support_fill_octree = support_fill_octree](const tbb::blocked_range<size_t>& range) {
                              for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++layer_idx) {
                                  m_print->throw_if_canceled();
                                  m_layers[layer_idx]->make_fills(adaptive_fill_octree.get(), support_fill_octree.get(),
                                                                  this->center_offset(), this->m_lightning_generator.get());
                              }
                          });
        m_print->throw_if_canceled();
        BOOST_LOG_TRIVIAL(error) << "Filling layers in parallel - end";
        /*  we could free memory now, but this would make this step not idempotent
        ### $_->fill_surfaces->clear for map @{$_->regions}, @{$object->layers};
        */
        this->set_done(posInfill);

        debug_infills(m_print, this);
    }
    if (m_config.overhang_optimization.value) {
        const PrintObjectRegions::LayerRangeRegions layer_range = m_shared_regions->layer_ranges.front();
        auto                                        it          = layer_range.volume_regions.begin();
        it->region->set_config(temp_region_config);
    }
    system_memory_stats(__FUNCTION__);
}

void PrintObject::ironing()
{
    if (this->set_started(posIroning)) {
        auto infill_ironing_performance = Diagnostics::performance("path.infill.ironing", *this);
        BOOST_LOG_TRIVIAL(debug) << "Ironing in parallel - start";
        tbb::parallel_for(
            // Ironing starting with layer 0 to support ironing all surfaces.
            tbb::blocked_range<size_t>(0, m_layers.size()), [this](const tbb::blocked_range<size_t>& range) {
                for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++layer_idx) {
                    m_print->throw_if_canceled();
                    m_layers[layer_idx]->make_ironing();
                }
            });
        m_print->throw_if_canceled();
        BOOST_LOG_TRIVIAL(debug) << "Ironing in parallel - end";
        Diagnostics::fingerprint_layer_module(*this, Diagnostics::LayerModule::Infill, false, m_typed_slices);
        this->set_done(posIroning);
    }
}

void PrintObject::rebuild_lockedzag_infill_after_skin_replan()
{
    rebuild_lockedzag_layers(m_layers);
}

void PrintObject::rebuild_lockedzag_layers(const LayerPtrs& layers)
{
    Diagnostics::fingerprint_layer_module(*this, Diagnostics::LayerModule::Infill, true, m_typed_slices, true);
    auto infill_rebuild_performance = Diagnostics::performance("path.infill.rebuild", *this);
    // make_fills replaces the model's extrusion roots and their owned ZAA plans.
    // Mark dependent milestones stale BEFORE replacement so cancellation cannot
    // leave partially rebuilt paths advertised as simplified/planned. The worker
    // is already inside Print's replan stage: normal invalidate_step would cancel
    // it and invalidate the very density tables currently being applied.
    this->invalidate_steps_without_cancel({posSimplifyInfill, posZaaPathPlan});
    const bool generating = this->set_started(posInfill);
    // ZAA work-item/path pointers are local to build_zaa_path_plans_flattened;
    // the persistent layer-geometry index remains valid because slices did not
    // change. Ordinary support roots and their simplification state are untouched.
    const auto& adaptive_fill_octree = this->m_adaptive_fill_octrees.first;
    const auto& support_fill_octree  = this->m_adaptive_fill_octrees.second;

    tbb::parallel_for(
        tbb::blocked_range<size_t>(0, layers.size()),
        [this, &layers, &adaptive_fill_octree, &support_fill_octree](const tbb::blocked_range<size_t>& range) {
            for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++layer_idx) {
                m_print->throw_if_canceled();
                layers[layer_idx]->make_fills(adaptive_fill_octree.get(), support_fill_octree.get(), this->center_offset(), this->m_lightning_generator.get());
            }
        }
    );
    m_print->throw_if_canceled();
    if (generating) this->set_done(posInfill);

    const bool ironing = this->set_started(posIroning);
    tbb::parallel_for(
        tbb::blocked_range<size_t>(0, layers.size()),
        [this, &layers](const tbb::blocked_range<size_t>& range) {
            for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++layer_idx) {
                m_print->throw_if_canceled();
                layers[layer_idx]->make_ironing();
            }
        }
    );
    m_print->throw_if_canceled();
    if (ironing) this->set_done(posIroning);
    Diagnostics::fingerprint_layer_module(*this, Diagnostics::LayerModule::Infill, false, m_typed_slices, true);
}

// BBS
void PrintObject::clear_overhangs_for_lift()
{
    if (!m_shared_object) {
        for (Layer* l : m_layers) {
            l->loverhangs.clear();
            l->loverhangs_bbox.reset();
        }
    }
}

static const float g_min_overhang_percent_for_lift = 0.3f;

void PrintObject::detect_overhangs_for_lift(bool report_status)
{
    if (this->set_started(posDetectOverhangsForLift)) {
        // DEFINE_PERFORMANCE_TEST("Detect overhangs for auto-lift 71%");
        if (report_status)
            m_print->set_status(71, L("Detect overhangs for auto-lift"));

        this->clear_overhangs_for_lift();

        // m_layers contains only model layers; raft layers only offset Layer::id().
        tbb::parallel_for(tbb::blocked_range<size_t>(0, this->layer_count()), [this](const tbb::blocked_range<size_t>& range) {
            for (size_t layer_id = range.begin(); layer_id < range.end(); ++layer_id) {
                m_print->throw_if_canceled();
                Layer& layer = *m_layers[layer_id];
                if (layer.lower_layer == nullptr)
                    continue;
                const Layer& lower_layer = *layer.lower_layer;

                // Use the same effective Flow as each region's external walls.
                std::map<coord_t, ExPolygons> regions_by_width;
                for (const LayerRegion* region : layer.regions()) {
                    if (!region->slices.empty())
                        append(regions_by_width[region->flow(frExternalPerimeter).scaled_width()],
                               to_expolygons(region->slices.surfaces));
                }

                ExPolygons overhangs;
                for (const auto& width_regions : regions_by_width) {
                    const coordf_t line_width = width_regions.first;
                    const coordf_t min_overlap = line_width * g_min_overhang_percent_for_lift;
                    // Any material below may provide support. Smooth the whole-layer geometry
                    // before clipping ownership, so material boundaries do not erase narrow strips.
                    ExPolygons region_overhangs = diff_ex(layer.lslices, offset_ex(lower_layer.lslices, min_overlap));
                    region_overhangs = offset2_ex(region_overhangs, -0.1f * line_width, 0.1f * line_width);
                    if (regions_by_width.size() > 1)
                        region_overhangs = intersection_ex(region_overhangs, union_ex(width_regions.second));
                    append(overhangs, std::move(region_overhangs));
                }
                layer.loverhangs = regions_by_width.size() > 1 ? union_ex(overhangs) : std::move(overhangs);
                layer.loverhangs_bbox = get_extents(layer.loverhangs);
            }
        });

        this->set_done(posDetectOverhangsForLift);
    }
}

bool PrintObject::uses_unmodulated_support_geometry() const
{
    for (const Layer *layer : m_layers)
        for (const LayerRegion *region : layer->regions())
            if (region->perimeter_path_modulation_v2_applied && !region->unmodulated_raw_slices.empty())
                return true;
    return false;
}

void PrintObject::generate_support_material()
{
    system_memory_stats(__FUNCTION__);

    if (this->set_started(posSupportMaterial)) {
        this->clear_support_layers();
        m_cache_support_necessary = SupportNecessaryType::NoNeedSupp;

        // The controlled model route generates owned support from the final
        // model geometry and resolved task materials during plan construction.
        // Do not create old support geometry with unresolved default filaments.
        if (MultiDiameter::uses_support_merge_plan(*this)) {
            this->set_done(posSupportMaterial);
            return;
        }

        // Match the reference Perimeter Path V2 behavior: color recesses are
        // not model overhangs. Keep the generated walls/fills, but use original
        // slices while checking support necessity and generating supports.
        struct LayerGeometryBackup {
            Layer *layer;
            ExPolygons slices;
            ExPolygons extrudable_slices;
            std::vector<BoundingBox> bboxes;
            ExPolygons lift_overhangs;
            BoundingBox lift_overhangs_bbox;
            bool replace_geometry;
        };
        struct RegionGeometryBackup {
            LayerRegion *region;
            SurfaceCollection slices;
            ExPolygons raw_slices;
            SurfaceCollection fill_surfaces;
            bool modulation_applied;
            bool replace_geometry;
        };
        std::vector<LayerGeometryBackup> layer_backups;
        std::vector<RegionGeometryBackup> region_backups;
        const bool typed_slices_backup = m_typed_slices;
        bool geometry_swapped = false;
        auto restore_geometry = [&]() {
            if (!geometry_swapped)
                return;
            for (RegionGeometryBackup &backup : region_backups) {
                backup.region->slices = std::move(backup.slices);
                backup.region->raw_slices = std::move(backup.raw_slices);
                backup.region->fill_surfaces = std::move(backup.fill_surfaces);
                backup.region->perimeter_path_modulation_v2_applied = backup.modulation_applied;
            }
            for (LayerGeometryBackup &backup : layer_backups) {
                backup.layer->lslices = std::move(backup.slices);
                backup.layer->lslices_extrudable = std::move(backup.extrudable_slices);
                backup.layer->lslices_bboxes = std::move(backup.bboxes);
                // Support may be invalidated without invalidating auto-lift.
                // Preserve the latter's cache even when its next run is skipped.
                backup.layer->loverhangs = std::move(backup.lift_overhangs);
                backup.layer->loverhangs_bbox = backup.lift_overhangs_bbox;
            }
            m_typed_slices = typed_slices_backup;
            geometry_swapped = false;
        };
        ScopeGuard restore_geometry_guard(restore_geometry);
        if (this->uses_unmodulated_support_geometry()) {
            // Copy only geometry that remains an input to classification/support.
            // Displaced slices are moved after all potentially throwing backup
            // allocations, and restored by the same guard on success or cancel.
            layer_backups.reserve(m_layers.size());
            for (Layer *layer : m_layers) {
                bool layer_changed = false;
                for (LayerRegion *region : layer->regions()) {
                    const bool changed = region->perimeter_path_modulation_v2_applied && !region->unmodulated_raw_slices.empty();
                    layer_changed |= changed;
                    region_backups.push_back({region,
                        changed ? SurfaceCollection{} : region->slices,
                        changed ? ExPolygons{} : region->raw_slices,
                        region->fill_surfaces, region->perimeter_path_modulation_v2_applied, changed});
                }
                layer_backups.push_back({layer,
                    layer_changed ? ExPolygons{} : layer->lslices,
                    layer->lslices_extrudable,
                    layer_changed ? std::vector<BoundingBox>{} : layer->lslices_bboxes,
                    layer->loverhangs, layer->loverhangs_bbox, layer_changed});
            }
            for (RegionGeometryBackup& backup : region_backups) {
                if (backup.replace_geometry) {
                    backup.slices.surfaces.swap(backup.region->slices.surfaces);
                    backup.raw_slices.swap(backup.region->raw_slices);
                }
            }
            for (LayerGeometryBackup& backup : layer_backups) {
                if (backup.replace_geometry) {
                    backup.slices.swap(backup.layer->lslices);
                    backup.bboxes.swap(backup.layer->lslices_bboxes);
                }
            }
            geometry_swapped = true;
            for (Layer *layer : m_layers) {
                m_print->throw_if_canceled();
                bool layer_changed = false;
                for (LayerRegion *region : layer->regions()) {
                    if (!region->perimeter_path_modulation_v2_applied || region->unmodulated_raw_slices.empty())
                        continue;
                    region->slices.set(region->unmodulated_raw_slices, stInternal);
                    region->raw_slices = region->unmodulated_raw_slices;
                    region->perimeter_path_modulation_v2_applied = false;
                    layer_changed = true;
                }
                if (layer_changed) {
                    layer->make_slices();
                    layer->lslices_bboxes.clear();
                    for (const ExPolygon &slice : layer->lslices)
                        layer->lslices_bboxes.emplace_back(get_extents(slice));
                }
            }
            this->detect_surfaces_type();
            // Classification recreates fill surfaces without the bridge angles
            // and solid-infill decisions prepared earlier. Retain those only
            // where they overlap the newly classified support geometry.
            for (const RegionGeometryBackup &backup : region_backups) {
                Surfaces support_fills;
                for (const Surface &surface : backup.region->fill_surfaces.surfaces) {
                    if (surface.surface_type != stBottomBridge && surface.surface_type != stInternal) {
                        support_fills.push_back(surface);
                        continue;
                    }
                    ExPolygons remaining{surface.expolygon};
                    for (const Surface &previous : backup.fill_surfaces.surfaces) {
                        const bool retain_bridge = surface.surface_type == stBottomBridge &&
                            previous.surface_type == stBottomBridge && std::isfinite(previous.bridge_angle) &&
                            previous.bridge_angle >= 0.;
                        const bool retain_solid = surface.surface_type == stInternal &&
                            previous.surface_type == stInternalSolid;
                        if (!retain_bridge && !retain_solid)
                            continue;
                        ExPolygons overlap = intersection_ex(remaining, ExPolygons{previous.expolygon});
                        if (overlap.empty())
                            continue;
                        surfaces_append(support_fills, overlap, previous);
                        remaining = diff_ex(remaining, overlap);
                        if (remaining.empty())
                            break;
                    }
                    surfaces_append(support_fills, remaining, surface);
                }
                backup.region->fill_surfaces.surfaces = std::move(support_fills);
            }
        }

        const bool generate_material = (m_config.enable_support.value && m_layers.size() > 1) || (this->has_raft() && !m_layers.empty());
        const bool generate_model_support = generate_material && this->has_support();
        // The necessity check clears support layers, so run it before generating a raft.
        if (!generate_model_support && !m_print->get_no_check_flag() && !m_print->config().machine_is_belt) {
            // DEFINE_PERFORMANCE_TEST("Checking support necessity 50%");
            m_print->set_status(50, L("Checking support necessity"));
            typedef std::chrono::high_resolution_clock           clock_;
            typedef std::chrono::duration<double, std::ratio<1>> second_;
            std::chrono::time_point<clock_>                      t0{clock_::now()};

            SupportNecessaryType sntype = this->is_support_necessary();
            m_print->throw_if_canceled();

            m_cache_support_necessary = sntype;

            double duration{std::chrono::duration_cast<second_>(clock_::now() - t0).count()};
            BOOST_LOG_TRIVIAL(info) << std::fixed << std::setprecision(0) << "is_support_necessary takes " << duration << " secs.";

            if (m_cache_support_necessary != NoNeedSupp) {
                std::map<SupportNecessaryType, std::string> reasons = {{SharpTail, L("floating regions")},
                                                                       {Cantilever, L("floating cantilever")},
                                                                       {LargeOverhang, L("large overhangs")},
                                                                       {Bridge, L("bridge overhangs")}};
                std::string                                 warning_message =
                    Slic3r::format(L("It seems object %s has %s. Please re-orient the object or enable support generation."),
                                   this->model_object()->name, reasons[m_cache_support_necessary]);
                this->step_add_warning(posSupportMaterial, PrintStateBase::WarningLevel::NON_CRITICAL, warning_message,
                                       PrintStateBase::SlicingNeedSupportOn, "enable_support");
            }
        }

        if (generate_material) {
            // DEFINE_PERFORMANCE_TEST("Generating support 50%");
            m_print->set_status(50, L("Generating support"));

            this->_generate_support_material();
            m_print->throw_if_canceled();
        }
        restore_geometry();
        m_support_receiver_metadata_collected = m_print->should_collect_support_receiver_metadata();
        this->set_done(posSupportMaterial);
    }

#if 0
    // Printing without supports. Empty layer means some objects or object parts are levitating,
    // therefore they cannot be printed without supports.
    for (const Layer *layer : m_layers)
        if (layer->empty())
            throw Slic3r::SlicingError("Levitating objects cannot be printed without supports.");
#endif
    system_memory_stats(__FUNCTION__);
}

void PrintObject::estimate_curled_extrusions()
{
    if (this->set_started(posEstimateCurledExtrusions)) {
        if (std::any_of(this->print()->m_print_regions.begin(), this->print()->m_print_regions.end(),
                        [](const PrintRegion* region) {
                            const auto &values = region->config().enable_overhang_speed.values;
                            return std::any_of(values.begin(), values.end(), [](unsigned char value) { return value != 0; });
                        })) {
            // SupportSpotsGenerator::Params params{this->print()->m_config.filament_type.values,
            //                                      float(this->print()->default_object_config().inner_wall_acceleration.getFloat()),
            //                                      this->config().raft_layers.getInt(), this->config().brim_type.value,
            //                                      float(this->config().brim_width.getFloat())};
            // SupportSpotsGenerator::estimate_malformations(this->layers(), params);
            m_print->throw_if_canceled();

            debug_estimate_curled_extrusions(m_print, this);
        }
        // this->set_done(posEstimateCurledExtrusions);
    }
}

void PrintObject::simplify_extrusion_path()
{
    if (this->set_started(posSimplifyPath)) {
        // DEFINE_PERFORMANCE_TEST("Optimizing toolpath1 75%");
        m_print->set_status(75, L("Optimizing toolpath"));
        BOOST_LOG_TRIVIAL(debug) << "Simplify extrusion path of object in parallel - start";
        // BBS: infill and walls
        tbb::parallel_for(tbb::blocked_range<size_t>(0, m_layers.size()), [this](const tbb::blocked_range<size_t>& range) {
            for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++layer_idx) {
                m_print->throw_if_canceled();
                m_layers[layer_idx]->simplify_wall_extrusion_path();
            }
        });
        m_print->throw_if_canceled();
        BOOST_LOG_TRIVIAL(debug) << "Simplify wall extrusion path of object in parallel - end";
        this->set_done(posSimplifyPath);
    }

    if (this->set_started(posSimplifyInfill)) {
        // DEFINE_PERFORMANCE_TEST("Optimizing toolpath2 75%");
        m_print->set_status(75, L("Optimizing toolpath"));
        BOOST_LOG_TRIVIAL(debug) << "Simplify infill extrusion path of object in parallel - start";
        // BBS: infills
        tbb::parallel_for(tbb::blocked_range<size_t>(0, m_layers.size()), [this](const tbb::blocked_range<size_t>& range) {
            for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++layer_idx) {
                m_print->throw_if_canceled();
                m_layers[layer_idx]->simplify_infill_extrusion_path();
            }
        });
        m_print->throw_if_canceled();
        BOOST_LOG_TRIVIAL(debug) << "Simplify infill extrusion path of object in parallel - end";
        this->set_done(posSimplifyInfill);
    }

    if (get_shared_support_object() != nullptr) {
        // Only the representative may mutate shared native roots.
        if (this->set_started(posSimplifySupportPath)) this->set_done(posSimplifySupportPath);
    } else if (this->set_started(posSimplifySupportPath)) {
        // BBS: share same progress
        // DEFINE_PERFORMANCE_TEST("Optimizing toolpath3 75%");
        m_print->set_status(75, L("Optimizing toolpath"));
        BOOST_LOG_TRIVIAL(debug) << "Simplify extrusion path of support in parallel - start";
        tbb::parallel_for(tbb::blocked_range<size_t>(0, m_support_layers.size()), [this](const tbb::blocked_range<size_t>& range) {
            for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++layer_idx) {
                m_print->throw_if_canceled();
                m_support_layers[layer_idx]->simplify_support_extrusion_path();
            }
        });
        m_print->throw_if_canceled();
        BOOST_LOG_TRIVIAL(debug) << "Simplify extrusion path of support in parallel - end";
        this->set_done(posSimplifySupportPath);
    }
}

size_t PrintObject::zaa_path_plan_sample_count() const
{
    // Shared followers alias their representative's Layer and ExtrusionPath
    // storage, so those samples must be counted and resolved exactly once.
    if (!this->zaa_slice_decision().is_supported() || m_shared_object != nullptr)
        return 0;

    size_t total_samples = 0;
    for (const Layer *layer : m_layers) {
        this->m_print->throw_if_canceled();
        const ZaaLayerGeometry *layer_geometry = this->zaa_layer_geometry(*layer);
        if (layer_geometry == nullptr)
            throw LogicError(_u8L("Supported ZAA object is missing layer geometry during path planning"));
        if (!layer_geometry->uses_zaa_offset_plane())
            continue;

        std::vector<const ExtrusionPath *> candidates;
        for (const LayerRegion *region : layer->regions()) {
            collect_zaa_candidate_paths(region->perimeters, candidates);
            collect_zaa_candidate_paths(region->fills, candidates);
        }
        for (const ExtrusionPath *path : candidates) {
            this->m_print->throw_if_canceled();
            const size_t path_samples = zaa_path_sample_count(*path, ZAA_MAX_SAMPLE_SPACING_MM);
            if (path_samples > std::numeric_limits<size_t>::max() - total_samples)
                throw InvalidArgument(_u8L("ZAA flattened sample count overflow"));
            total_samples += path_samples;
        }
    }
    return total_samples;
}

void PrintObject::build_zaa_path_plans_flattened(const ZaaPathPlanningProgress *progress)
{
    if (!this->set_started(posZaaPathPlan))
        return;

    if (!this->zaa_slice_decision().is_supported()) {
        this->set_done(posZaaPathPlan);
        return;
    }
    // The representative precedes its followers in Print's shared-object
    // selection order and owns their aliased path storage.
    if (m_shared_object != nullptr) {
        this->m_print->throw_if_canceled();
        if (!m_shared_object->is_step_done(posZaaPathPlan))
            throw LogicError(_u8L("ZAA shared path planning representative is not complete"));
        this->set_done(posZaaPathPlan);
        return;
    }

    std::vector<ZaaPathPlanWorkItem> work_items;
    for (Layer *layer : m_layers) {
        const ZaaLayerGeometry *layer_geometry = this->zaa_layer_geometry(*layer);
        if (layer_geometry == nullptr)
            throw LogicError(_u8L("Supported ZAA object is missing layer geometry during path planning"));
        if (!layer_geometry->uses_zaa_offset_plane())
            continue;

        std::vector<ExtrusionPath *> candidates;
        for (LayerRegion *region : layer->regions()) {
            collect_zaa_candidate_paths(region->perimeters, candidates);
            collect_zaa_candidate_paths(region->fills, candidates);
        }
        for (ExtrusionPath *path : candidates) {
            work_items.emplace_back();
            ZaaPathPlanWorkItem &work_item = work_items.back();
            work_item.target = path;
            work_item.request.source_path = path;
            work_item.request.layer_geometry = layer_geometry;
            work_item.request.layer_print_z_mm = layer->print_z;
            work_item.request.minimize_perimeter_height_angle_degrees = m_config.zaa_wall_lowering_min_slope.value;
        }
    }

    if (work_items.empty()) {
        this->m_print->throw_if_canceled();
        this->set_done(posZaaPathPlan);
        return;
    }

    std::unordered_set<ExtrusionPath *> unique_targets;
    unique_targets.reserve(work_items.size());
    for (const ZaaPathPlanWorkItem &work_item : work_items) {
        if (work_item.target == nullptr || !unique_targets.emplace(work_item.target).second)
            throw LogicError(_u8L("ZAA flattened planning requires unique non-null target paths"));
    }

    TriangleMesh query_mesh = this->model_object()->raw_mesh();
    query_mesh.transform(this->trafo_centered(), true);
    const AABBMesh query_aabb(query_mesh);
    std::vector<ZaaPathPlanRequest> requests;
    requests.reserve(work_items.size());
    for (ZaaPathPlanWorkItem &work_item : work_items) {
        work_item.request.query_mesh = &query_aabb;
        requests.emplace_back(work_item.request);
    }

    ZaaPathPlanBatchCallbacks callbacks;
    callbacks.throw_if_canceled = [this]() { this->m_print->throw_if_canceled(); };
    if (progress != nullptr && *progress)
        callbacks.samples_resolved = [progress](size_t count) { progress->advance_samples(count); };

    std::vector<ZaaPathPlanResult> results = build_zaa_path_plans(requests, &callbacks);
    if (results.size() != work_items.size())
        throw LogicError(_u8L("ZAA flattened planning returned an unexpected result count"));
    for (const ZaaPathPlanResult &result : results) {
        if (result.is_spatial() != (result.path3 != nullptr))
            throw LogicError(_u8L("ZAA flattened planning returned an incomplete spatial result"));
    }

    this->m_print->throw_if_canceled();
    size_t exchanged_count = 0;
    for (; exchanged_count < work_items.size(); ++exchanged_count)
        results[exchanged_count].exchange_with(*work_items[exchanged_count].target);

    const auto rollback = [&]() noexcept {
        while (exchanged_count > 0) {
            --exchanged_count;
            results[exchanged_count].exchange_with(*work_items[exchanged_count].target);
        }
    };
    try {
        this->set_done(posZaaPathPlan);
    } catch (...) {
        if (!this->is_step_done(posZaaPathPlan))
            rollback();
        throw;
    }
    if (!this->is_step_done(posZaaPathPlan)) {
        rollback();
        this->m_print->throw_if_canceled();
        throw LogicError(_u8L("ZAA path planning state was invalidated during publication"));
    }
}

std::pair<FillAdaptive::OctreePtr, FillAdaptive::OctreePtr> PrintObject::prepare_adaptive_infill_data(
    const std::vector<std::pair<const Surface*, float>>& surfaces_w_bottom_z) const
{
    using namespace FillAdaptive;

    auto [adaptive_line_spacing, support_line_spacing] = adaptive_fill_line_spacing(*this);
    if ((adaptive_line_spacing == 0. && support_line_spacing == 0.) || this->layers().empty())
        return std::make_pair(OctreePtr(), OctreePtr());

    indexed_triangle_set mesh = this->model_object()->raw_indexed_triangle_set();
    // Rotate mesh and build octree on it with axis-aligned (standart base) cubes.
    auto to_octree = transform_to_octree().toRotationMatrix();
    its_transform(mesh, to_octree * this->trafo_centered(), true);

    // Triangulate internal bridging surfaces.
    std::vector<std::vector<Vec3d>> overhangs(std::max(surfaces_w_bottom_z.size(), size_t(1)));
    // ^ make sure vector is not empty, even with no briding surfaces we still want to build the adaptive trees later, some continue normally
    tbb::parallel_for(tbb::blocked_range<int>(0, surfaces_w_bottom_z.size()),
                      [this, &to_octree, &overhangs, &surfaces_w_bottom_z](const tbb::blocked_range<int>& range) {
                          PRINT_OBJECT_TIME_LIMIT_MILLIS(PRINT_OBJECT_TIME_LIMIT_DEFAULT);
                          for (int surface_idx = range.begin(); surface_idx < range.end(); ++surface_idx) {
                              std::vector<Vec3d>& out = overhangs[surface_idx];
                              m_print->throw_if_canceled();
                              append(out, triangulate_expolygon_3d(surfaces_w_bottom_z[surface_idx].first->expolygon,
                                                                   surfaces_w_bottom_z[surface_idx].second));
                              for (Vec3d& p : out)
                                  p = (to_octree * p).eval();
                          }
                      });
    // and gather them.
    for (size_t i = 1; i < overhangs.size(); ++i)
        append(overhangs.front(), std::move(overhangs[i]));

    return std::make_pair(adaptive_line_spacing ? build_octree(mesh, overhangs.front(), adaptive_line_spacing, false) : OctreePtr(),
                          support_line_spacing ? build_octree(mesh, overhangs.front(), support_line_spacing, true) : OctreePtr());
}

FillLightning::GeneratorPtr PrintObject::prepare_lightning_infill_data()
{
    bool has_lightning_infill = false;
    for (size_t region_id = 0; region_id < this->num_printing_regions(); ++region_id)
        if (const PrintRegionConfig& config = this->printing_region(region_id).config();
            config.sparse_infill_density > 0 && config.sparse_infill_pattern == ipLightning) {
            has_lightning_infill = true;
            break;
        }

    return has_lightning_infill ? FillLightning::build_generator(std::as_const(*this), [this]() -> void { this->throw_if_canceled(); }) :
                                  FillLightning::GeneratorPtr();
}

void PrintObject::clear_layers()
{
    m_has_variable_section = false;
    m_support_risk_analysis.reset();
    m_independent_island_analysis.reset();
    this->clear_local_z_plan();
    if (!m_shared_object) {
        for (Layer* l : m_layers)
            delete l;
        m_layers.clear();
    }
}

Layer* PrintObject::add_layer(int id, coordf_t height, coordf_t print_z, coordf_t slice_z, float outer_perimeter_width)
{
    m_layers.emplace_back(new Layer(id, this, height, print_z, slice_z, outer_perimeter_width));
    return m_layers.back();
}

const SupportLayer* PrintObject::get_support_layer_at_printz(coordf_t print_z, coordf_t epsilon) const
{
    coordf_t limit = print_z - epsilon;
    auto     it    = Slic3r::lower_bound_by_predicate(m_support_layers.begin(), m_support_layers.end(),
                                                      [limit](const SupportLayer* layer) { return layer->print_z < limit; });
    return (it == m_support_layers.end() || (*it)->print_z > print_z + epsilon) ? nullptr : *it;
}

SupportLayer* PrintObject::get_support_layer_at_printz(coordf_t print_z, coordf_t epsilon)
{
    return const_cast<SupportLayer*>(std::as_const(*this).get_support_layer_at_printz(print_z, epsilon));
}

void PrintObject::clear_support_layers()
{
    m_support_receiver_metadata_collected = false;
    m_support_risk_analysis.reset();
    if (get_shared_support_object() == nullptr) {
        for (SupportLayer* l : m_support_layers)
            delete l;
        m_support_layers.clear();
        for (auto l : m_layers) {
            l->sharp_tails.clear();
            l->sharp_tails_height.clear();
            l->cantilevers.clear();
        }
    }
}

std::shared_ptr<TreeSupportData> PrintObject::alloc_tree_support_preview_cache()
{
    if (!m_tree_support_preview_cache) {
        // const coordf_t layer_height = m_config.layer_height.value;
        const coordf_t xy_distance = m_config.support_object_xy_distance.value;
        // const double angle = m_config.tree_support_branch_angle.value * M_PI / 180.;
        // const coordf_t max_move_distance
        //     = (angle < M_PI / 2) ? (coordf_t)(tan(angle) * layer_height) : std::numeric_limits<coordf_t>::max();
        // const coordf_t radius_sample_resolution = g_config_tree_support_collision_resolution;

        m_tree_support_preview_cache = std::make_shared<TreeSupportData>(*this, xy_distance, g_config_tree_support_collision_resolution);
    }

    return m_tree_support_preview_cache;
}

SupportLayer* PrintObject::add_tree_support_layer(int id, coordf_t height, coordf_t print_z, coordf_t slice_z)
{
    m_support_layers.emplace_back(new SupportLayer(id, 0, this, height, print_z, slice_z));
    m_support_layers.back()->support_type = stInnerTree;
    return m_support_layers.back();
}

SupportLayer* PrintObject::add_support_layer(int id, int interface_id, coordf_t height, coordf_t print_z)
{
    m_support_layers.emplace_back(new SupportLayer(id, interface_id, this, height, print_z, -1));
    return m_support_layers.back();
}

SupportLayerPtrs::iterator PrintObject::insert_support_layer(
    SupportLayerPtrs::iterator pos, size_t id, size_t interface_id, coordf_t height, coordf_t print_z, coordf_t slice_z)
{
    return m_support_layers.insert(pos, new SupportLayer(id, interface_id, this, height, print_z, slice_z));
}

// Called by Print::apply().
// This method only accepts PrintObjectConfig and PrintRegionConfig option keys.
bool PrintObject::invalidate_state_by_config_options(const ConfigOptionResolver&             old_config,
                                                     const ConfigOptionResolver&             new_config,
                                                     const std::vector<t_config_option_key>& opt_keys)
{
    if (opt_keys.empty())
        return false;

    std::vector<PrintObjectStep> steps;
    bool                         invalidated = false;
    auto has_interlocking_beam = [](const ConfigOptionResolver& config) {
        const auto* interlocking_beam = config.option<ConfigOptionBool>("interlocking_beam");
        return interlocking_beam != nullptr && interlocking_beam->value;
    };
    const bool interlocking_beam_enabled = m_config.interlocking_beam.value ||
                                            has_interlocking_beam(old_config) || has_interlocking_beam(new_config);
    for (const t_config_option_key& opt_key : opt_keys) {
        const bool role_filament_changed = opt_key == "wall_filament" ||
                                           opt_key == "sparse_infill_filament" ||
                                           opt_key == "solid_infill_filament";
        if (opt_key == "enable_island_detection") {
            // Cancel export before resetting results consumed by G-code generation.
            // On enable, the common process barrier recovers broad analysis from raw slices.
            invalidated |= m_print->invalidate_step(psGCodeExport);
            m_independent_island_analysis.reset();
            m_support_risk_analysis.reset();
        } else if (opt_key == "island_acceleration_multiplier") {
            invalidated |= m_print->invalidate_step(psGCodeExport);
        } else if (opt_key == "zaa_enabled" || opt_key == "zaa_slice_plane_offset" ||
            (opt_key == "seam_slope_type" && m_config.zaa_enabled.value)) {
            steps.emplace_back(posSlice);
        } else if (role_filament_changed && interlocking_beam_enabled) {
            steps.emplace_back(posSlice);
        } else if (opt_key == "brim_width" || opt_key == "brim_object_gap" || opt_key == "brim_type" || opt_key == "brim_ears_max_angle" ||
            opt_key == "brim_ears_detection_length"
            // BBS: brim generation depends on printing speed
            || opt_key == "outer_wall_speed" || opt_key == "small_perimeter_speed" || opt_key == "small_perimeter_threshold" ||
            opt_key == "sparse_infill_speed" || opt_key == "inner_wall_speed" || opt_key == "support_speed" ||
            opt_key == "internal_solid_infill_speed" || opt_key == "top_surface_speed") {
            // Brim is printed below supports, support invalidates brim and skirt.
            steps.emplace_back(posSupportMaterial);
            if (opt_key == "brim_type") {
                const auto* old_brim_type = old_config.option<ConfigOptionEnum<BrimType>>(opt_key);
                const auto* new_brim_type = new_config.option<ConfigOptionEnum<BrimType>>(opt_key);
                // BBS: When switch to manual brim, the object must have brim, then re-generate perimeter
                // to make the wall order of first layer to be outer-first
                if (old_brim_type->value == btOuterOnly || new_brim_type->value == btOuterOnly)
                    steps.emplace_back(posPerimeters);
            }
        } else if (opt_key == "wall_loops" || opt_key == "alternate_extra_wall" || opt_key == "top_one_wall_type" ||
                   opt_key == "min_width_top_surface" || opt_key == "only_one_wall_first_layer" ||
                   opt_key == "extra_perimeters_on_overhangs" || opt_key == "detect_overhang_wall" ||
                   opt_key == "initial_layer_line_width" || opt_key == "inner_wall_line_width" || opt_key == "infill_wall_overlap" ||
                   opt_key == "top_bottom_infill_wall_overlap" || opt_key == "external_infill_margin" || opt_key == "seam_gap" ||
                   opt_key == "role_based_wipe_speed" || opt_key == "wipe_on_loops" || opt_key == "wipe_speed") {
            steps.emplace_back(posPerimeters);
        } else if (opt_key == "small_area_infill_flow_compensation" || opt_key == "small_area_infill_flow_compensation_model") {
            steps.emplace_back(posSlice);
        } else if (opt_key == "gap_infill_speed" || opt_key == "filter_out_gap_fill") {
            // Return true if gap-fill speed has changed from zero value to non-zero or from non-zero value to zero.
            auto is_gap_fill_changed_state_due_to_speed = [&opt_key, &old_config, &new_config]() -> bool {
                if (opt_key == "gap_infill_speed") {
                    const auto* old_gap_fill_speed = old_config.option<ConfigOptionFloat>(opt_key);
                    const auto* new_gap_fill_speed = new_config.option<ConfigOptionFloat>(opt_key);
                    assert(old_gap_fill_speed && new_gap_fill_speed);
                    return (old_gap_fill_speed->value > 0.f && new_gap_fill_speed->value == 0.f) ||
                           (old_gap_fill_speed->value == 0.f && new_gap_fill_speed->value > 0.f);
                }
                return false;
            };

            // Filtering of unprintable regions in multi-material segmentation depends on if gap-fill is enabled or not.
            // So step posSlice is invalidated when gap-fill was enabled/disabled by option "filter_out_gap_fill" or by
            // changing "gap_infill_speed" to force recomputation of the multi-material segmentation.
            if (this->is_mm_painted() &&
                (opt_key == "filter_out_gap_fill" && (opt_key == "gap_infill_speed" && is_gap_fill_changed_state_due_to_speed())))
                steps.emplace_back(posSlice);
            steps.emplace_back(posPerimeters);
        } else if (opt_key == "layer_height" || opt_key == "mmu_segmented_region_max_width" ||
                   opt_key == "mmu_segmented_region_interlocking_depth" || opt_key == "raft_layers" || opt_key == "raft_contact_distance" ||
                   opt_key == "slice_closing_radius" || opt_key == "slicing_mode" || opt_key == "slowdown_for_curled_perimeters" ||
                   opt_key == "make_overhang_printable" || opt_key == "make_overhang_printable_angle" ||
                   opt_key == "make_overhang_printable_hole_size" || opt_key == "interlocking_beam" ||
                   opt_key == "interlocking_orientation" || opt_key == "interlocking_beam_layer_count" || opt_key == "interlocking_depth" ||
                   opt_key == "interlocking_boundary_avoidance" || opt_key == "interlocking_beam_width") {
            steps.emplace_back(posSlice);
        } else if (opt_key == "elefant_foot_compensation" || opt_key == "elefant_foot_compensation_layers" ||
                   opt_key == "support_top_z_distance" || opt_key == "support_bottom_z_distance" || opt_key == "xy_hole_compensation" ||
                   opt_key == "xy_contour_compensation"
                   // BBS: [Arthur] the following params affect bottomBridge surface type detection
                   || opt_key == "support_type" || opt_key == "bridge_no_support" || opt_key == "max_bridge_length" ||
                   opt_key == "support_interface_top_layers" || opt_key == "support_critical_regions_only" ||
                   opt_key == "hole_to_polyhole" || opt_key == "hole_to_polyhole_threshold" || opt_key == "hole_to_polyhole_twisted") {
            steps.emplace_back(posSlice);
        } else if (opt_key == "enable_support") {
            steps.emplace_back(posSupportMaterial);
            if (m_config.support_top_z_distance == 0.) {
                // Enabling / disabling supports while soluble support interface is enabled.
                // This changes the bridging logic (bridging enabled without supports, disabled with supports).
                // Reset everything.
                // See GH #1482 for details.
                steps.emplace_back(posSlice);
            }
        } else if (opt_key == "support_type" || opt_key == "support_angle" || opt_key == "support_on_build_plate_only" ||
                   opt_key == "support_critical_regions_only" || opt_key == "support_remove_small_overhang" ||
                   opt_key == "enforce_support_layers" || opt_key == "support_filament" || opt_key == "support_line_width" ||
                   opt_key == "support_interface_top_layers" || opt_key == "support_interface_bottom_layers" ||
                   opt_key == "support_interface_pattern" || opt_key == "support_interface_min_area" ||
                   opt_key == "support_interface_loop_pattern" || opt_key == "support_interface_filament" ||
                   opt_key == "support_interface_not_for_body" || opt_key == "support_interface_spacing" ||
                   opt_key == "support_bottom_interface_spacing" // BBS
                   || opt_key == "support_base_pattern" || opt_key == "support_base_pattern_tree" || opt_key == "support_style" ||
                   opt_key == "support_object_xy_distance" || opt_key == "support_object_first_layer_gap" ||
                   opt_key == "support_base_pattern_spacing" || opt_key == "support_expansion" || opt_key == "ironing_support_layer" ||
                   opt_key == "tree_hybrid_cross_height"
                   //|| opt_key == "independent_support_layer_height" // BBS
                   || opt_key == "support_threshold_angle" || opt_key == "raft_expansion" || opt_key == "raft_first_layer_density" ||
                   opt_key == "raft_first_layer_expansion" || opt_key == "bridge_no_support" || opt_key == "max_bridge_length" ||
                   opt_key == "initial_layer_line_width" || opt_key == "tree_support_adaptive_layer_height" ||
                   opt_key == "tree_support_auto_brim" || opt_key == "tree_support_brim_width" || opt_key == "tree_support_top_rate" ||
                   opt_key == "tree_support_branch_distance" || opt_key == "tree_support_branch_distance_organic" ||
                   opt_key == "tree_support_tip_diameter" || opt_key == "tree_support_branch_diameter" ||
                   opt_key == "tree_support_branch_diameter_organic" || opt_key == "tree_support_branch_diameter_angle" ||
                   opt_key == "tree_support_branch_diameter_double_wall" || opt_key == "tree_support_branch_angle" ||
                   opt_key == "tree_support_branch_angle_organic" || opt_key == "tree_support_angle_slow" ||
                   opt_key == "tree_support_organic_validate_repair" ||
                   opt_key == "tree_support_wall_count" || opt_key == "tree_support_wall_count_tree") {
            steps.emplace_back(posSupportMaterial);
        } else if (opt_key == "bottom_shell_layers" || opt_key == "top_shell_layers" ||
                   opt_key == "top_color_penetration_layers" || opt_key == "bottom_color_penetration_layers") {
            steps.emplace_back(posSlice);
#if (0)
            const auto* old_shell_layers = old_config.option<ConfigOptionInt>(opt_key);
            const auto* new_shell_layers = new_config.option<ConfigOptionInt>(opt_key);
            assert(old_shell_layers && new_shell_layers);

            bool value_changed = (old_shell_layers->value == 0 && new_shell_layers->value > 0) ||
                                 (old_shell_layers->value > 0 && new_shell_layers->value == 0);

            if (value_changed && this->object_extruders().size() > 1) {
                steps.emplace_back(posSlice);
            } else if (m_print->config().spiral_mode && opt_key == "bottom_shell_layers") {
                // Changing the number of bottom layers when a spiral vase is enabled requires re-slicing the object again.
                // Otherwise, holes in the bottom layers could be filled, as is reported in GH #5528.
                steps.emplace_back(posSlice);
            }
#endif
        } else if (opt_key == "interface_shells" || opt_key == "infill_combination" || opt_key == "bottom_shell_thickness" ||
                   opt_key == "top_shell_thickness" || opt_key == "minimum_sparse_infill_area" || opt_key == "sparse_infill_filament" ||
                   opt_key == "solid_infill_filament" || opt_key == "sparse_infill_line_width" || opt_key == "infill_direction" ||
                   opt_key == "solid_infill_direction" || opt_key == "rotate_solid_infill_direction" ||
                   opt_key == "ensure_vertical_shell_thickness" ||
                   opt_key == "bridge_angle"
                   // BBS
                   || opt_key == "bridge_density") {
            steps.emplace_back(posPrepareInfill);
        } else if (opt_key == "zaa_wall_lowering_min_slope") {
            steps.emplace_back(posPerimeters);
        } else if (opt_key == "zaa_lock_top_surface_fill_direction" || opt_key == "top_surface_pattern" || opt_key == "bottom_surface_pattern" || opt_key == "internal_solid_infill_pattern" ||
                   opt_key == "external_fill_link_max_length" || opt_key == "infill_anchor" || opt_key == "infill_anchor_max" ||
                   opt_key == "top_surface_line_width" || opt_key == "initial_layer_line_width" ||
                   opt_key == "infill_lock_depth" || opt_key == "skin_infill_depth" ||
                   opt_key == "skin_infill_density" || opt_key == "skeleton_infill_density" ||
                   opt_key == "minimum_skeleton_infill_density" ||
                   opt_key == "skin_infill_line_width" || opt_key == "skeleton_infill_line_width" ||
                   opt_key == "locked_skin_infill_pattern" || opt_key == "locked_skeleton_infill_pattern" ||
                   opt_key == "detect_narrow_internal_solid_infill" || opt_key == "detect_floating_vertical_shell") {
            steps.emplace_back(posInfill);
        } else if (opt_key == "sparse_infill_pattern") {
            steps.emplace_back(posPrepareInfill);
        } else if (opt_key == "sparse_infill_density") {
            // One likely wants to reslice only when switching between zero infill to simulate boolean difference (subtracting volumes),
            // normal infill and 100% (solid) infill.
            const auto* old_density = old_config.option<ConfigOptionPercent>(opt_key);
            const auto* new_density = new_config.option<ConfigOptionPercent>(opt_key);
            assert(old_density && new_density);
            // FIXME Vojtech is not quite sure about the 100% here, maybe it is not needed.
            if (is_approx(old_density->value, 0.) || is_approx(old_density->value, 100.) || is_approx(new_density->value, 0.) ||
                is_approx(new_density->value, 100.))
                steps.emplace_back(posPerimeters);
            steps.emplace_back(posPrepareInfill);
        } else if (opt_key == "internal_solid_infill_line_width") {
            // This value is used for calculating perimeter - infill overlap, thus perimeters need to be recalculated.
            steps.emplace_back(posPerimeters);
            steps.emplace_back(posPrepareInfill);
        } else if (opt_key == "outer_wall_line_width" || opt_key == "wall_filament" || opt_key == "fuzzy_skin" ||
                   opt_key == "fuzzy_skin_thickness" || opt_key == "fuzzy_skin_point_distance" || opt_key == "fuzzy_skin_first_layer" ||
                   opt_key == "fuzzy_skin_mode" || opt_key == "fuzzy_skin_noise_type" || opt_key == "fuzzy_skin_scale" ||
                   opt_key == "fuzzy_skin_octaves" || opt_key == "fuzzy_skin_persistence" || opt_key == "detect_overhang_wall" ||
                   opt_key == "overhang_reverse" || opt_key == "overhang_reverse_internal_only" ||
                   opt_key == "overhang_reverse_threshold" ||
                   opt_key == "wall_direction"
                   // BBS
                   || opt_key == "enable_overhang_speed" || opt_key == "detect_thin_wall" || opt_key == "precise_outer_wall" ||
                   opt_key == "wall_wall_overlap" ||
                   opt_key == "overhang_speed_classic") {
            steps.emplace_back(posPerimeters);
            steps.emplace_back(posSupportMaterial);
            // Adaptive layer widths are frozen in the prepared slice plan.
            // Wall filament selects the nozzle used to resolve that width.
            if ((opt_key == "outer_wall_line_width" || opt_key == "wall_filament") &&
                (m_config.overhang_optimization.value ||
                 (has_nozzle_type_parameters(m_print->config()) && multi_nozzle_diameter_mode_enabled(m_print->config()))))
                steps.emplace_back(posSlice);
        } else if (opt_key == "bridge_flow" || opt_key == "internal_bridge_flow") {
            if (m_config.support_top_z_distance > 0.) {
                // Only invalidate due to bridging if bridging is enabled.
                // If later "support_top_z_distance" is modified, the complete PrintObject is invalidated anyway.
                steps.emplace_back(posPerimeters);
                steps.emplace_back(posInfill);
                steps.emplace_back(posSupportMaterial);
            }
        } else if (opt_key == "wall_generator" || opt_key == "wall_transition_length" || opt_key == "wall_transition_filter_deviation" ||
                   opt_key == "wall_transition_angle" || opt_key == "wall_distribution_count" || opt_key == "min_feature_size" ||
                   opt_key == "min_length_factor" || opt_key == "min_bead_width") {
            steps.emplace_back(posSlice);
        } else if (opt_key == "bridge_speed" || opt_key == "internal_bridge_speed") {
            // Floating shells with distinct regional bridge speeds need separate fill paths.
            if (m_config.detect_narrow_internal_solid_infill && m_config.detect_floating_vertical_shell &&
                m_shared_regions && num_printing_regions() > 1)
                steps.emplace_back(posInfill);
            else
                invalidated |= m_print->invalidate_step(psGCodeExport);
        } else if (opt_key == "seam_position" || opt_key == "seam_slope_type" || opt_key == "seam_slope_conditional" ||
                   opt_key == "scarf_angle_threshold" || opt_key == "scarf_overhang_threshold" || opt_key == "scarf_joint_speed" ||
                   opt_key == "scarf_joint_flow_ratio" || opt_key == "seam_slope_start_height" || opt_key == "seam_slope_entire_loop" ||
                   opt_key == "seam_slope_min_length" || opt_key == "seam_slope_steps" || opt_key == "seam_slope_inner_walls" ||
                   opt_key == "support_speed" || opt_key == "support_interface_speed" || opt_key == "smooth_speed_discontinuity_area" ||
                   opt_key == "smooth_coefficient" || opt_key == "overhang_1_4_speed" || opt_key == "overhang_2_4_speed" ||
                   opt_key == "overhang_3_4_speed" || opt_key == "overhang_4_4_speed" || opt_key == "overhang_totally_speed" ||
                   opt_key == "outer_wall_speed" ||
                   opt_key == "small_perimeter_speed" || opt_key == "small_perimeter_threshold" || opt_key == "sparse_infill_speed" ||
                   opt_key == "inner_wall_speed" || opt_key == "internal_solid_infill_speed" || opt_key == "top_surface_speed" ||
                   opt_key == "vertical_shell_speed" ||
                   opt_key == "bed_mesh_min" || opt_key == "bed_mesh_max" || opt_key == "adaptive_bed_mesh_margin" ||
                   opt_key == "bed_mesh_probe_distance") {
            invalidated |= m_print->invalidate_step(psGCodeExport);
        } else if (opt_key == "skeleton_wipe_line_width") {
            invalidated |= m_print->invalidate_step(psWipeTower);
            invalidated |= m_print->invalidate_step(psGCodeExport);
        } else if (
               opt_key == "flush_into_infill"
            || opt_key == "flush_into_objects"
            || opt_key == "flush_into_support"
            || opt_key == "flush_into_skeleton") {
            // All objects share a transition demand: removing support on one
            // object changes the model-density requirement on its neighbours.
            m_print->clear_lockedzag_skin_infill_depths();
            for (PrintObject* object : m_print->objects())
                invalidated |= object->invalidate_step(posPrepareInfill);
            invalidated |= m_print->invalidate_step(psWipeTower);
            invalidated |= m_print->invalidate_step(psGCodeExport);
        } else {
            // for legacy, if we can't handle this option let's invalidate all steps
            this->invalidate_all_steps();
            invalidated = true;
        }
    }

    sort_remove_duplicates(steps);
    for (PrintObjectStep step : steps)
        invalidated |= this->invalidate_step(step);
    return invalidated;
}

void PrintObject::invalidate_slice_cache_preserving_zaa_state()
{
    if (!m_prepared_layer_schedule || !m_zaa_slice_decision || !m_zaa_slice_decision->is_supported())
        throw LogicError(_u8L("Preserving the ZAA slice state requires a frozen Supported decision"));

    PreparedLayerSchedule  schedule = std::move(*m_prepared_layer_schedule);
    ZaaObjectSliceDecision decision = std::move(*m_zaa_slice_decision);
    m_zaa_layer_geometry_index_by_layer.clear();

    this->invalidate_step(posSlice);
    this->clear_support_layers();
    this->clear_layers();
    this->update_slicing_parameters();

    m_prepared_layer_schedule = std::move(schedule);
    m_zaa_slice_decision      = std::move(decision);
}

bool PrintObject::invalidate_step(PrintObjectStep step)
{
    m_support_risk_analysis.reset();
    bool invalidated = Inherited::invalidate_step(step);
    if (step == posPrepareInfill || step == posPerimeters || step == posSlice)
        m_has_variable_section = false;

    // propagate to dependent steps
    if (step == posPerimeters) {
        invalidated |= this->invalidate_steps(
            {posPrepareInfill, posInfill, posIroning, posSimplifyPath, posSimplifyInfill, posZaaPathPlan, posDetectOverhangsForLift});
        invalidated |= m_print->invalidate_steps({psSkirtBrim});
    } else if (step == posPrepareInfill) {
        // Multi-diameter infill classification can rebuild walls at an accumulated band height.
        // Recreate the fine-grid walls before classifying again, without recursing through dependencies.
        if (has_nozzle_type_parameters(m_print->config()) &&
            multi_nozzle_diameter_mode_enabled(m_print->config())) {
            invalidated |= Inherited::invalidate_step(posPerimeters);
            invalidated |= m_print->invalidate_steps({psSkirtBrim});
        }
        // Surface classification also rebuilds the region slices used for auto-lift ownership.
        invalidated |= this->invalidate_steps(
            {posInfill, posIroning, posSimplifyPath, posSimplifyInfill, posZaaPathPlan, posDetectOverhangsForLift});
    } else if (step == posInfill) {
        invalidated |= this->invalidate_steps({posIroning, posSimplifyInfill, posZaaPathPlan});
        invalidated |= m_print->invalidate_steps({psSkirtBrim});
    } else if (step == posSlice) {
        m_independent_island_analysis.reset();
        this->reset_zaa_slice_state();
        invalidated |= this->invalidate_steps(
            {posPerimeters, posPrepareInfill, posInfill, posIroning, posSupportMaterial, posSimplifyPath, posSimplifyInfill,
             posSimplifySupportPath, posZaaPathPlan, posDetectOverhangsForLift});
        invalidated |= m_print->invalidate_steps({psSkirtBrim});
        m_slicing_params.valid = false;
    } else if (step == posSupportMaterial) {
        // Tree support also writes layer.loverhangs; restore the auto-lift result afterwards.
        invalidated |= this->invalidate_steps({posSimplifySupportPath, posZaaPathPlan, posDetectOverhangsForLift});
        invalidated |= m_print->invalidate_steps({psSkirtBrim});
        m_slicing_params.valid = false;
    }

    // Wipe tower depends on the ordering of extruders, which in turn depends on everything.
    // It also decides about what the flush_into_infill / wipe_into_object / flush_into_support / flush_into_skeleton features will do,
    // and that too depends on many of the settings.
    invalidated |= m_print->invalidate_step(psWipeTower);
    // Invalidate G-code export in any case.
    invalidated |= m_print->invalidate_step(psGCodeExport);
    return invalidated;
}

bool PrintObject::invalidate_all_steps()
{
    // First call the "invalidate" functions, which may cancel background processing.
    bool result = Inherited::invalidate_all_steps() | m_print->invalidate_all_steps();
    m_has_variable_section = false;
    m_support_risk_analysis.reset();
    m_independent_island_analysis.reset();
    // Then reset some of the depending values.
    m_slicing_params.valid = false;
    this->reset_zaa_slice_state();
    return result;
}

// This function analyzes slices of a region (SurfaceCollection slices).
// Each region slice (instance of Surface) is analyzed, whether it is supported or whether it is the top surface.
// Initially all slices are of type stInternal.
// Slices are compared against the top / bottom slices and regions and classified to the following groups:
// stTop          - Part of a region, which is not covered by any upper layer. This surface will be filled with a top solid infill.
// stBottomBridge - Part of a region, which is not fully supported, but it hangs in the air, or it hangs losely on a support or a raft.
// stBottom       - Part of a region, which is not supported by the same region, but it is supported either by another region, or by a
// soluble interface layer. stInternal     - Part of a region, which is supported by the same region type. If a part of a region is of
// stBottom and stTop, the stBottom wins.
void PrintObject::detect_surfaces_type()
{
    BOOST_LOG_TRIVIAL(info) << "Detecting solid surfaces..." << log_memory_info();

    // Interface shells: the intersecting parts are treated as self standing objects supporting each other.
    // Each of the objects will have a full number of top / bottom layers, even if these top / bottom layers
    // are completely hidden inside a collective body of intersecting parts.
    // This is useful if one of the parts is to be dissolved, or if it is transparent and the internal shells
    // should be visible.
    bool   spiral_mode      = this->print()->config().spiral_mode.value;
    bool   interface_shells = !spiral_mode && m_config.interface_shells.value;
    size_t num_layers       = spiral_mode ? std::min(size_t(this->printing_region(0).config().bottom_shell_layers), m_layers.size()) :
                                            m_layers.size();

    for (size_t region_id = 0; region_id < this->num_printing_regions(); ++region_id) {
        BOOST_LOG_TRIVIAL(debug) << "Detecting solid surfaces for region " << region_id << " in parallel - start";
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
        for (Layer* layer : m_layers)
            layer->m_regions[region_id]->export_region_fill_surfaces_to_svg_debug("1_detect_surfaces_type-initial");
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

        // If interface shells are allowed, the region->surfaces cannot be overwritten as they may be used by other threads.
        // Cache the result of the following parallel_loop.
        std::vector<Surfaces> surfaces_new;
        if (interface_shells)
            surfaces_new.assign(num_layers, Surfaces());

        tbb::parallel_for(
            tbb::blocked_range<size_t>(
                0,
                spiral_mode ?
                    // In spiral vase mode, reserve the last layer for the top surface if more than 1 layer is planned for the vase bottom.
                    ((num_layers > 1) ? num_layers - 1 : num_layers) :
                    // In non-spiral vase mode, go over all layers.
                    m_layers.size()),
            [this, spiral_mode, region_id, interface_shells, &surfaces_new](const tbb::blocked_range<size_t>& range) {
                // If we have soluble support material, don't bridge. The overhang will be squished against a soluble layer separating
                // the support from the print.
                // BBS: the above logic only applys for normal(auto) support. Complete logic:
                // 1. has support, top z distance=0 (soluble material), auto support
                // 2. for normal(auto), bridge_no_support is off
                // 3. for tree(auto), interface top layers=0, max bridge length=0, support_critical_regions_only=false (only in this way the
                // bridge is fully supported)
                bool bottom_is_fully_supported = this->has_support() && m_config.support_top_z_distance.value == 0 &&
                                                 is_auto(m_config.support_type.value);
                if (m_config.support_type.value == stNormalAuto)
                    bottom_is_fully_supported &= !m_config.bridge_no_support.value;
                else if (m_config.support_type.value == stTreeAuto) {
                    bottom_is_fully_supported &= (m_config.support_interface_top_layers.value > 0 &&
                                                  m_config.max_bridge_length.value == 0 &&
                                                  m_config.support_critical_regions_only.value == false);
                }
                SurfaceType surface_type_bottom_other = bottom_is_fully_supported ? stBottom : stBottomBridge;
                for (size_t idx_layer = range.begin(); idx_layer < range.end(); ++idx_layer) {
                    m_print->throw_if_canceled();
                    // BOOST_LOG_TRIVIAL(trace) << "Detecting solid surfaces for region " << region_id << " and layer " << layer->print_z;
                    Layer*       layer  = m_layers[idx_layer];
                    LayerRegion* layerm = layer->m_regions[region_id];
                    // comparison happens against the *full* slices (considering all regions)
                    // unless internal shells are requested
                    Layer* upper_layer = (idx_layer + 1 < this->layer_count()) ? m_layers[idx_layer + 1] : nullptr;
                    Layer* lower_layer = (idx_layer > 0) ? m_layers[idx_layer - 1] : nullptr;
                    // collapse very narrow parts (using the safety offset in the diff is not enough)
                    float offset = layerm->flow(frExternalPerimeter).scaled_width() / 10.f;

                    ExPolygons layerm_slices_surfaces = to_expolygons(layerm->slices.surfaces);
                    // no_perimeter_full_bridge allow to put bridges where there are nothing, hence adding area to slice, that's why we need
                    // to start from the result of PerimeterGenerator.
                    if (layerm->region().config().counterbore_hole_bridging.value == chbFilled) {
                        layerm_slices_surfaces = union_ex(layerm_slices_surfaces, to_expolygons(layerm->fill_surfaces.surfaces));
                    }

                    bool detect_top    = spiral_mode || layerm->region().config().top_shell_layers;
                    bool detect_bottom = spiral_mode || layerm->region().config().bottom_shell_layers;

                    // find top surfaces (difference between current surfaces
                    // of current layer and upper one)
                    Surfaces top;
                    if (detect_top) {
                        if (upper_layer) {
                            ExPolygons upper_slices = interface_shells ?
                                                          diff_ex(layerm_slices_surfaces,
                                                                  upper_layer->m_regions[region_id]->slices.surfaces,
                                                                  ApplySafetyOffset::Yes) :
                                                          diff_ex(layerm_slices_surfaces, upper_layer->lslices, ApplySafetyOffset::Yes);
                            surfaces_append(top, opening_ex(upper_slices, offset), stTop);
                        } else {
                            // if no upper layer, all surfaces of this one are solid
                            // we clone surfaces because we're going to clear the slices collection
                            top = layerm->slices.surfaces;
                            for (Surface& surface : top)
                                surface.surface_type = stTop;
                        }
                    }

                    // Find bottom surfaces (difference between current surfaces of current layer and lower one).
                    Surfaces bottom;
                    if (detect_bottom) {
                        if (lower_layer) {
#if 0
                            //FIXME Why is this branch failing t\multi.t ?
                            Polygons lower_slices = interface_shells ?
                                to_polygons(lower_layer->get_region(region_id)->slices.surfaces) :
                                to_polygons(lower_layer->slices);
                            surfaces_append(bottom,
                                opening_ex(diff(layerm_slices_surfaces, lower_slices, true), offset),
                                surface_type_bottom_other);
#else
                            // Any surface lying on the void is a true bottom bridge (an overhang)
                            surfaces_append(bottom,
                                            opening_ex(diff_ex(layerm_slices_surfaces, lower_layer->lslices, ApplySafetyOffset::Yes),
                                                       offset),
                                            surface_type_bottom_other);
                            // if user requested internal shells, we need to identify surfaces
                            // lying on other slices not belonging to this region
                            if (interface_shells) {
                                // non-bridging bottom surfaces: any part of this layer lying
                                // on something else, excluding those lying on our own region
                                surfaces_append(bottom,
                                                opening_ex(diff_ex(intersection(layerm_slices_surfaces, lower_layer->lslices), // supported
                                                                   lower_layer->m_regions[region_id]->slices.surfaces,
                                                                   ApplySafetyOffset::Yes),
                                                           offset),
                                                stBottom);
                            }
#endif
                        } else {
                            // if no lower layer, all surfaces of this one are solid
                            // we clone surfaces because we're going to clear the slices collection
                            bottom = layerm->slices.surfaces;
                            for (Surface& surface : bottom)
                                surface.surface_type = stBottom;
                        }
                    }

                    // now, if the object contained a thin membrane, we could have overlapping bottom
                    // and top surfaces; let's do an intersection to discover them and consider them
                    // as bottom surfaces (to allow for bridge detection)
                    if (!top.empty() && !bottom.empty()) {
                        const auto cracks = intersection_ex(top, bottom);
                        if (!cracks.empty()) {
                            // Small-crack refinement below is expensive (roughly O(cracks * bottom_surfaces)).
                            // Skip it on pathological layers to avoid long stalls.
                            constexpr size_t kMaxSmallCrackRefineWork = 300000;
                            const bool run_small_crack_refine = lower_layer && (cracks.size() * bottom.size() <= kMaxSmallCrackRefineWork);
                            if (run_small_crack_refine) { // Only detect small cracks for non-first layer, because first layer should always
                                                          // be bottom
                                const float small_crack_threshold = -layerm->flow(frExternalPerimeter).scaled_width() * 1.5;

                                const auto all_ring_bounds = [](const ExPolygon& polygon) {
                                    BoundingBox bounds = get_extents<true>(polygon.contour.points);
                                    for (const Polygon& hole : polygon.holes)
                                        bounds.merge(get_extents<true>(hole.points));
                                    return bounds;
                                };
                                std::vector<BoundingBox> bottom_boxes;
                                for (const auto& crack : cracks) {
                                    if (bottom.empty())
                                        break;
                                    if (offset_ex(crack, small_crack_threshold).empty()) {
                                        // For small cracks, if it's part of a large bottom surface, then it should be added to bottom as well
                                        const double min_bottom_area = 2. * crack.area();
                                        if (bottom_boxes.empty()) {
                                            bottom_boxes.reserve(bottom.size());
                                            for (const Surface& b : bottom)
                                                bottom_boxes.push_back(all_ring_bounds(b.expolygon));
                                        }
                                        const auto crack_box = all_ring_bounds(crack);
                                        std::optional<bool> empty_without_clip;
                                        if (std::any_of(bottom.begin(), bottom.end(), [&](const Surface& s) {
                                                const auto& se = s.expolygon;
                                                if (!(se.area() > min_bottom_area))
                                                    return false;
                                                const auto& se_box = bottom_boxes[&s - bottom.data()];
                                                bool crack_minus_bottom_is_empty;
                                                if (crack_box.defined && se_box.defined && !crack_box.overlap(se_box)) {
                                                    // Clipper may discard a degenerate crack even when the bottom is disjoint.
                                                    // Use the same overload with an empty clip to preserve the original emptiness test.
                                                    // Cache only that boolean for the other disjoint bottoms tested against this crack.
                                                    // The ExPolygon/ExPolygon overload leaves the clip unexpanded. If it starts applying
                                                    // the safety offset, the bounds check must account for it.
                                                    if (!empty_without_clip.has_value())
                                                        empty_without_clip = diff_ex(crack, ExPolygon{}, ApplySafetyOffset::Yes).empty();
                                                    crack_minus_bottom_is_empty = *empty_without_clip;
                                                } else {
                                                    // Use the actual bottom when the bounds touch, overlap, or are undefined.
                                                    crack_minus_bottom_is_empty = diff_ex(crack, se, ApplySafetyOffset::Yes).empty();
                                                }
                                                if (!crack_minus_bottom_is_empty)
                                                    return false;

                                                const bool bottom_has_wide_remainder =
                                                    !offset_ex(diff_ex(se, crack), small_crack_threshold).empty();
                                                return bottom_has_wide_remainder;
                                            }))
                                            continue;

                                        // Crack too small, leave it as part of the top surface, remove it from bottom surfaces
                                        const ExPolygons expanded_crack = offset_ex(crack, -small_crack_threshold);
                                        Surfaces bot_tmp;
                                        bot_tmp.reserve(bottom.size());
                                        for (const Surface& b : bottom)
                                            surfaces_append(bot_tmp, diff_ex(b.expolygon, expanded_crack), b.surface_type);
                                        bottom = std::move(bot_tmp);
                                        bottom_boxes.clear();
                                    }
                                }
                            }

                            Polygons top_polygons = to_polygons(std::move(top));
                            top.clear();
                            surfaces_append(top, diff_ex(top_polygons, bottom), stTop);
                        }
                    }

#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                    {
                        static int                                                           iRun = 0;
                        std::vector<std::pair<Slic3r::ExPolygons, SVG::ExPolygonAttributes>> expolygons_with_attributes;
                        expolygons_with_attributes.emplace_back(std::make_pair(union_ex(top), SVG::ExPolygonAttributes("green")));
                        expolygons_with_attributes.emplace_back(std::make_pair(union_ex(bottom), SVG::ExPolygonAttributes("brown")));
                        expolygons_with_attributes.emplace_back(
                            std::make_pair(to_expolygons(layerm->slices.surfaces), SVG::ExPolygonAttributes("black")));
                        SVG::export_expolygons(debug_out_path("1_detect_surfaces_type_%d_region%d-layer_%f.svg", iRun++, region_id,
                                                              layer->print_z)
                                                   .c_str(),
                                               expolygons_with_attributes);
                    }
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

                    // save surfaces to layer
                    Surfaces& surfaces_out = interface_shells ? surfaces_new[idx_layer] : layerm->slices.surfaces;
                    Surfaces  surfaces_backup;
                    if (!interface_shells) {
                        surfaces_backup = std::move(surfaces_out);
                        surfaces_out.clear();
                    }
                    // const Surfaces &surfaces_prev = interface_shells ? layerm->slices.surfaces : surfaces_backup;
                    const ExPolygons& surfaces_prev_expolys = interface_shells ? layerm_slices_surfaces : to_expolygons(surfaces_backup);

                    // find internal surfaces (difference between top/bottom surfaces and others)
                    {
                        Polygons topbottom = to_polygons(top);
                        polygons_append(topbottom, to_polygons(bottom));
                        surfaces_append(surfaces_out, diff_ex(surfaces_prev_expolys, topbottom), stInternal);
                    }

                    surfaces_append(surfaces_out, std::move(top));
                    surfaces_append(surfaces_out, std::move(bottom));

                //            Slic3r::debugf "  layer %d has %d bottom, %d top and %d internal surfaces\n",
                //                $layerm->layer->id, scalar(@bottom), scalar(@top), scalar(@internal) if $Slic3r::debug;

#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                    layerm->export_region_slices_to_svg_debug("detect_surfaces_type-final");
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */
                }
            }); // for each layer of a region
        m_print->throw_if_canceled();

        if (interface_shells) {
            // Move surfaces_new to layerm->slices.surfaces
            for (size_t idx_layer = 0; idx_layer < num_layers; ++idx_layer)
                m_layers[idx_layer]->m_regions[region_id]->slices.surfaces = std::move(surfaces_new[idx_layer]);
        }

        if (spiral_mode) {
            if (num_layers > 1)
                // Turn the last bottom layer infill to a top infill, so it will be extruded with a proper pattern.
                m_layers[num_layers - 1]->m_regions[region_id]->slices.set_type(stTop);
            for (size_t i = num_layers; i < m_layers.size(); ++i)
                m_layers[i]->m_regions[region_id]->slices.set_type(stInternal);
        }

        BOOST_LOG_TRIVIAL(debug) << "Detecting solid surfaces for region " << region_id << " - clipping in parallel - start";
        // Fill in layerm->fill_surfaces by trimming the layerm->slices by the cummulative layerm->fill_surfaces.
        tbb::parallel_for(tbb::blocked_range<size_t>(0, m_layers.size()), [this, region_id](const tbb::blocked_range<size_t>& range) {
            for (size_t idx_layer = range.begin(); idx_layer < range.end(); ++idx_layer) {
                m_print->throw_if_canceled();
                LayerRegion* layerm = m_layers[idx_layer]->m_regions[region_id];
                layerm->slices_to_fill_surfaces_clipped();
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                layerm->export_region_fill_surfaces_to_svg_debug("1_detect_surfaces_type-final");
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */
            } // for each layer of a region
        });
        m_print->throw_if_canceled();
        BOOST_LOG_TRIVIAL(debug) << "Detecting solid surfaces for region " << region_id << " - clipping in parallel - end";
    } // for each this->print->region_count

    // Mark the object to have the region slices classified (typed, which also means they are split based on whether they are supported,
    // bridging, top layers etc.)
    m_typed_slices = true;
}

void PrintObject::process_external_surfaces()
{
    BOOST_LOG_TRIVIAL(info) << "Processing external surfaces..." << log_memory_info();

    // Cached surfaces covered by some extrusion, defining regions, over which the from the surfaces one layer higher are allowed to expand.
    std::vector<Polygons> surfaces_covered;
    // Is there any printing region, that has zero infill? If so, then we don't want the expansion to be performed over the complete voids,
    // but only over voids, which are supported by the layer below.
    bool has_voids = false;
    for (size_t region_id = 0; region_id < this->num_printing_regions(); ++region_id)
        if (this->printing_region(region_id).config().sparse_infill_density == 0) {
            has_voids = true;
            break;
        }
    if (has_voids && m_layers.size() > 1) {
        // All but stInternal fill surfaces will get expanded and possibly trimmed.
        std::vector<unsigned char> layer_expansions_and_voids(m_layers.size(), false);
        float                      external_infill_margin = 0.f;
        for (size_t layer_idx = 1; layer_idx < m_layers.size(); ++layer_idx) {
            const Layer* layer      = m_layers[layer_idx];
            bool         expansions = false;
            bool         voids      = false;
            for (const LayerRegion* layerm : layer->regions()) {
                const int wall_count = effective_wall_loops(*this, layerm->region().config());
                const double perimeter_width = wall_count == 0 ?
                                                   0. :
                                                   (layerm->flow(frExternalPerimeter).width() +
                                                    layerm->flow(frPerimeter).spacing() * (wall_count - 1));
                if (layerm->region().config().external_infill_margin.get_abs_value(perimeter_width) > 0.f)
                    external_infill_margin = layerm->region().config().external_infill_margin.get_abs_value(perimeter_width);
                for (const Surface& surface : layerm->fill_surfaces.surfaces) {
                    if (surface.surface_type == stInternal)
                        voids = true;
                    else
                        expansions = true;
                    if (voids && expansions) {
                        layer_expansions_and_voids[layer_idx] = true;
                        goto end;
                    }
                }
            }
        end:;
        }
        BOOST_LOG_TRIVIAL(debug) << "Collecting surfaces covered with extrusions in parallel - start";
        surfaces_covered.resize(m_layers.size() - 1, Polygons());
        auto unsupported_width = -float(scale_(0.3 * external_infill_margin));
        tbb::parallel_for(tbb::blocked_range<size_t>(0, m_layers.size() - 1), [this, &surfaces_covered, &layer_expansions_and_voids,
                                                                               unsupported_width](const tbb::blocked_range<size_t>& range) {
            for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++layer_idx)
                if (layer_expansions_and_voids[layer_idx + 1]) {
                    // Layer above is partially filled with solid infill (top, bottom, bridging...),
                    // while some sparse inill regions are empty (0% infill).
                    m_print->throw_if_canceled();
                    Polygons voids;
                    for (const LayerRegion* layerm : m_layers[layer_idx]->regions()) {
                        if (layerm->region().config().sparse_infill_density.value == 0.)
                            for (const Surface& surface : layerm->fill_surfaces.surfaces)
                                // Shrink the holes, let the layer above expand slightly inside the unsupported areas.
                                polygons_append(voids, offset(surface.expolygon, unsupported_width));
                    }
                    surfaces_covered[layer_idx] = diff(m_layers[layer_idx]->lslices, voids);
                }
        });
        m_print->throw_if_canceled();
        BOOST_LOG_TRIVIAL(debug) << "Collecting surfaces covered with extrusions in parallel - end";
    }

    for (size_t region_id = 0; region_id < this->num_printing_regions(); ++region_id) {
        BOOST_LOG_TRIVIAL(debug) << "Processing external surfaces for region " << region_id << " in parallel - start";
        tbb::parallel_for(tbb::blocked_range<size_t>(0, m_layers.size()),
                          [this, &surfaces_covered, region_id](const tbb::blocked_range<size_t>& range) {
                              for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++layer_idx) {
                                  m_print->throw_if_canceled();
                                  // BOOST_LOG_TRIVIAL(trace) << "Processing external surface, layer" << m_layers[layer_idx]->print_z;
                                  m_layers[layer_idx]
                                      ->get_region(int(region_id))
                                      ->process_external_surfaces(
                                          // lower layer
                                          (layer_idx == 0) ? nullptr : m_layers[layer_idx - 1],
                                          // lower layer polygons with density > 0%
                                          (layer_idx == 0 || surfaces_covered.empty() || surfaces_covered[layer_idx - 1].empty()) ?
                                              nullptr :
                                              &surfaces_covered[layer_idx - 1]);
                              }
                          });
        m_print->throw_if_canceled();
        BOOST_LOG_TRIVIAL(debug) << "Processing external surfaces for region " << region_id << " in parallel - end";
    }
}

void PrintObject::discover_vertical_shells()
{
    PROFILE_FUNC();

    BOOST_LOG_TRIVIAL(info) << "Discovering vertical shells..." << log_memory_info();

    struct DiscoverVerticalShellsCacheEntry
    {
        // Collected polygons, offsetted
        Polygons top_surfaces;
        Polygons bottom_surfaces;
        Polygons holes;
    };
    bool   spiral_mode = this->print()->config().spiral_mode.value;
    size_t num_layers  = spiral_mode ? std::min(size_t(this->printing_region(0).config().bottom_shell_layers), m_layers.size()) :
                                       m_layers.size();
    constexpr int64_t vertical_shell_progress_interval_ms = 5000;
    std::atomic<int64_t> next_vertical_shell_progress_ms { 0 };
    const auto report_vertical_shell_progress =
        [this, vertical_shell_progress_interval_ms, &next_vertical_shell_progress_ms](size_t completed, size_t total, bool force) {
            const int64_t current_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            if (force) {
                next_vertical_shell_progress_ms.store(
                    current_ms + vertical_shell_progress_interval_ms, std::memory_order_relaxed);
            } else {
                int64_t next_ms = next_vertical_shell_progress_ms.load(std::memory_order_relaxed);
                if (current_ms < next_ms ||
                    !next_vertical_shell_progress_ms.compare_exchange_strong(
                        next_ms, current_ms + vertical_shell_progress_interval_ms, std::memory_order_relaxed))
                    return;
            }

            const size_t progress_percent = total == 0 ? 100 : completed * 100 / total;
            const std::string message = (boost::format("%1% (3/8): %2%%%")
                                         % L("Generating infill regions")
                                         % progress_percent).str();
            // Detached model planning reports its own export-stage progress.
            if (!m_detached_model_geometry)
                m_print->set_status(25, message);
            BOOST_LOG_TRIVIAL(info) << "[VERTICAL_SHELL_PROGRESS] " << message;
        };
    std::vector<DiscoverVerticalShellsCacheEntry> cache_top_botom_regions(num_layers, DiscoverVerticalShellsCacheEntry());
    bool top_bottom_surfaces_all_regions = this->num_printing_regions() > 1 && !m_config.interface_shells.value;
    //    static constexpr const float top_bottom_expansion_coeff = 1.05f;
    // Just a tiny fraction of an infill extrusion width to merge neighbor regions reliably.
    static constexpr const float top_bottom_expansion_coeff = 0.05f;
    if (top_bottom_surfaces_all_regions) {
        // This is a multi-material print and interface_shells are disabled, meaning that the vertical shell thickness
        // is calculated over all materials.
        // Is the "ensure vertical wall thickness" applicable to any region?
        bool has_extra_layers = false;
        for (size_t region_id = 0; region_id < this->num_printing_regions(); ++region_id) {
            const PrintRegionConfig& config = this->printing_region(region_id).config();
            if (config.ensure_vertical_shell_thickness.value == evstAll) {
                has_extra_layers = true;
                break;
            }
        }
        if (!has_extra_layers)
            // The "ensure vertical wall thickness" feature is not applicable to any of the regions. Quit.
            return;
        BOOST_LOG_TRIVIAL(debug) << "Discovering vertical shells in parallel - start : cache top / bottom";
        // FIXME Improve the heuristics for a grain size.
        size_t grain_size = std::max(num_layers / 16, size_t(1));
        std::atomic<size_t> completed_cache_layers { 0 };
        report_vertical_shell_progress(0, num_layers, true);
        tbb::parallel_for(tbb::blocked_range<size_t>(0, num_layers, grain_size), [this, &cache_top_botom_regions,
                                                                                 &completed_cache_layers,
                                                                                 &report_vertical_shell_progress](
                                                                                      const tbb::blocked_range<size_t>& range) {
            const std::initializer_list<SurfaceType> surfaces_bottom{stBottom, stBottomBridge};
            const size_t                             num_regions = this->num_printing_regions();
            for (size_t idx_layer = range.begin(); idx_layer < range.end(); ++idx_layer) {
                m_print->throw_if_canceled();
                const Layer&                      layer = *m_layers[idx_layer];
                DiscoverVerticalShellsCacheEntry& cache = cache_top_botom_regions[idx_layer];
                // Simulate single set of perimeters over all merged regions.
                float perimeter_offset      = 0.f;
                float perimeter_min_spacing = FLT_MAX;
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                static size_t debug_idx = 0;
                ++debug_idx;
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */
                for (size_t region_id = 0; region_id < num_regions; ++region_id) {
                    LayerRegion& layerm               = *layer.m_regions[region_id];
                    float        top_bottom_expansion = float(layerm.flow(frSolidInfill).scaled_spacing()) * top_bottom_expansion_coeff;
                    // Top surfaces.
                    append(cache.top_surfaces, offset(layerm.slices.filter_by_type(stTop), top_bottom_expansion));
                    //                        append(cache.top_surfaces, offset(layerm.fill_surfaces.filter_by_type(stTop),
                    //                        top_bottom_expansion));
                    // Bottom surfaces.
                    append(cache.bottom_surfaces, offset(layerm.slices.filter_by_types(surfaces_bottom), top_bottom_expansion));
                    //                        append(cache.bottom_surfaces, offset(layerm.fill_surfaces.filter_by_types(surfaces_bottom),
                    //                        top_bottom_expansion));
                    // Calculate the maximum perimeter offset as if the slice was extruded with a single extruder only.
                    // First find the maxium number of perimeters per region slice.
                    unsigned int perimeters = 0;
                    for (Surface& s : layerm.slices.surfaces)
                        perimeters = std::max<unsigned int>(perimeters, s.extra_perimeters);
                    perimeters += effective_wall_loops(*this, layerm.region().config());
                    // Then calculate the infill offset.
                    if (perimeters > 0) {
                        Flow extflow          = layerm.flow(frExternalPerimeter);
                        Flow flow             = layerm.flow(frPerimeter);
                        perimeter_offset      = std::max(perimeter_offset, 0.5f * float(extflow.scaled_width() + extflow.scaled_spacing()) +
                                                                               (float(perimeters) - 1.f) * flow.scaled_spacing());
                        perimeter_min_spacing = std::min(perimeter_min_spacing,
                                                         float(std::min(extflow.scaled_spacing(), flow.scaled_spacing())));
                    }
                    polygons_append(cache.holes, to_polygons(layerm.fill_expolygons));
                }
                // Save some computing time by reducing the number of polygons.
                cache.top_surfaces    = union_(cache.top_surfaces);
                cache.bottom_surfaces = union_(cache.bottom_surfaces);
                // For a multi-material print, simulate perimeter / infill split as if only a single extruder has been used for the whole print.
                if (perimeter_offset > 0.) {
                    // The layer.lslices are forced to merge by expanding them first.
                    polygons_append(cache.holes,
                                    offset2(layer.lslices, 0.3f * perimeter_min_spacing, -perimeter_offset - 0.3f * perimeter_min_spacing));
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                    {
                        Slic3r::SVG svg(debug_out_path("discover_vertical_shells-extra-holes-%d.svg", debug_idx),
                                        get_extents(layer.lslices));
                        svg.draw(layer.lslices, "blue");
                        svg.draw(union_ex(cache.holes), "red");
                        svg.draw_outline(union_ex(cache.holes), "black", "blue", scale_(0.05));
                        svg.Close();
                    }
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */
                }
                cache.holes = union_(cache.holes);
                const size_t completed = completed_cache_layers.fetch_add(1, std::memory_order_relaxed) + 1;
                report_vertical_shell_progress(completed, cache_top_botom_regions.size(), false);
            }
        });
        m_print->throw_if_canceled();
        BOOST_LOG_TRIVIAL(debug) << "Discovering vertical shells in parallel - end : cache top / bottom";
    }

    for (size_t region_id = 0; region_id < this->num_printing_regions(); ++region_id) {
        const PrintRegion& region = this->printing_region(region_id);
        if (region.config().ensure_vertical_shell_thickness.value != evstAll)
            // This region will be handled by discover_horizontal_shells().
            continue;

        // FIXME Improve the heuristics for a grain size.
        size_t grain_size = std::max(num_layers / 16, size_t(1));

        if (!top_bottom_surfaces_all_regions) {
            // This is either a single material print, or a multi-material print and interface_shells are enabled, meaning that the vertical
            // shell thickness is calculated over a single material.
            BOOST_LOG_TRIVIAL(debug) << "Discovering vertical shells for region " << region_id
                                     << " in parallel - start : cache top / bottom";
            std::atomic<size_t> completed_cache_layers { 0 };
            report_vertical_shell_progress(0, num_layers, true);
            tbb::parallel_for(tbb::blocked_range<size_t>(0, num_layers, grain_size), [this, region_id, &cache_top_botom_regions,
                                                                                      &completed_cache_layers,
                                                                                      &report_vertical_shell_progress](
                                                                                          const tbb::blocked_range<size_t>& range) {
                const std::initializer_list<SurfaceType> surfaces_bottom{stBottom, stBottomBridge};
                for (size_t idx_layer = range.begin(); idx_layer < range.end(); ++idx_layer) {
                    m_print->throw_if_canceled();
                    Layer&       layer                = *m_layers[idx_layer];
                    LayerRegion& layerm               = *layer.m_regions[region_id];
                    float        top_bottom_expansion = float(layerm.flow(frSolidInfill).scaled_spacing()) * top_bottom_expansion_coeff;
                    // Top surfaces.
                    auto& cache        = cache_top_botom_regions[idx_layer];
                    cache.top_surfaces = offset(layerm.slices.filter_by_type(stTop), top_bottom_expansion);
                    //                        append(cache.top_surfaces, offset(layerm.fill_surfaces.filter_by_type(stTop),
                    //                        top_bottom_expansion));
                    // Bottom surfaces.
                    cache.bottom_surfaces = offset(layerm.slices.filter_by_types(surfaces_bottom), top_bottom_expansion);
                    //                        append(cache.bottom_surfaces, offset(layerm.fill_surfaces.filter_by_types(surfaces_bottom),
                    //                        top_bottom_expansion));
                    // Holes over all regions. Only collect them once, they are valid for all region_id iterations.
                    if (cache.holes.empty()) {
                        for (size_t region_id = 0; region_id < layer.regions().size(); ++region_id)
                            polygons_append(cache.holes, to_polygons(layer.regions()[region_id]->fill_expolygons));
                    }
                    const size_t completed = completed_cache_layers.fetch_add(1, std::memory_order_relaxed) + 1;
                    report_vertical_shell_progress(completed, cache_top_botom_regions.size(), false);
                }
            });
            m_print->throw_if_canceled();
            BOOST_LOG_TRIVIAL(debug) << "Discovering vertical shells for region " << region_id << " in parallel - end : cache top / bottom";
        }

        BOOST_LOG_TRIVIAL(debug) << "Discovering vertical shells for region " << region_id
                                 << " in parallel - start : ensure vertical wall thickness";
        grain_size = 1;
        std::atomic<size_t> completed_shell_layers { 0 };
        report_vertical_shell_progress(0, num_layers, true);
        tbb::parallel_for(tbb::blocked_range<size_t>(0, num_layers, grain_size), [this, region_id, &cache_top_botom_regions,
                                                                                 &completed_shell_layers,
                                                                                 &report_vertical_shell_progress](
                                                                                      const tbb::blocked_range<size_t>& range) {
            // printf("discover_vertical_shells from %d to %d\n", range.begin(), range.end());
            for (size_t idx_layer = range.begin(); idx_layer < range.end(); ++idx_layer) {
                m_print->throw_if_canceled();
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                static size_t debug_idx = 0;
                ++debug_idx;
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

                Layer*                   layer         = m_layers[idx_layer];
                LayerRegion*             layerm        = layer->m_regions[region_id];
                const PrintRegionConfig& region_config = layerm->region().config();
                const auto top_shell = effective_shell_parameters(*this, region_config, layer->height, true);
                const auto bottom_shell = effective_shell_parameters(*this, region_config, layer->height, false);

#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                layerm->export_region_slices_to_svg_debug("3_discover_vertical_shells-initial");
                layerm->export_region_fill_surfaces_to_svg_debug("3_discover_vertical_shells-initial");
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

                Flow    solid_infill_flow   = layerm->flow(frSolidInfill);
                coord_t infill_line_spacing = solid_infill_flow.scaled_spacing();
                // Find a union of perimeters below / above this surface to guarantee a minimum shell thickness.
                Polygons shell;
                Polygons holes;
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                ExPolygons shell_ex;
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */
                float min_perimeter_infill_spacing = float(infill_line_spacing) * 1.05f;
#if 0
// #ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                    {
        				Slic3r::SVG svg_cummulative(debug_out_path("discover_vertical_shells-perimeters-before-union-run%d.svg", debug_idx), this->bounding_box());
                        for (int n = (int)idx_layer - n_extra_bottom_layers; n <= (int)idx_layer + n_extra_top_layers; ++ n) {
                            if (n < 0 || n >= (int)m_layers.size())
                                continue;
                            ExPolygons &expolys = m_layers[n]->perimeter_expolygons;
                            for (size_t i = 0; i < expolys.size(); ++ i) {
        						Slic3r::SVG svg(debug_out_path("discover_vertical_shells-perimeters-before-union-run%d-layer%d-expoly%d.svg", debug_idx, n, i), get_extents(expolys[i]));
                                svg.draw(expolys[i]);
                                svg.draw_outline(expolys[i].contour, "black", scale_(0.05));
                                svg.draw_outline(expolys[i].holes, "blue", scale_(0.05));
                                svg.Close();

                                svg_cummulative.draw(expolys[i]);
                                svg_cummulative.draw_outline(expolys[i].contour, "black", scale_(0.05));
                                svg_cummulative.draw_outline(expolys[i].holes, "blue", scale_(0.05));
                            }
                        }
                    }
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */
                polygons_append(holes, cache_top_botom_regions[idx_layer].holes);
                auto combine_holes = [&holes](const Polygons& holes2) {
                    if (holes.empty() || holes2.empty())
                        holes.clear();
                    else
                        holes = intersection(holes, holes2);
                };
                auto combine_shells = [&shell](const Polygons& shells2) {
                    if (shell.empty())
                        shell = std::move(shells2);
                    else if (!shells2.empty()) {
                        polygons_append(shell, shells2);
                        // Running the union_ using the Clipper library piece by piece is cheaper
                        // than running the union_ all at once.
                        shell = union_(shell);
                    }
                };
                static constexpr const bool one_more_layer_below_top_bottom_surfaces = false;
                if (int n_top_layers = top_shell.layers; n_top_layers > 0) {
                    // Gather top regions projected to this layer.
                    coordf_t print_z                    = layer->print_z;
                    int      i                          = int(idx_layer) + 1;
                    int      itop                       = int(idx_layer) + n_top_layers;
                    bool     at_least_one_top_projected = false;
                    for (; i < int(cache_top_botom_regions.size()) &&
                           (i < itop || m_layers[i]->print_z - print_z < top_shell.thickness - EPSILON);
                         ++i) {
                        at_least_one_top_projected                    = true;
                        const DiscoverVerticalShellsCacheEntry& cache = cache_top_botom_regions[i];
                        combine_holes(cache.holes);
                        combine_shells(cache.top_surfaces);
                    }
                    if (!at_least_one_top_projected && i < int(cache_top_botom_regions.size())) {
                        // Lets consider this a special case - with only 1 top solid and minimal shell thickness settings, the
                        // boundaries of solid layers are not anchored over/under perimeters, so lets fix it by adding at least one
                        // perimeter width of area
                        Polygons anchor_area = intersection(expand(cache_top_botom_regions[idx_layer].top_surfaces,
                                                                   layerm->flow(frExternalPerimeter).scaled_spacing()),
                                                            to_polygons(m_layers[i]->lslices));
                        combine_shells(anchor_area);
                    }

                    if (one_more_layer_below_top_bottom_surfaces)
                        if (i < int(cache_top_botom_regions.size()) &&
                            (i <= itop || m_layers[i]->bottom_z() - print_z < top_shell.thickness - EPSILON))
                            combine_holes(cache_top_botom_regions[i].holes);
                }
                if (int n_bottom_layers = bottom_shell.layers; n_bottom_layers > 0) {
                    // Gather bottom regions projected to this layer.
                    coordf_t bottom_z                      = layer->bottom_z();
                    int      i                             = int(idx_layer) - 1;
                    int      ibottom                       = int(idx_layer) - n_bottom_layers;
                    bool     at_least_one_bottom_projected = false;
                    for (; i >= 0 && (i > ibottom || bottom_z - m_layers[i]->bottom_z() < bottom_shell.thickness - EPSILON);
                         --i) {
                        at_least_one_bottom_projected                 = true;
                        const DiscoverVerticalShellsCacheEntry& cache = cache_top_botom_regions[i];
                        combine_holes(cache.holes);
                        combine_shells(cache.bottom_surfaces);
                    }

                    if (!at_least_one_bottom_projected && i >= 0) {
                        Polygons anchor_area = intersection(expand(cache_top_botom_regions[idx_layer].bottom_surfaces,
                                                                   layerm->flow(frExternalPerimeter).scaled_spacing()),
                                                            to_polygons(m_layers[i]->lslices));
                        combine_shells(anchor_area);
                    }

                    if (one_more_layer_below_top_bottom_surfaces)
                        if (i >= 0 && (i > ibottom || bottom_z - m_layers[i]->print_z < bottom_shell.thickness - EPSILON))
                            combine_holes(cache_top_botom_regions[i].holes);
                }
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                {
                    Slic3r::SVG svg(debug_out_path("discover_vertical_shells-perimeters-before-union-%d.svg", debug_idx),
                                    get_extents(shell));
                    svg.draw(shell);
                    svg.draw_outline(shell, "black", scale_(0.05));
                    svg.Close();
                }
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */
#if 0
//                    shell = union_(shell, true);
                    shell = union_(shell, false);
#endif
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                shell_ex = union_safety_offset_ex(shell);
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

                // if (shell.empty())
                //     continue;

#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                {
                    Slic3r::SVG svg(debug_out_path("discover_vertical_shells-perimeters-after-union-%d.svg", debug_idx), get_extents(shell));
                    svg.draw(shell_ex);
                    svg.draw_outline(shell_ex, "black", "blue", scale_(0.05));
                    svg.Close();
                }
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                {
                    Slic3r::SVG svg(debug_out_path("discover_vertical_shells-internal-wshell-%d.svg", debug_idx), get_extents(shell));
                    svg.draw(layerm->fill_surfaces.filter_by_type(stInternal), "yellow", 0.5);
                    svg.draw_outline(layerm->fill_surfaces.filter_by_type(stInternal), "black", "blue", scale_(0.05));
                    svg.draw(shell_ex, "blue", 0.5);
                    svg.draw_outline(shell_ex, "black", "blue", scale_(0.05));
                    svg.Close();
                }
                {
                    Slic3r::SVG svg(debug_out_path("discover_vertical_shells-internalvoid-wshell-%d.svg", debug_idx), get_extents(shell));
                    svg.draw(layerm->fill_surfaces.filter_by_type(stInternalVoid), "yellow", 0.5);
                    svg.draw_outline(layerm->fill_surfaces.filter_by_type(stInternalVoid), "black", "blue", scale_(0.05));
                    svg.draw(shell_ex, "blue", 0.5);
                    svg.draw_outline(shell_ex, "black", "blue", scale_(0.05));
                    svg.Close();
                }
                {
                    Slic3r::SVG svg(debug_out_path("discover_vertical_shells-internalvoid-wshell-%d.svg", debug_idx), get_extents(shell));
                    svg.draw(layerm->fill_surfaces.filter_by_type(stInternalVoid), "yellow", 0.5);
                    svg.draw_outline(layerm->fill_surfaces.filter_by_type(stInternalVoid), "black", "blue", scale_(0.05));
                    svg.draw(shell_ex, "blue", 0.5);
                    svg.draw_outline(shell_ex, "black", "blue", scale_(0.05));
                    svg.Close();
                }
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

                // Trim the shells region by the internal & internal void surfaces.
                const Polygons polygonsInternal = to_polygons(
                    layerm->fill_surfaces.filter_by_types({stInternal, stInternalVoid, stInternalSolid}));
                shell = intersection(shell, polygonsInternal, ApplySafetyOffset::Yes);
                polygons_append(shell, diff(polygonsInternal, holes));
                if (shell.empty()) {
                    const size_t completed = completed_shell_layers.fetch_add(1, std::memory_order_relaxed) + 1;
                    report_vertical_shell_progress(completed, cache_top_botom_regions.size(), false);
                    continue;
                }

                // Append the internal solids, so they will be merged with the new ones.
                polygons_append(shell, to_polygons(layerm->fill_surfaces.filter_by_type(stInternalSolid)));

                // These regions will be filled by a rectilinear full infill. Currently this type of infill
                // only fills regions, which fit at least a single line. To avoid gaps in the sparse infill,
                // make sure that this region does not contain parts narrower than the infill spacing width.
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                Polygons shell_before = shell;
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */
                ExPolygons regularized_shell;
                {
                    // Open to remove (filter out) regions narrower than a bit less than an infill extrusion line width.
                    // Such narrow regions are difficult to fill in with a gap fill algorithm (or Arachne), however they are most likely
                    // not needed for print stability / quality.
                    const float narrow_ensure_vertical_wall_thickness_region_radius = 0.5f * 0.65f * min_perimeter_infill_spacing;
                    // Then close gaps narrower than 1.2 * line width, such gaps are difficult to fill in with sparse infill,
                    // thus they will be merged into the solid infill.
                    const float narrow_sparse_infill_region_radius = 0.5f * 1.2f * min_perimeter_infill_spacing;
                    // Finally expand the infill a bit to remove tiny gaps between solid infill and the other regions.
                    const float tiny_overlap_radius = 0.2f * min_perimeter_infill_spacing;
                    regularized_shell               = shrink_ex(
                        offset2_ex(union_ex(shell),
                                                 // Open to remove (filter out) regions narrower than an infill extrusion line width.
                                                 -narrow_ensure_vertical_wall_thickness_region_radius,
                                                 // Then close gaps narrower than 1.2 * line width, such gaps are difficult to fill in with sparse infill.
                                                 narrow_ensure_vertical_wall_thickness_region_radius + narrow_sparse_infill_region_radius,
                                                 ClipperLib::jtSquare),
                        // Finally expand the infill a bit to remove tiny gaps between solid infill and the other regions.
                        narrow_sparse_infill_region_radius - tiny_overlap_radius, ClipperLib::jtSquare);

                    Polygons object_volume;
                    Polygons internal_volume;
                    {
                        Polygons shrinked_bottom_slice = idx_layer > 0 ? to_polygons(m_layers[idx_layer - 1]->lslices) : Polygons{};
                        Polygons shrinked_upper_slice  = (idx_layer + 1) < m_layers.size() ? to_polygons(m_layers[idx_layer + 1]->lslices) :
                                                                                             Polygons{};
                        object_volume                  = intersection(shrinked_bottom_slice, shrinked_upper_slice);
                        internal_volume                = closing(polygonsInternal, SCALED_EPSILON);
                    }

                    // The regularization operation may cause scattered tiny drops on the smooth parts of the model, filter them out
                    // If the region checks both following conditions, it is removed:
                    //   1. the area is very small,
                    //      OR the area is quite small and it is fully wrapped in model (not visible)
                    //      the in-model condition is there due to small sloping surfaces, e.g. top of the hull of the benchy
                    //   2. the area does not fully cover an internal polygon
                    //         This is there mainly for a very thin parts, where the solid layers would be missing if the part area is quite small
                    regularized_shell
                        .erase(std::remove_if(regularized_shell.begin(), regularized_shell.end(),
                                              [&internal_volume, &min_perimeter_infill_spacing, &object_volume](const ExPolygon& p) {
                                                  return (p.area() < min_perimeter_infill_spacing * scaled(1.5) ||
                                                          (p.area() < min_perimeter_infill_spacing * scaled(8.0) &&
                                                           diff(to_polygons(p), object_volume).empty())) &&
                                                         diff(internal_volume, expand(to_polygons(p), min_perimeter_infill_spacing)).size() >=
                                                             internal_volume.size();
                                              }),
                               regularized_shell.end());
                }
                if (regularized_shell.empty()) {
                    const size_t completed = completed_shell_layers.fetch_add(1, std::memory_order_relaxed) + 1;
                    report_vertical_shell_progress(completed, cache_top_botom_regions.size(), false);
                    continue;
                }

                ExPolygons new_internal_solid = intersection_ex(polygonsInternal, regularized_shell);
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                {
                    Slic3r::SVG svg(debug_out_path("discover_vertical_shells-regularized-%d.svg", debug_idx), get_extents(shell_before));
                    // Source shell.
                    svg.draw(union_safety_offset_ex(shell_before));
                    // Shell trimmed to the internal surfaces.
                    svg.draw_outline(union_safety_offset_ex(shell), "black", "blue", scale_(0.05));
                    // Regularized infill region.
                    svg.draw_outline(new_internal_solid, "red", "magenta", scale_(0.05));
                    svg.Close();
                }
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

                // Trim the internal & internalvoid by the shell.
                Slic3r::ExPolygons new_internal      = diff_ex(layerm->fill_surfaces.filter_by_type(stInternal), regularized_shell);
                Slic3r::ExPolygons new_internal_void = diff_ex(layerm->fill_surfaces.filter_by_type(stInternalVoid), regularized_shell);

#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
                {
                    SVG::export_expolygons(debug_out_path("discover_vertical_shells-new_internal-%d.svg", debug_idx), get_extents(shell),
                                           new_internal, "black", "blue", scale_(0.05));
                    SVG::export_expolygons(debug_out_path("discover_vertical_shells-new_internal_void-%d.svg", debug_idx),
                                           get_extents(shell), new_internal_void, "black", "blue", scale_(0.05));
                    SVG::export_expolygons(debug_out_path("discover_vertical_shells-new_internal_solid-%d.svg", debug_idx),
                                           get_extents(shell), new_internal_solid, "black", "blue", scale_(0.05));
                }
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */

                // Assign resulting internal surfaces to layer.
                layerm->fill_surfaces.keep_types({stTop, stBottom, stBottomBridge});
                layerm->fill_surfaces.append(new_internal, stInternal);
                layerm->fill_surfaces.append(new_internal_void, stInternalVoid);
                layerm->fill_surfaces.append(new_internal_solid, stInternalSolid);
                const size_t completed = completed_shell_layers.fetch_add(1, std::memory_order_relaxed) + 1;
                report_vertical_shell_progress(completed, cache_top_botom_regions.size(), false);
            } // for each layer
        });
        m_print->throw_if_canceled();
        BOOST_LOG_TRIVIAL(debug) << "Discovering vertical shells for region " << region_id << " in parallel - end";

#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
        for (size_t idx_layer = 0; idx_layer < m_layers.size(); ++idx_layer) {
            LayerRegion* layerm = m_layers[idx_layer]->get_region(region_id);
            layerm->export_region_slices_to_svg_debug("3_discover_vertical_shells-final");
            layerm->export_region_fill_surfaces_to_svg_debug("3_discover_vertical_shells-final");
        }
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */
    } // for each region
} // void PrintObject::discover_vertical_shells()

// #define DEBUG_BRIDGE_OVER_INFILL
#ifdef DEBUG_BRIDGE_OVER_INFILL
template<typename T> void debug_draw(std::string name, const T& a, const T& b, const T& c, const T& d)
{
    std::vector<std::string> colors = {"red", "green", "blue", "orange"};
    BoundingBox              bbox   = get_extents(a);
    bbox.merge(get_extents(b));
    bbox.merge(get_extents(c));
    bbox.merge(get_extents(d));
    bbox.offset(scale_(1.));
    ::Slic3r::SVG svg(debug_out_path(name.c_str()).c_str(), bbox);
    svg.draw(a, colors[0], scale_(0.3));
    svg.draw(b, colors[1], scale_(0.23));
    svg.draw(c, colors[2], scale_(0.16));
    svg.draw(d, colors[3], scale_(0.10));
    svg.Close();
}
#endif

// This method applies bridge flow to the first internal solid layer above sparse infill.
void PrintObject::bridge_over_infill()
{
    BOOST_LOG_TRIVIAL(info) << "Bridge over infill - Start" << log_memory_info();
    struct CandidateSurface
    {
        CandidateSurface(const Surface* original_surface, int layer_index, Polygons new_polys, const LayerRegion* region, double bridge_angle)
            : original_surface(original_surface), layer_index(layer_index), new_polys(new_polys), region(region), bridge_angle(bridge_angle)
        {}
        const Surface*     original_surface;
        int                layer_index;
        Polygons           new_polys;
        const LayerRegion* region;
        double             bridge_angle;
    };

    std::map<size_t, std::vector<CandidateSurface>> surfaces_by_layer;
    // Orca:
    // Detect use of lightning infill. Moved earlier in the function to pass to the gather and filter surfaces threads.
    bool has_lightning_infill = false;
    for (size_t i = 0; i < this->num_printing_regions(); i++) {
        if (this->printing_region(i).config().sparse_infill_pattern == ipLightning) {
            has_lightning_infill = true;
            break;
        }
    }

    // SECTION to gather and filter surfaces for expanding, and then cluster them by layer
    {
        tbb::concurrent_vector<CandidateSurface> candidate_surfaces;
        tbb::parallel_for(tbb::blocked_range<size_t>(0, this->layers().size()), [po = static_cast<const PrintObject*>(this),
                                                                                 &candidate_surfaces,
                                                                                 has_lightning_infill](tbb::blocked_range<size_t> r) {
            PRINT_OBJECT_TIME_LIMIT_MILLIS(PRINT_OBJECT_TIME_LIMIT_DEFAULT);
            for (size_t lidx = r.begin(); lidx < r.end(); lidx++) {
                const Layer* layer = po->get_layer(lidx);
                if (layer->lower_layer == nullptr) {
                    continue;
                }
                // Lower-layer geometry is consumed only by internal solid candidates.
                const bool has_internal_solid = std::any_of(layer->regions().begin(), layer->regions().end(),
                    [](const LayerRegion* region) {
                        return std::any_of(region->fill_surfaces.begin(), region->fill_surfaces.end(),
                            [](const Surface& surface) { return surface.surface_type == stInternalSolid; });
                    });
                if (!has_internal_solid)
                    continue;
                double spacing = layer->regions().front()->flow(frSolidInfill).scaled_spacing();
                // unsupported area will serve as a filter for polygons worth bridging.
                Polygons unsupported_area;
                Polygons lower_layer_solids;
                for (const LayerRegion* region : layer->lower_layer->regions()) {
                    Polygons fill_polys = to_polygons(region->fill_expolygons);
                    // initially consider the whole layer unsupported, but also gather solid layers to later cut off supported parts
                    unsupported_area.insert(unsupported_area.end(), fill_polys.begin(), fill_polys.end());
                    for (const Surface& surface : region->fill_surfaces) {
                        if (surface.surface_type != stInternal || region->region().config().sparse_infill_density.value == 100) {
                            Polygons p = to_polygons(surface.expolygon);
                            lower_layer_solids.insert(lower_layer_solids.end(), p.begin(), p.end());
                        }
                    }
                }
                unsupported_area = closing(unsupported_area, float(SCALED_EPSILON));

                // Orca:
                // Don't filter small internal unsupported areas if the user has requested so.
                double expansion_multiplier = 3;
                if (po->config().dont_filter_internal_bridges.value != ibfDisabled) {
                    expansion_multiplier = 1;
                }
                // By expanding the lower layer solids, we avoid making bridges from the tiny internal overhangs that are (very likely)
                // supported by previous layer solids NOTE that we cannot filter out polygons worth bridging by their area, because
                // sometimes there is a very small internal island that will grow into large hole
                lower_layer_solids = shrink(lower_layer_solids, 1 * spacing); // first remove thin regions that will not support anything
                lower_layer_solids = expand(lower_layer_solids,
                                            (1 + expansion_multiplier) *
                                                spacing); // then expand back (opening), and further for parts supported by internal solids
                // By shrinking the unsupported area, we avoid making bridges from narrow ensuring region along perimeters.
                unsupported_area = shrink(unsupported_area, expansion_multiplier * spacing);
                unsupported_area = diff(unsupported_area, lower_layer_solids);

                for (const LayerRegion* region : layer->regions()) {
                    SurfacesPtr region_internal_solids = region->fill_surfaces.filter_by_type(stInternalSolid);
                    for (const Surface* s : region_internal_solids) {
                        Polygons unsupported = intersection(to_polygons(s->expolygon), unsupported_area);

                        // Orca: If the user has selected to always support internal overhanging regions, no matter how small
                        // skip the filtering
                        if (po->config().dont_filter_internal_bridges.value == ibfNofilter) {
                            // expand the unsupported area by 4x spacing to trigger internal bridging
                            unsupported = expand(unsupported, 4 * spacing);
                            candidate_surfaces.push_back(CandidateSurface(s, lidx, unsupported, region, 0));
                        } else {
                            // The following flag marks those surfaces, which overlap with unuspported area, but at least part of them is
                            // supported. These regions can be filtered by area, because they for sure are touching solids on lower layers,
                            // and it does not make sense to bridge their tiny overhangs
                            bool partially_supported = area(unsupported) < area(to_polygons(s->expolygon)) - EPSILON;
                            if (!unsupported.empty() && (!partially_supported || area(unsupported) > 3 * 3 * spacing * spacing)) {
                                Polygons worth_bridging = intersection(to_polygons(s->expolygon), expand(unsupported, 4 * spacing));
                                // after we extracted the part worth briding, we go over the leftovers and merge the tiny ones back, to not
                                // brake the surface too much
                                for (const Polygon& p : diff(to_polygons(s->expolygon), expand(worth_bridging, spacing))) {
                                    double area = p.area();
                                    if (area < spacing * scale_(12.0) && area > spacing * spacing) {
                                        worth_bridging.push_back(p);
                                    }
                                }
                                worth_bridging = intersection(closing(worth_bridging, float(SCALED_EPSILON)), s->expolygon);
                                candidate_surfaces.push_back(CandidateSurface(s, lidx, worth_bridging, region, 0));

#ifdef DEBUG_BRIDGE_OVER_INFILL
                                debug_draw(std::to_string(lidx) + "_candidate_surface_" + std::to_string(area(s->expolygon)),
                                           to_lines(region->layer()->lslices), to_lines(s->expolygon), to_lines(worth_bridging),
                                           to_lines(unsupported_area));
#endif
#ifdef DEBUG_BRIDGE_OVER_INFILL
                                debug_draw(std::to_string(lidx) + "_candidate_processing_" + std::to_string(area(unsupported)),
                                           to_lines(unsupported),
                                           to_lines(intersection(to_polygons(s->expolygon), expand(unsupported, 5 * spacing))),
                                           to_lines(diff(to_polygons(s->expolygon), expand(worth_bridging, spacing))),
                                           to_lines(unsupported_area));
#endif
                            }
                        }
                    }
                }
            }
        });

        for (const CandidateSurface& c : candidate_surfaces) {
            surfaces_by_layer[c.layer_index].push_back(c);
        }
    }

    // LIGHTNING INFILL SECTION - If lightning infill is used somewhere, we check the areas that are going to be bridges, and those that
    // rely on the lightning infill under them get expanded. This somewhat helps to ensure that most of the extrusions are anchored to the
    // lightning infill at the ends. It requires modifying this instance of print object in a specific way, so that we do not invalidate the
    // pointers in our surfaces_by_layer structure.
    if (has_lightning_infill) {
        // Prepare backup data for the Layer Region infills. Before modfiyng the layer region, we backup its fill surfaces by moving! them
        // into this map. then a copy is created, modifiyed and passed to lightning infill generator. After generator is created, we restore
        // the original state of the fills again by moving the data from this map back to the layer regions. This ensures that pointers to
        // surfaces stay valid.
        std::map<size_t, std::map<const LayerRegion*, SurfaceCollection>> backup_surfaces;
        for (size_t lidx = 0; lidx < this->layer_count(); lidx++) {
            backup_surfaces[lidx] = {};
        }

        tbb::parallel_for(tbb::blocked_range<size_t>(0, this->layers().size()), [po = this, &backup_surfaces,
                                                                                 &surfaces_by_layer](tbb::blocked_range<size_t> r) {
            PRINT_OBJECT_TIME_LIMIT_MILLIS(PRINT_OBJECT_TIME_LIMIT_DEFAULT);
            for (size_t lidx = r.begin(); lidx < r.end(); lidx++) {
                if (surfaces_by_layer.find(lidx) == surfaces_by_layer.end())
                    continue;

                Layer*       layer       = po->get_layer(lidx);
                const Layer* lower_layer = layer->lower_layer;
                if (lower_layer == nullptr)
                    continue;

                Polygons lightning_fill;
                for (const LayerRegion* region : lower_layer->regions()) {
                    if (region->region().config().sparse_infill_pattern == ipLightning) {
                        Polygons lf = to_polygons(region->fill_surfaces.filter_by_type(stInternal));
                        lightning_fill.insert(lightning_fill.end(), lf.begin(), lf.end());
                    }
                }

                if (lightning_fill.empty())
                    continue;

                for (LayerRegion* region : layer->regions()) {
                    backup_surfaces[lidx][region] = std::move(
                        region->fill_surfaces); // Make backup copy by move!! so that pointers in candidate surfaces stay valid
                    // Copy the surfaces back, this will make copy, but we will later discard it anyway
                    region->fill_surfaces = backup_surfaces[lidx][region];
                }

                for (LayerRegion* region : layer->regions()) {
                    ExPolygons sparse_infill = to_expolygons(region->fill_surfaces.filter_by_type(stInternal));
                    ExPolygons solid_infill  = to_expolygons(region->fill_surfaces.filter_by_type(stInternalSolid));

                    if (sparse_infill.empty()) {
                        break;
                    }
                    for (const auto& surface : surfaces_by_layer[lidx]) {
                        if (surface.region != region)
                            continue;
                        ExPolygons expansion = intersection_ex(sparse_infill, expand(surface.new_polys, scaled<float>(3.0)));
                        solid_infill.insert(solid_infill.end(), expansion.begin(), expansion.end());
                    }

                    solid_infill  = union_safety_offset_ex(solid_infill);
                    sparse_infill = diff_ex(sparse_infill, solid_infill);

                    region->fill_surfaces.remove_types({stInternalSolid, stInternal});
                    for (const ExPolygon& ep : solid_infill) {
                        region->fill_surfaces.surfaces.emplace_back(stInternalSolid, ep);
                    }
                    for (const ExPolygon& ep : sparse_infill) {
                        region->fill_surfaces.surfaces.emplace_back(stInternal, ep);
                    }
                }
            }
        });

        // Use the modified surfaces to generate expanded lightning anchors
        this->m_lightning_generator = this->prepare_lightning_infill_data();

        // And now restore carefully the original surfaces, again using move to avoid reallocation and preserving the validity of the
        // pointers in surface candidates
        for (size_t lidx = 0; lidx < this->layer_count(); lidx++) {
            Layer* layer = this->get_layer(lidx);
            for (LayerRegion* region : layer->regions()) {
                if (backup_surfaces[lidx].find(region) != backup_surfaces[lidx].end()) {
                    region->fill_surfaces = std::move(backup_surfaces[lidx][region]);
                }
            }
        }
    }

    std::map<size_t, Polylines> infill_lines;
    // SECTION to generate infill polylines
    {
        std::vector<std::pair<const Surface*, float>> surfaces_w_bottom_z;
        for (const auto& pair : surfaces_by_layer) {
            for (const CandidateSurface& c : pair.second) {
                surfaces_w_bottom_z.emplace_back(c.original_surface, c.region->m_layer->bottom_z());
            }
        }

        this->m_adaptive_fill_octrees = this->prepare_adaptive_infill_data(surfaces_w_bottom_z);

        std::vector<size_t> layers_to_generate_infill;
        for (const auto& pair : surfaces_by_layer) {
            assert(pair.first > 0);
            infill_lines[pair.first - 1] = {};
            layers_to_generate_infill.push_back(pair.first - 1);
        }

        tbb::parallel_for(tbb::blocked_range<size_t>(0, layers_to_generate_infill.size()), [po = static_cast<const PrintObject*>(this),
                                                                                            &layers_to_generate_infill,
                                                                                            &infill_lines](tbb::blocked_range<size_t> r) {
            PRINT_OBJECT_TIME_LIMIT_MILLIS(PRINT_OBJECT_TIME_LIMIT_DEFAULT);
            for (size_t job_idx = r.begin(); job_idx < r.end(); job_idx++) {
                size_t lidx = layers_to_generate_infill[job_idx];
                infill_lines.at(
                    lidx) = po->get_layer(lidx)->generate_sparse_infill_polylines_for_anchoring(po->m_adaptive_fill_octrees.first.get(),
                                                                                                po->m_adaptive_fill_octrees.second.get(),
                                                                                                po->m_lightning_generator.get(),
                                                                                                po->center_offset());
            }
        });
#ifdef DEBUG_BRIDGE_OVER_INFILL
        for (const auto& il : infill_lines) {
            debug_draw(std::to_string(il.first) + "_infill_lines", to_lines(get_layer(il.first)->lslices), to_lines(il.second), {}, {});
        }
#endif
    }

    // cluster layers by depth needed for thick bridges. Each cluster is to be processed by single thread sequentially, so that bridges
    // cannot appear one on another
    std::vector<std::vector<size_t>> clustered_layers_for_threads;
    float                            target_flow_height_factor = 0.9f;
    {
        std::vector<size_t>        layers_with_candidates;
        std::map<size_t, Polygons> layer_area_covered_by_candidates;
        for (const auto& pair : surfaces_by_layer) {
            layers_with_candidates.push_back(pair.first);
            layer_area_covered_by_candidates[pair.first] = {};
        }

        // prepare inflated filter for each candidate on each layer. layers will be put into single thread cluster if they are close to each
        // other (z-axis-wise) and if the inflated AABB polygons overlap somewhere
        tbb::parallel_for(tbb::blocked_range<size_t>(0, layers_with_candidates.size()),
                          [&layers_with_candidates, &surfaces_by_layer, &layer_area_covered_by_candidates](tbb::blocked_range<size_t> r) {
                              PRINT_OBJECT_TIME_LIMIT_MILLIS(PRINT_OBJECT_TIME_LIMIT_DEFAULT);
                              for (size_t job_idx = r.begin(); job_idx < r.end(); job_idx++) {
                                  size_t lidx = layers_with_candidates[job_idx];
                                  for (const auto& candidate : surfaces_by_layer.at(lidx)) {
                                      Polygon candiate_inflated_aabb = get_extents(candidate.new_polys).inflated(scale_(7)).polygon();
                                      layer_area_covered_by_candidates.at(lidx) = union_(layer_area_covered_by_candidates.at(lidx),
                                                                                         Polygons{candiate_inflated_aabb});
                                  }
                              }
                          });

        // note: surfaces_by_layer is ordered map
        for (auto pair : surfaces_by_layer) {
            if (clustered_layers_for_threads.empty() ||
                this->get_layer(clustered_layers_for_threads.back().back())->print_z <
                    this->get_layer(pair.first)->print_z -
                        this->get_layer(pair.first)->regions()[0]->bridging_flow(frSolidInfill, true).height() * target_flow_height_factor -
                        EPSILON ||
                intersection(layer_area_covered_by_candidates[clustered_layers_for_threads.back().back()],
                             layer_area_covered_by_candidates[pair.first])
                    .empty()) {
                clustered_layers_for_threads.push_back({pair.first});
            } else {
                clustered_layers_for_threads.back().push_back(pair.first);
            }
        }

#ifdef DEBUG_BRIDGE_OVER_INFILL
        std::cout << "BRIDGE OVER INFILL CLUSTERED LAYERS FOR SINGLE THREAD" << std::endl;
        for (auto cluster : clustered_layers_for_threads) {
            std::cout << "CLUSTER: ";
            for (auto l : cluster) {
                std::cout << l << "  ";
            }
            std::cout << std::endl;
        }
#endif
    }

    // LAMBDA to gather areas with sparse infill deep enough that we can fit thick bridges there.
    auto gather_areas_w_depth = [target_flow_height_factor](const PrintObject* po, int lidx, float target_flow_height) {
        // Gather layers sparse infill areas, to depth defined by used bridge flow
        ExPolygons layers_sparse_infill{};
        ExPolygons not_sparse_infill{};
        double     bottom_z = po->get_layer(lidx)->print_z - target_flow_height * target_flow_height_factor - EPSILON;
        for (int i = int(lidx) - 1; i >= 0; --i) {
            // Stop iterating if layer is lower than bottom_z and at least one iteration was made
            const Layer* layer = po->get_layer(i);
            if (layer->print_z < bottom_z && i < int(lidx) - 1)
                break;

            for (const LayerRegion* region : layer->regions()) {
                bool has_low_density = region->region().config().sparse_infill_density.value < 100;
                for (const Surface& surface : region->fill_surfaces) {
                    if ((surface.surface_type == stInternal && has_low_density) || surface.surface_type == stInternalVoid) {
                        layers_sparse_infill.push_back(surface.expolygon);
                    } else {
                        not_sparse_infill.push_back(surface.expolygon);
                    }
                }
            }
        }
        layers_sparse_infill = union_ex(layers_sparse_infill);
        layers_sparse_infill = closing_ex(layers_sparse_infill, float(SCALED_EPSILON));
        not_sparse_infill    = union_ex(not_sparse_infill);
        not_sparse_infill    = closing_ex(not_sparse_infill, float(SCALED_EPSILON));
        return diff(layers_sparse_infill, not_sparse_infill);
    };

    // LAMBDA do determine optimal bridging angle
    auto determine_bridging_angle = [](const Polygons& bridged_area, const Lines& anchors, InfillPattern dominant_pattern,
                                       double infill_direction) {
        AABBTreeLines::LinesDistancer<Line> lines_tree(anchors);

        // Check it the infill that require a fixed infill angle.
        switch (dominant_pattern) {
        case ip3DHoneycomb:
        case ipCrossHatch: return (infill_direction + 45.0) * 2.0 * M_PI / 360.;
        default: break;
        }

        std::map<double, int> counted_directions;
        for (const Polygon& p : bridged_area) {
            double acc_distance = 0;
            for (int point_idx = 0; point_idx < int(p.points.size()) - 1; ++point_idx) {
                Vec2d  start        = p.points[point_idx].cast<double>();
                Vec2d  next         = p.points[point_idx + 1].cast<double>();
                Vec2d  v            = next - start; // vector from next to current
                double dist_to_next = v.norm();
                acc_distance += dist_to_next;
                if (acc_distance > scaled(2.0)) {
                    acc_distance = 0.0;
                    v.normalize();
                    int   lines_count = int(std::ceil(dist_to_next / scaled(2.0)));
                    float step_size   = dist_to_next / lines_count;
                    for (int i = 0; i < lines_count; ++i) {
                        Point a                   = (start + v * (i * step_size)).cast<coord_t>();
                        auto [distance, index, p] = lines_tree.distance_from_lines_extra<false>(a);
                        double angle              = lines_tree.get_line(index).orientation();
                        if (angle > PI) {
                            angle -= PI;
                        }
                        angle += PI * 0.5;
                        counted_directions[angle]++;
                    }
                }
            }
        }

        std::pair<double, int> best_dir{0, 0};
        // sliding window accumulation
        for (const auto& dir : counted_directions) {
            int    score_acc          = 0;
            double dir_acc            = 0;
            double window_start_angle = dir.first - PI * 0.1;
            double window_end_angle   = dir.first + PI * 0.1;
            for (auto dirs_window = counted_directions.lower_bound(window_start_angle);
                 dirs_window != counted_directions.upper_bound(window_end_angle); dirs_window++) {
                dir_acc += dirs_window->first * dirs_window->second;
                score_acc += dirs_window->second;
            }
            // current span of directions is 0.5 PI to 1.5 PI (due to the aproach.). Edge values should also account for the
            //  opposite direction.
            if (window_start_angle < 0.5 * PI) {
                for (auto dirs_window = counted_directions.lower_bound(1.5 * PI - (0.5 * PI - window_start_angle));
                     dirs_window != counted_directions.end(); dirs_window++) {
                    dir_acc += (dirs_window->first - PI) * dirs_window->second;
                    score_acc += dirs_window->second;
                }
            }
            if (window_start_angle > 1.5 * PI) {
                for (auto dirs_window = counted_directions.begin();
                     dirs_window != counted_directions.upper_bound(window_start_angle - 1.5 * PI); dirs_window++) {
                    dir_acc += (dirs_window->first + PI) * dirs_window->second;
                    score_acc += dirs_window->second;
                }
            }

            if (score_acc > best_dir.second) {
                best_dir = {dir_acc / score_acc, score_acc};
            }
        }
        double bridging_angle = best_dir.first;
        if (bridging_angle == 0) {
            bridging_angle = 0.001;
        }
        switch (dominant_pattern) {
        case ipHilbertCurve: bridging_angle += 0.25 * PI; break;
        case ipOctagramSpiral: bridging_angle += (1.0 / 16.0) * PI; break;
        default: break;
        }

        return bridging_angle;
    };

    // LAMBDA that will fill given polygons with lines, exapand the lines to the nearest anchor, and reconstruct polygons from the newly
    // generated lines
    auto construct_anchored_polygon = [](Polygons bridged_area, Lines anchors, const Flow& bridging_flow, double bridging_angle) {
        auto lines_rotate = [](Lines& lines, double cos_angle, double sin_angle) {
            for (Line& l : lines) {
                double ax = double(l.a.x());
                double ay = double(l.a.y());
                l.a.x()   = coord_t(round(cos_angle * ax - sin_angle * ay));
                l.a.y()   = coord_t(round(cos_angle * ay + sin_angle * ax));
                double bx = double(l.b.x());
                double by = double(l.b.y());
                l.b.x()   = coord_t(round(cos_angle * bx - sin_angle * by));
                l.b.y()   = coord_t(round(cos_angle * by + sin_angle * bx));
            }
        };

        auto segments_overlap = [](coord_t alow, coord_t ahigh, coord_t blow, coord_t bhigh) {
            return (alow >= blow && alow <= bhigh) || (ahigh >= blow && ahigh <= bhigh) || (blow >= alow && blow <= ahigh) ||
                   (bhigh >= alow && bhigh <= ahigh);
        };

        Polygons expanded_bridged_area{};
        double   aligning_angle = -bridging_angle + PI * 0.5;
        {
            polygons_rotate(bridged_area, aligning_angle);
            lines_rotate(anchors, cos(aligning_angle), sin(aligning_angle));
            BoundingBox bb_x = get_extents(bridged_area);
            BoundingBox bb_y = get_extents(anchors);

            const size_t n_vlines = (bb_x.max.x() - bb_x.min.x() + bridging_flow.scaled_spacing() - 1) / bridging_flow.scaled_spacing();
            std::vector<Line> vertical_lines(n_vlines);
            for (size_t i = 0; i < n_vlines; i++) {
                // Orca: Make sure the line is placed in the middle of the extrusion
                // coord_t x           = bb_x.min.x() + i * bridging_flow.scaled_spacing();
                coord_t x           = bb_x.min.x() + (i + 0.5) * bridging_flow.scaled_spacing();
                coord_t y_min       = bb_y.min.y() - bridging_flow.scaled_spacing();
                coord_t y_max       = bb_y.max.y() + bridging_flow.scaled_spacing();
                vertical_lines[i].a = Point{x, y_min};
                vertical_lines[i].b = Point{x, y_max};
            }

            auto anchors_and_walls_tree = AABBTreeLines::LinesDistancer<Line>{std::move(anchors)};
            auto bridged_area_tree      = AABBTreeLines::LinesDistancer<Line>{to_lines(bridged_area)};

            std::vector<std::vector<Line>> polygon_sections(n_vlines);
            for (size_t i = 0; i < n_vlines; i++) {
                auto area_intersections = bridged_area_tree.intersections_with_line<true>(vertical_lines[i]);
                for (int intersection_idx = 0; intersection_idx < int(area_intersections.size()) - 1; intersection_idx++) {
                    if (bridged_area_tree.outside(
                            (area_intersections[intersection_idx].first + area_intersections[intersection_idx + 1].first) / 2) < 0) {
                        polygon_sections[i].emplace_back(area_intersections[intersection_idx].first,
                                                         area_intersections[intersection_idx + 1].first);
                    }
                }
                auto anchors_intersections = anchors_and_walls_tree.intersections_with_line<true>(vertical_lines[i]);

                for (Line& section : polygon_sections[i]) {
                    auto maybe_below_anchor = std::upper_bound(anchors_intersections.rbegin(), anchors_intersections.rend(), section.a,
                                                               [](const Point& a, const std::pair<Point, size_t>& b) {
                                                                   return a.y() > b.first.y();
                                                               });
                    if (maybe_below_anchor != anchors_intersections.rend()) {
                        section.a = maybe_below_anchor->first;
                        section.a.y() -= bridging_flow.scaled_width() * (0.5 + 0.5);
                    }

                    auto maybe_upper_anchor = std::upper_bound(anchors_intersections.begin(), anchors_intersections.end(), section.b,
                                                               [](const Point& a, const std::pair<Point, size_t>& b) {
                                                                   return a.y() < b.first.y();
                                                               });
                    if (maybe_upper_anchor != anchors_intersections.end()) {
                        section.b = maybe_upper_anchor->first;
                        section.b.y() += bridging_flow.scaled_width() * (0.5 + 0.5);
                    }
                }

                for (int section_idx = 0; section_idx < int(polygon_sections[i].size()) - 1; section_idx++) {
                    Line& section_a = polygon_sections[i][section_idx];
                    Line& section_b = polygon_sections[i][section_idx + 1];
                    if (segments_overlap(section_a.a.y(), section_a.b.y(), section_b.a.y(), section_b.b.y())) {
                        section_b.a = section_a.a.y() < section_b.a.y() ? section_a.a : section_b.a;
                        section_b.b = section_a.b.y() < section_b.b.y() ? section_b.b : section_a.b;
                        section_a.a = section_a.b;
                    }
                }

                polygon_sections[i].erase(std::remove_if(polygon_sections[i].begin(), polygon_sections[i].end(),
                                                         [](const Line& s) { return s.a == s.b; }),
                                          polygon_sections[i].end());
                std::sort(polygon_sections[i].begin(), polygon_sections[i].end(),
                          [](const Line& a, const Line& b) { return a.a.y() < b.b.y(); });
            }

            // reconstruct polygon from polygon sections
            struct TracedPoly
            {
                Points lows;
                Points highs;
            };

            std::vector<TracedPoly> current_traced_polys;
            for (const auto& polygon_slice : polygon_sections) {
                std::unordered_set<const Line*> used_segments;
                for (TracedPoly& traced_poly : current_traced_polys) {
                    auto candidates_begin = std::upper_bound(polygon_slice.begin(), polygon_slice.end(), traced_poly.lows.back(),
                                                             [](const Point& low, const Line& seg) { return seg.b.y() > low.y(); });
                    auto candidates_end   = std::upper_bound(polygon_slice.begin(), polygon_slice.end(), traced_poly.highs.back(),
                                                             [](const Point& high, const Line& seg) { return seg.a.y() > high.y(); });

                    bool segment_added = false;
                    for (auto candidate = candidates_begin; candidate != candidates_end && !segment_added; candidate++) {
                        if (used_segments.find(&(*candidate)) != used_segments.end()) {
                            continue;
                        }

                        if ((traced_poly.lows.back() - candidate->a).cast<double>().squaredNorm() <
                            36.0 * double(bridging_flow.scaled_spacing()) * bridging_flow.scaled_spacing()) {
                            traced_poly.lows.push_back(candidate->a);
                        } else {
                            traced_poly.lows.push_back(traced_poly.lows.back() + Point{bridging_flow.scaled_spacing() / 2, 0});
                            traced_poly.lows.push_back(candidate->a - Point{bridging_flow.scaled_spacing() / 2, 0});
                            traced_poly.lows.push_back(candidate->a);
                        }

                        if ((traced_poly.highs.back() - candidate->b).cast<double>().squaredNorm() <
                            36.0 * double(bridging_flow.scaled_spacing()) * bridging_flow.scaled_spacing()) {
                            traced_poly.highs.push_back(candidate->b);
                        } else {
                            traced_poly.highs.push_back(traced_poly.highs.back() + Point{bridging_flow.scaled_spacing() / 2, 0});
                            traced_poly.highs.push_back(candidate->b - Point{bridging_flow.scaled_spacing() / 2, 0});
                            traced_poly.highs.push_back(candidate->b);
                        }
                        segment_added = true;
                        used_segments.insert(&(*candidate));
                    }

                    if (!segment_added) {
                        // Zero overlapping segments, we just close this polygon
                        traced_poly.lows.push_back(traced_poly.lows.back() + Point{bridging_flow.scaled_spacing() / 2, 0});
                        traced_poly.highs.push_back(traced_poly.highs.back() + Point{bridging_flow.scaled_spacing() / 2, 0});
                        Polygon& new_poly = expanded_bridged_area.emplace_back(std::move(traced_poly.lows));
                        new_poly.points.insert(new_poly.points.end(), traced_poly.highs.rbegin(), traced_poly.highs.rend());
                        traced_poly.lows.clear();
                        traced_poly.highs.clear();
                    }
                }

                current_traced_polys.erase(std::remove_if(current_traced_polys.begin(), current_traced_polys.end(),
                                                          [](const TracedPoly& tp) { return tp.lows.empty(); }),
                                           current_traced_polys.end());

                for (const auto& segment : polygon_slice) {
                    if (used_segments.find(&segment) == used_segments.end()) {
                        TracedPoly& new_tp = current_traced_polys.emplace_back();
                        new_tp.lows.push_back(segment.a - Point{bridging_flow.scaled_spacing() / 2, 0});
                        new_tp.lows.push_back(segment.a);
                        new_tp.highs.push_back(segment.b - Point{bridging_flow.scaled_spacing() / 2, 0});
                        new_tp.highs.push_back(segment.b);
                    }
                }
            }

            // add not closed polys
            for (TracedPoly& traced_poly : current_traced_polys) {
                Polygon& new_poly = expanded_bridged_area.emplace_back(std::move(traced_poly.lows));
                new_poly.points.insert(new_poly.points.end(), traced_poly.highs.rbegin(), traced_poly.highs.rend());
            }
            expanded_bridged_area = union_safety_offset(expanded_bridged_area);
        }

        polygons_rotate(expanded_bridged_area, -aligning_angle);
        return expanded_bridged_area;
    };

    tbb::parallel_for(tbb::blocked_range<size_t>(0, clustered_layers_for_threads.size()), [po = static_cast<const PrintObject*>(this),
                                                                                           target_flow_height_factor, &surfaces_by_layer,
                                                                                           &clustered_layers_for_threads,
                                                                                           gather_areas_w_depth, &infill_lines,
                                                                                           determine_bridging_angle,
                                                                                           construct_anchored_polygon](
                                                                                              tbb::blocked_range<size_t> r) {
        PRINT_OBJECT_TIME_LIMIT_MILLIS(PRINT_OBJECT_TIME_LIMIT_DEFAULT);
        for (size_t cluster_idx = r.begin(); cluster_idx < r.end(); cluster_idx++) {
            for (size_t job_idx = 0; job_idx < clustered_layers_for_threads[cluster_idx].size(); job_idx++) {
                size_t       lidx  = clustered_layers_for_threads[cluster_idx][job_idx];
                const Layer* layer = po->get_layer(lidx);
                // this thread has exclusive access to all surfaces in layers enumerated in
                // clustered_layers_for_threads[cluster_idx]

                // Presort the candidate polygons. This will help choose the same angle for neighbournig surfaces, that
                // would otherwise compete over anchoring sparse infill lines, leaving one area unachored
                std::sort(surfaces_by_layer[lidx].begin(), surfaces_by_layer[lidx].end(),
                          [](const CandidateSurface& left, const CandidateSurface& right) {
                              auto a = get_extents(left.new_polys);
                              auto b = get_extents(right.new_polys);

                              if (a.min.x() == b.min.x()) {
                                  return a.min.y() < b.min.y();
                              };
                              return a.min.x() < b.min.x();
                          });
                if (surfaces_by_layer[lidx].size() > 2) {
                    Vec2d origin = get_extents(surfaces_by_layer[lidx].front().new_polys).max.cast<double>();
                    std::stable_sort(surfaces_by_layer[lidx].begin() + 1, surfaces_by_layer[lidx].end(),
                                     [origin](const CandidateSurface& left, const CandidateSurface& right) {
                                         auto a = get_extents(left.new_polys);
                                         auto b = get_extents(right.new_polys);

                                         return (origin - a.min.cast<double>()).squaredNorm() <
                                                (origin - b.min.cast<double>()).squaredNorm();
                                     });
                }

                // Gather deep infill areas, where thick bridges fit
                coordf_t spacing            = surfaces_by_layer[lidx].front().region->bridging_flow(frSolidInfill, true).scaled_spacing();
                coordf_t target_flow_height = surfaces_by_layer[lidx].front().region->bridging_flow(frSolidInfill, true).height() *
                                              target_flow_height_factor;
                Polygons deep_infill_area = gather_areas_w_depth(po, lidx, target_flow_height);

                {
                    // Now also remove area that has been already filled on lower layers by bridging expansion - For this
                    // reason we did the clustering of layers per thread.
                    Polygons filled_polyons_on_lower_layers;
                    double   bottom_z = layer->print_z - target_flow_height - EPSILON;
                    if (job_idx > 0) {
                        for (int lower_job_idx = job_idx - 1; lower_job_idx >= 0; lower_job_idx--) {
                            size_t       lower_layer_idx = clustered_layers_for_threads[cluster_idx][lower_job_idx];
                            const Layer* lower_layer     = po->get_layer(lower_layer_idx);
                            if (lower_layer->print_z >= bottom_z) {
                                for (const auto& c : surfaces_by_layer[lower_layer_idx]) {
                                    filled_polyons_on_lower_layers.insert(filled_polyons_on_lower_layers.end(), c.new_polys.begin(),
                                                                          c.new_polys.end());
                                }
                            } else {
                                break;
                            }
                        }
                    }
                    deep_infill_area = diff(deep_infill_area, filled_polyons_on_lower_layers);
                }

                deep_infill_area = expand(deep_infill_area, spacing * 1.5);

                // Now gather expansion polygons - internal infill on current layer, from which we can cut off anchors
                Polygons lightning_area;
                Polygons expansion_area;
                Polygons total_fill_area;
                Polygons total_top_area;
                for (const LayerRegion* region : layer->regions()) {
                    Polygons top_polys = to_polygons(region->fill_surfaces.filter_by_types({stTop}));
                    total_top_area.insert(total_top_area.end(), top_polys.begin(), top_polys.end());
                    Polygons internal_polys = to_polygons(region->fill_surfaces.filter_by_types({stInternal, stInternalSolid}));
                    expansion_area.insert(expansion_area.end(), internal_polys.begin(), internal_polys.end());
                    Polygons fill_polys = to_polygons(region->fill_expolygons);
                    total_fill_area.insert(total_fill_area.end(), fill_polys.begin(), fill_polys.end());
                    if (region->region().config().sparse_infill_pattern == ipLightning) {
                        Polygons l = to_polygons(region->fill_surfaces.filter_by_type(stInternal));
                        lightning_area.insert(lightning_area.end(), l.begin(), l.end());
                    }
                }
                total_fill_area                     = closing(total_fill_area, float(SCALED_EPSILON));
                expansion_area                      = closing(expansion_area, float(SCALED_EPSILON));
                expansion_area                      = intersection(expansion_area, deep_infill_area);
                Polylines anchors                   = intersection_pl(infill_lines[lidx - 1], shrink(expansion_area, spacing));
                Polygons  internal_unsupported_area = shrink(deep_infill_area, spacing * 4.5);

#ifdef DEBUG_BRIDGE_OVER_INFILL
                debug_draw(std::to_string(lidx) + "_" + std::to_string(cluster_idx) + "_" + std::to_string(job_idx) + "_" + "_total_area",
                           to_lines(total_fill_area), to_lines(expansion_area), to_lines(deep_infill_area), to_lines(anchors));
#endif

                std::map<coord_t, Polylines> fill_boundary_by_spacing;
                std::vector<CandidateSurface> expanded_surfaces;
                expanded_surfaces.reserve(surfaces_by_layer[lidx].size());
                for (const CandidateSurface& candidate : surfaces_by_layer[lidx]) {
                    const Flow& flow              = candidate.region->bridging_flow(frSolidInfill, true);
                    Polygons    area_to_be_bridge = expand(candidate.new_polys, flow.scaled_spacing());
                    area_to_be_bridge             = intersection(area_to_be_bridge, deep_infill_area);

                    area_to_be_bridge.erase(std::remove_if(area_to_be_bridge.begin(), area_to_be_bridge.end(),
                                                           [internal_unsupported_area](const Polygon& p) {
                                                               return intersection({p}, internal_unsupported_area).empty();
                                                           }),
                                            area_to_be_bridge.end());

                    Polygons limiting_area = union_(area_to_be_bridge, expansion_area);

                    if (area_to_be_bridge.empty())
                        continue;

                    const coord_t bridge_spacing = flow.scaled_spacing();
                    bool inserted = false;
                    auto boundary_it = fill_boundary_by_spacing.end();
                    std::tie(boundary_it, inserted) = fill_boundary_by_spacing.try_emplace(bridge_spacing);
                    if (inserted)
                        boundary_it->second = to_polylines(expand(total_fill_area, 1.3 * bridge_spacing));
                    Polylines boundary_plines = boundary_it->second;
                    {
                        Polylines limiting_plines = to_polylines(expand(limiting_area, 0.3f * float(flow.scaled_spacing())));
                        boundary_plines.insert(boundary_plines.end(), limiting_plines.begin(), limiting_plines.end());
                    }

#ifdef DEBUG_BRIDGE_OVER_INFILL
                    int r = rand();
                    debug_draw(std::to_string(lidx) + "_" + std::to_string(cluster_idx) + "_" + std::to_string(job_idx) + "_" +
                                   "_anchors_" + std::to_string(r),
                               to_lines(area_to_be_bridge), to_lines(boundary_plines), to_lines(anchors), to_lines(expansion_area));
#endif

                    double bridging_angle = 0;
                    if (!anchors.empty()) {
                        bridging_angle = determine_bridging_angle(area_to_be_bridge, to_lines(anchors),
                                                                  candidate.region->region().config().sparse_infill_pattern.value,
                                                                  candidate.region->region().config().infill_direction.value);
                    } else {
                        // use expansion boundaries as anchors.
                        // Also, use Infill pattern that is neutral for angle determination, since there are no infill lines.
                        bridging_angle = determine_bridging_angle(area_to_be_bridge, to_lines(boundary_plines), InfillPattern::ipLine, 0);
                    }

                    boundary_plines.insert(boundary_plines.end(), anchors.begin(), anchors.end());
                    if (!lightning_area.empty() && !intersection(area_to_be_bridge, lightning_area).empty()) {
                        boundary_plines = intersection_pl(boundary_plines, expand(area_to_be_bridge, scale_(10)));
                    }
                    Polygons bridging_area = construct_anchored_polygon(area_to_be_bridge, to_lines(boundary_plines), flow, bridging_angle);

                    // Check collision with other expanded surfaces
                    {
                        bool     reconstruct       = false;
                        Polygons tmp_expanded_area = expand(bridging_area, 3.0 * flow.scaled_spacing());
                        for (const CandidateSurface& s : expanded_surfaces) {
                            if (!intersection(s.new_polys, tmp_expanded_area).empty()) {
                                bridging_angle = s.bridge_angle;
                                reconstruct    = true;
                                break;
                            }
                        }
                        if (reconstruct) {
                            bridging_area = construct_anchored_polygon(area_to_be_bridge, to_lines(boundary_plines), flow, bridging_angle);
                        }
                    }

                    // Orca: Keep fine details for better anchoring
                    // bridging_area         = opening(bridging_area, flow.scaled_spacing());
                    bridging_area  = opening(bridging_area, flow.scaled_spacing() * 0.75);
                    bridging_area  = closing(bridging_area, flow.scaled_spacing());
                    bridging_area  = intersection(bridging_area, limiting_area);
                    bridging_area  = intersection(bridging_area, total_fill_area);
                    bridging_area  = diff(bridging_area, total_top_area);
                    // BBL: clipping can leave narrow fragments. Filter them before reserving the bridge area.
                    bridging_area  = opening(bridging_area, bridge_spacing);
                    bridging_area  = closing(bridging_area, bridge_spacing);
                    expansion_area = diff(expansion_area, bridging_area);

#ifdef DEBUG_BRIDGE_OVER_INFILL
                    debug_draw(std::to_string(lidx) + "_" + std::to_string(cluster_idx) + "_" + std::to_string(job_idx) + "_" +
                                   "_expanded_bridging" + std::to_string(r),
                               to_lines(layer->lslices), to_lines(boundary_plines), to_lines(candidate.new_polys), to_lines(bridging_area));
#endif

                    expanded_surfaces.push_back(CandidateSurface(candidate.original_surface, candidate.layer_index, bridging_area,
                                                                 candidate.region, bridging_angle));
                }
                surfaces_by_layer[lidx].swap(expanded_surfaces);
                expanded_surfaces.clear();
            }
        }
    });

    BOOST_LOG_TRIVIAL(info) << "Bridge over infill - Directions and expanded surfaces computed" << log_memory_info();

    tbb::parallel_for(tbb::blocked_range<size_t>(0, this->layers().size()), [po = this, &surfaces_by_layer](tbb::blocked_range<size_t> r) {
        PRINT_OBJECT_TIME_LIMIT_MILLIS(PRINT_OBJECT_TIME_LIMIT_DEFAULT);
        for (size_t lidx = r.begin(); lidx < r.end(); lidx++) {
            if (surfaces_by_layer.find(lidx) == surfaces_by_layer.end() && surfaces_by_layer.find(lidx + 1) == surfaces_by_layer.end())
                continue;
            Layer* layer = po->get_layer(lidx);

            Polygons cut_from_infill{};
            if (surfaces_by_layer.find(lidx) != surfaces_by_layer.end()) {
                for (const auto& surface : surfaces_by_layer.at(lidx)) {
                    cut_from_infill.insert(cut_from_infill.end(), surface.new_polys.begin(), surface.new_polys.end());
                }
            }

            Polygons additional_ensuring_areas{};
            if (surfaces_by_layer.find(lidx + 1) != surfaces_by_layer.end()) {
                for (const auto& surface : surfaces_by_layer.at(lidx + 1)) {
                    auto additional_area = diff(surface.new_polys,
                                                shrink(surface.new_polys, surface.region->flow(frSolidInfill).scaled_spacing()));
                    additional_ensuring_areas.insert(additional_ensuring_areas.end(), additional_area.begin(), additional_area.end());
                }
            }

            for (LayerRegion* region : layer->regions()) {
                Surfaces new_surfaces;

                Polygons near_perimeters = to_polygons(union_safety_offset_ex(to_polygons(region->fill_surfaces.surfaces)));
                near_perimeters          = diff(near_perimeters, shrink(near_perimeters, region->flow(frSolidInfill).scaled_spacing()));
                ExPolygons additional_ensuring = intersection_ex(additional_ensuring_areas, near_perimeters);

                SurfacesPtr internal_infills     = region->fill_surfaces.filter_by_type(stInternal);
                ExPolygons  new_internal_infills = diff_ex(internal_infills, cut_from_infill);
                new_internal_infills             = diff_ex(new_internal_infills, additional_ensuring);
                for (const ExPolygon& ep : new_internal_infills) {
                    new_surfaces.emplace_back(stInternal, ep);
                }

                SurfacesPtr internal_solids = region->fill_surfaces.filter_by_type(stInternalSolid);
                if (surfaces_by_layer.find(lidx) != surfaces_by_layer.end()) {
                    for (const CandidateSurface& cs : surfaces_by_layer.at(lidx)) {
                        for (const Surface* surface : internal_solids) {
                            if (cs.original_surface == surface) {
                                Surface tmp{*surface, {}};
                                tmp.surface_type = stInternalBridge;
                                tmp.bridge_angle = cs.bridge_angle;
                                for (const ExPolygon& ep : union_ex(cs.new_polys)) {
                                    new_surfaces.emplace_back(tmp, ep);
                                }
                                break;
                            }
                        }
                    }
                }
                ExPolygons new_internal_solids = to_expolygons(internal_solids);
                new_internal_solids.insert(new_internal_solids.end(), additional_ensuring.begin(), additional_ensuring.end());
                new_internal_solids = diff_ex(new_internal_solids, cut_from_infill);
                new_internal_solids = union_safety_offset_ex(new_internal_solids);
                for (const ExPolygon& ep : new_internal_solids) {
                    new_surfaces.emplace_back(stInternalSolid, ep);
                }

#ifdef DEBUG_BRIDGE_OVER_INFILL
                debug_draw("Aensuring_" + std::to_string(reinterpret_cast<uint64_t>(&region)), to_polylines(additional_ensuring),
                           to_polylines(near_perimeters), to_polylines(to_polygons(internal_infills)),
                           to_polylines(to_polygons(internal_solids)));
                debug_draw("Aensuring_" + std::to_string(reinterpret_cast<uint64_t>(&region)) + "_new", to_polylines(additional_ensuring),
                           to_polylines(near_perimeters), to_polylines(to_polygons(new_internal_infills)),
                           to_polylines(to_polygons(new_internal_solids)));
#endif

                region->fill_surfaces.remove_types({stInternalSolid, stInternal});
                region->fill_surfaces.append(new_surfaces);
            }
        }
    });

    BOOST_LOG_TRIVIAL(info) << "Bridge over infill - End" << log_memory_info();

} // void PrintObject::bridge_over_infill()

static void clamp_exturder_to_default(ConfigOptionInt& opt, size_t num_extruders)
{
    if (opt.value > (int) num_extruders)
        // assign the default extruder
        opt.value = 1;
}

static void apply_process_variant_option(ConfigOption* target,
                                         const DynamicPrintConfig& local_config,
                                         const std::string& key,
                                         const std::vector<int>& process_variant_source_indices,
                                         const DynamicPrintConfig* process_variant_context)
{
    const ConfigOption* source = local_config.option(key);
    if (target == nullptr || source == nullptr)
        return;
    if (process_variant_context != nullptr &&
        has_nozzle_type_parameters(*process_variant_context) &&
        print_options_with_variant.count(key) != 0 && !is_process_variant_selector(key)) {
        const auto* selected_specs = process_variant_context->option<ConfigOptionStrings>("print_nozzle_types");
        auto* target_values = dynamic_cast<ConfigOptionVectorBase*>(target);
        const auto* source_values = dynamic_cast<const ConfigOptionVectorBase*>(source);
        if (selected_specs == nullptr || selected_specs->empty() || target_values == nullptr ||
            source_values == nullptr || target_values->type() != source_values->type())
            throw ConfigurationError("Invalid shared process override: " + key);
        // Resolve all rows before modifying the destination. Local row order and
        // row count are independent of both physical nozzles and the global table.
        std::vector<int> local_indices;
        local_indices.reserve(selected_specs->size());
        for (size_t physical = 0; physical < selected_specs->size(); ++physical)
            local_indices.push_back(local_process_parameter_value_index(
                local_config, *process_variant_context, key, physical));
        if (target_values->size() != selected_specs->size()) {
            std::unique_ptr<ConfigOption> inherited(target_values->clone());
            target_values->resize(selected_specs->size(), inherited.get());
        }
        for (size_t physical = 0; physical < local_indices.size(); ++physical)
            if (local_indices[physical] >= 0)
                target_values->set_at(source_values, physical, size_t(local_indices[physical]));
        return;
    }
    if (source->is_scalar() || process_variant_source_indices.empty() ||
        print_options_with_variant.count(key) == 0) {
        target->set(source);
        return;
    }

    auto* target_values = dynamic_cast<ConfigOptionVectorBase*>(target);
    const auto* source_values = dynamic_cast<const ConfigOptionVectorBase*>(source);
    if (target_values == nullptr || source_values == nullptr || target_values->type() != source_values->type())
        return;

    if (target_values->size() != process_variant_source_indices.size()) {
        std::unique_ptr<ConfigOption> default_value(target_values->clone());
        target_values->resize(process_variant_source_indices.size(), default_value.get());
    }
    for (size_t physical_index = 0; physical_index < process_variant_source_indices.size(); ++physical_index) {
        const int mapped_source_index = process_variant_source_indices[physical_index];
        // Programmatic calibration paths historically store a single common
        // object value. Keep that well-defined legacy form working, while a
        // multi-row sparse vector must match an exact Process source row.
        const size_t source_index = source_values->size() == 1
            ? 0 : size_t(std::max(0, mapped_source_index));
        if (mapped_source_index >= 0 && source_index < source_values->size()) {
            if (!source_values->is_nil(source_index))
                target_values->set_at(source_values, physical_index, source_index);
        } else {
            BOOST_LOG_TRIVIAL(warning) << "Process variant object override has no source row: key="
                                       << key << ", source_index=" << mapped_source_index
                                       << ", source_size=" << source_values->size();
        }
    }
}

PrintObjectConfig PrintObject::object_config_from_model_object(const PrintObjectConfig& default_object_config,
                                                               const ModelObject&       object,
                                                               size_t                   num_extruders,
                                                               const std::vector<int>&   process_variant_source_indices,
                                                               const DynamicPrintConfig* process_variant_context)
{
    PrintObjectConfig config = default_object_config;
    {
        DynamicPrintConfig src_normalized(object.config.get());
        src_normalized.normalize_fdm();
        for (const std::string& key : src_normalized.keys())
            apply_process_variant_option(config.option(key, false), src_normalized, key,
                                         process_variant_source_indices, process_variant_context);
    }
    // Clamp invalid extruders to the default extruder (with index 1).
    clamp_exturder_to_default(config.support_filament, num_extruders);
    clamp_exturder_to_default(config.support_interface_filament, num_extruders);
    return config;
}

const std::string                                                    key_extruder{"extruder"};
static constexpr const std::initializer_list<const std::string_view> keys_extruders{"sparse_infill_filament"sv, "solid_infill_filament"sv,
                                                                                    "wall_filament"sv};

static bool is_default_role_filament(int filament)
{
    return filament == 0;
}

struct RoleFilamentOverrideState
{
    bool sparse_infill { false };
    bool solid_infill { false };
    bool wall { false };
};

enum class ExtruderRoleApplyMode
{
    FillDefaultOnly,
    OverrideInherited,
};

static bool is_explicit_role_filament_value(int filament)
{
    return filament > 0;
}

static RoleFilamentOverrideState role_filament_override_state(const PrintRegionConfig& config)
{
    return {is_explicit_role_filament_value(config.sparse_infill_filament.value),
            is_explicit_role_filament_value(config.solid_infill_filament.value),
            is_explicit_role_filament_value(config.wall_filament.value)};
}

static void apply_to_print_region_config(PrintRegionConfig&         out,
                                         const DynamicPrintConfig&  in,
                                         RoleFilamentOverrideState& role_state,
                                         const std::vector<int>&    process_variant_source_indices,
                                         const DynamicPrintConfig*  process_variant_context,
                                         ExtruderRoleApplyMode      extruder_mode = ExtruderRoleApplyMode::FillDefaultOnly,
                                         int                       ignored_wall_filament = 0)
{
    // 1) Copy the "extruder" key as a default to the role-specific filament
    // fields. Explicit wall/sparse/solid filament settings override this
    // fallback below.
    auto* opt_extruder = in.opt<ConfigOptionInt>(key_extruder);
    if (opt_extruder)
        if (int extruder = opt_extruder->value; extruder != 0) {
            const bool override_inherited = extruder_mode == ExtruderRoleApplyMode::OverrideInherited;
            if (!role_state.sparse_infill && (override_inherited || is_default_role_filament(out.sparse_infill_filament.value)))
                out.sparse_infill_filament.value = extruder;
            if (!role_state.solid_infill && (override_inherited || is_default_role_filament(out.solid_infill_filament.value)))
                out.solid_infill_filament.value = extruder;
            if (!role_state.wall && (override_inherited || is_default_role_filament(out.wall_filament.value)))
                out.wall_filament.value = extruder;
        }

    // 2) Copy the rest of the values.
    for (auto it = in.cbegin(); it != in.cend(); ++it)
        if (it->first != key_extruder)
            if (ConfigOption* my_opt = out.option(it->first, false); my_opt != nullptr) {
                if (one_of(it->first, keys_extruders)) {
                    const int extruder = static_cast<const ConfigOptionInt*>(it->second.get())->value;
                    if (is_explicit_role_filament_value(extruder) &&
                        !(it->first == "wall_filament" && extruder == ignored_wall_filament)) {
                        my_opt->setInt(extruder);
                        if (it->first == "sparse_infill_filament")
                            role_state.sparse_infill = true;
                        else if (it->first == "solid_infill_filament")
                            role_state.solid_infill = true;
                        else if (it->first == "wall_filament")
                            role_state.wall = true;
                    }
                } else {
                    apply_process_variant_option(my_opt, in, it->first,
                                                 process_variant_source_indices, process_variant_context);
                }
            }
}

static void apply_explicit_role_extruder(PrintRegionConfig& out, const DynamicPrintConfig& in, RoleFilamentOverrideState& role_state)
{
    auto* opt_extruder = in.opt<ConfigOptionInt>(key_extruder);
    if (opt_extruder == nullptr)
        return;
    const int extruder = opt_extruder->value;
    if (extruder == 0)
        return;

    // Treat an explicit "extruder" key as a role-wide material selection.
    // Role-specific filament keys may still override it below.
    out.sparse_infill_filament.value = extruder;
    out.solid_infill_filament.value  = extruder;
    out.wall_filament.value          = extruder;
    role_state.sparse_infill         = true;
    role_state.solid_infill          = true;
    role_state.wall                  = true;
}

PrintRegionConfig region_config_from_model_volume(const PrintRegionConfig&  default_or_parent_region_config,
                                                  const DynamicPrintConfig* layer_range_config,
                                                  const ModelVolume&        volume,
                                                  size_t                    num_extruders,
                                                  const std::vector<int>&   process_variant_source_indices,
                                                  int                       ignored_legacy_wall_filament, const DynamicPrintConfig *process_variant_context)
{
    PrintRegionConfig         config     = default_or_parent_region_config;
    RoleFilamentOverrideState role_state = role_filament_override_state(config);

    // Modifier volume extruder is a local override of the parent region material.
    if (volume.is_modifier())
        apply_explicit_role_extruder(config, volume.config.get(), role_state);

    // Ignore only the legacy binding mirrored in model-part wall assignments.
    // Material, modifier and layer-range overrides retain normal inheritance.
    const int ignored_wall = volume.is_model_part() ? ignored_legacy_wall_filament : 0;
    if (volume.is_model_part()) {
        // Override the Print defaults with the object's region settings.
        apply_to_print_region_config(config, volume.get_object()->config.get(), role_state,
                                     process_variant_source_indices, process_variant_context, ExtruderRoleApplyMode::FillDefaultOnly, ignored_wall);
    }
    apply_to_print_region_config(config, volume.config.get(), role_state,
                                 process_variant_source_indices,
                                 process_variant_context,
                                 volume.is_model_part() ? ExtruderRoleApplyMode::OverrideInherited : ExtruderRoleApplyMode::FillDefaultOnly,
                                 ignored_wall);
    if (!volume.material_id().empty())
        apply_to_print_region_config(config, volume.material()->config.get(), role_state, process_variant_source_indices, process_variant_context);
    if (layer_range_config != nullptr) {
        // Not applicable to modifiers.
        assert(volume.is_model_part());
        apply_explicit_role_extruder(config, *layer_range_config, role_state);
        apply_to_print_region_config(config, *layer_range_config, role_state, process_variant_source_indices, process_variant_context);
    }
    // Clamp invalid extruders to the default extruder (with index 1).
    clamp_exturder_to_default(config.sparse_infill_filament, num_extruders);
    clamp_exturder_to_default(config.wall_filament, num_extruders);
    clamp_exturder_to_default(config.solid_infill_filament, num_extruders);
    if (config.sparse_infill_density.value < 0.00011f)
        // Switch of infill for very low infill rates, also avoid division by zero in infill generator for these very low rates.
        // See GH issue #5910.
        config.sparse_infill_density.value = 0;
    else
        config.sparse_infill_density.value = std::min(config.sparse_infill_density.value, 100.);
    if (config.fuzzy_skin.value != FuzzySkinType::None &&
        (config.fuzzy_skin_point_distance.value < 0.01 || config.fuzzy_skin_thickness.value < 0.001))
        config.fuzzy_skin.value = FuzzySkinType::None;
    return config;
}

struct POProfiler
{
    uint32_t duration1;
    uint32_t duration2;
};

void PrintObject::generate_support_preview()
{
    POProfiler profiler;

    boost::posix_time::ptime ts1 = boost::posix_time::microsec_clock::local_time();
    this->slice();
    boost::posix_time::ptime ts2 = boost::posix_time::microsec_clock::local_time();
    profiler.duration1           = (ts2 - ts1).total_milliseconds();

    this->generate_support_material();
    boost::posix_time::ptime ts3 = boost::posix_time::microsec_clock::local_time();
    profiler.duration2           = (ts3 - ts2).total_milliseconds();
}

void PrintObject::update_slicing_parameters()
{
    if (!m_slicing_params.valid)
        m_slicing_params = this->compute_slicing_parameters(this->print()->single_diameter_layering_nozzle());
}

SlicingParameters PrintObject::compute_slicing_parameters(double single_diameter_layering_nozzle) const
{
    const std::vector<unsigned int> object_physical = this->object_extruders();
    // A single-tool object can use its own physical layers even when other objects use different diameters.
    if (m_print->uses_per_object_sequential_layering()) {
        const unsigned int filament = m_print->sequential_filament(*this);
        if (filament > 0)
            single_diameter_layering_nozzle = get_physical_nozzle_diameter(m_print->config(), filament - 1);
    } else if (m_print->uses_per_object_vase_layering() && num_printing_regions() == 1) {
        const int filament = printing_region(0).config().wall_filament.value;
        if (filament > 0 && size_t(filament) <= m_print->config().filament_diameter.size())
            single_diameter_layering_nozzle = get_physical_nozzle_diameter(m_print->config(), filament - 1);
    }
    const int subdivision = has_nozzle_type_parameters(m_print->config()) ?
        layer_grid_subdivision(m_print->full_print_config()) : 1;
    const int multiplier = single_diameter_layering_nozzle > EPSILON ?
        nozzle_layer_band_size(m_print->config(), single_diameter_layering_nozzle,
                               m_config.layer_height.value / double(std::max(1, subdivision))) : 1;
    const std::vector<unsigned int> support_physical =
        this->print()->physical_support_extruders_for_runtime(
            static_cast<unsigned int>(m_config.support_filament.value), object_physical);
    const std::vector<unsigned int> interface_physical =
        this->print()->physical_support_extruders_for_runtime(
            static_cast<unsigned int>(m_config.support_interface_filament.value), object_physical);
    return SlicingParameters::create_from_config(this->print()->config(), m_config, this->model_object()->max_z(),
                                                 object_physical, support_physical, interface_physical, this->print()->shrinkage_compensation(),
                                                 subdivision, multiplier, single_diameter_layering_nozzle);
}

// Preview-only callers do not own a Print snapshot, so rebuild just enough of
// the N physical + M FullSpectrum + T Texture namespace to classify their
// runtime IDs. The returned IDs are always validated, zero-based machine tools.
static std::vector<unsigned int> preview_physical_filaments(
    const VirtualFilamentResolver        &resolver,
    size_t                                num_physical,
    const std::vector<unsigned int>       &runtime_filaments_0based,
    bool                                  support_role)
{
    std::vector<unsigned int> physical_filaments_0based;
    for (const unsigned int runtime_id_0based : runtime_filaments_0based) {
        if (runtime_id_0based == std::numeric_limits<unsigned int>::max())
            throw SlicingError("Preview slicing encountered an invalid zero-based filament ID.");

        const ResolvedVirtualFilament resolved =
            resolver.resolve_with_physical_candidates(runtime_id_0based + 1);
        if (resolved.status != VirtualFilamentStatus::Ready)
            throw SlicingError(support_role ?
                "Preview slicing references an unavailable support filament." :
                "Preview slicing references an unavailable object filament.");

        switch (resolved.kind) {
        case VirtualFilamentKind::Physical:
        case VirtualFilamentKind::FullSpectrum:
            break;
        case VirtualFilamentKind::TextureMappingZone:
            if (support_role)
                throw SlicingError("Texture Mapping filaments cannot be assigned to support roles.");
            break;
        case VirtualFilamentKind::NoAssignment:
        case VirtualFilamentKind::Invalid:
            throw SlicingError("Preview slicing references an invalid filament assignment.");
        }

        if (resolved.potential_physical_ids_1based.empty())
            throw SlicingError("Preview slicing filament has no physical component.");
        for (const unsigned int physical_id_1based : resolved.potential_physical_ids_1based) {
            if (physical_id_1based == 0 || size_t(physical_id_1based) > num_physical)
                throw SlicingError("Preview slicing filament references an invalid physical component.");
            physical_filaments_0based.emplace_back(physical_id_1based - 1);
        }
    }
    sort_remove_duplicates(physical_filaments_0based);
    return physical_filaments_0based;
}

// Orca: XYZ shrinkage compensation has introduced the const Vec3d &object_shrinkage_compensation parameter to the function below
SlicingParameters PrintObject::slicing_parameters(const DynamicPrintConfig& full_config,
                                                  const ModelObject&        model_object,
                                                  float                     object_max_z,
                                                  const Vec3d&              object_shrinkage_compensation)
{
    PrintConfig       print_config;
    PrintObjectConfig object_config;
    PrintRegionConfig default_region_config;
    std::vector<int> process_variant_source_indices;
    if (const auto* indices = full_config.option<ConfigOptionInts>("process_variant_source_indices"))
        process_variant_source_indices = indices->values;
    print_config.apply(full_config, true);
    object_config.apply(full_config, true);
    default_region_config.apply(full_config, true);
    // BBS
    size_t filament_extruders = print_config.filament_diameter.size();
    object_config = object_config_from_model_object(object_config, model_object, filament_extruders,
                                                     process_variant_source_indices, &full_config);

    std::vector<unsigned int> object_extruders;
    for (const ModelVolume* model_volume : model_object.volumes)
        if (model_volume->is_model_part()) {
            PrintRegion::collect_object_printing_extruders(print_config,
                                                           region_config_from_model_volume(default_region_config, nullptr, *model_volume, filament_extruders, process_variant_source_indices, 0, &full_config),
                                                           object_config.brim_type != btNoBrim && object_config.brim_width > 0.,
                                                           object_extruders);
            for (const std::pair<const t_layer_height_range, ModelConfig>& range_and_config : model_object.layer_config_ranges)
                if (range_and_config.second.has("wall_filament") ||
                    range_and_config.second.has("sparse_infill_filament") ||
                    range_and_config.second.has("solid_infill_filament"))
                    PrintRegion::collect_object_printing_extruders(print_config,
                                                                   region_config_from_model_volume(default_region_config, &range_and_config.second.get(), *model_volume, filament_extruders, process_variant_source_indices, 0, &full_config),
                                                                   object_config.brim_type != btNoBrim && object_config.brim_width > 0.,
                                                                   object_extruders);
        }
    sort_remove_duplicates(object_extruders);
    // FIXME add painting extruders

    std::vector<std::string> physical_filament_colours = print_config.filament_colour.values;
    physical_filament_colours.resize(filament_extruders, "#26A69A");
    MixedFilamentManager preview_mixed_filaments;
    preview_mixed_filaments.load_custom_entries(
        print_config.mixed_filament_definitions.value, physical_filament_colours);
    TextureMappingManager preview_texture_mapping;
    preview_texture_mapping.load_definitions(
        print_config.texture_mapping_definitions.value,
        texture_mapping_id_context(filament_extruders, preview_mixed_filaments));
    const VirtualFilamentResolver preview_resolver(
        filament_extruders, preview_mixed_filaments, preview_texture_mapping);

    if (const TextureMappingZone *bound =
            active_texture_mapping_object_zone(model_object,
                                        preview_texture_mapping);
        bound != nullptr && bound->zone_id_1based)
        object_extruders = {*bound->zone_id_1based - 1};
    else if (inactive_legacy_texture_mapping_wall(model_object, preview_texture_mapping) != 0) {
        // The initial region scan cannot classify old virtual wall bindings.
        // Recollect ordinary tools after resolving the preview namespace.
        object_extruders = collect_object_body_runtime_filaments(
            model_object, full_config, preview_texture_mapping);
        for (unsigned int &runtime_id : object_extruders)
            --runtime_id;
    }
    object_extruders = preview_physical_filaments(
        preview_resolver, filament_extruders, object_extruders, false);
    const std::vector<unsigned int> automatic_support_candidates =
        !object_extruders.empty() ? object_extruders :
        (filament_extruders > 0 ? std::vector<unsigned int>{0} :
                                 std::vector<unsigned int>{});
    const auto resolve_support = [&](int runtime_id_1based) {
        if (runtime_id_1based < 0)
            throw SlicingError("Preview slicing references a negative support filament ID.");
        if (runtime_id_1based == 0) {
            if (automatic_support_candidates.empty())
                throw SlicingError("Preview slicing has no physical tool for automatic support.");
            return automatic_support_candidates;
        }
        return preview_physical_filaments(
            preview_resolver, filament_extruders,
            {static_cast<unsigned int>(runtime_id_1based - 1)}, true);
    };
    const std::vector<unsigned int> support_extruders =
        resolve_support(object_config.support_filament.value);
    const std::vector<unsigned int> support_interface_extruders =
        resolve_support(object_config.support_interface_filament.value);

    if (object_max_z <= 0.f)
        object_max_z = (float) model_object.raw_bounding_box().size().z();
    return SlicingParameters::create_from_config(
        print_config, object_config, object_max_z, object_extruders,
        support_extruders, support_interface_extruders,
        object_shrinkage_compensation);
}

// returns 0-based indices of extruders used to print the object (without brim, support and other helper extrusions)
std::vector<unsigned int> PrintObject::object_extruders() const
{
    std::vector<unsigned int> extruders;
    extruders.reserve(this->all_regions().size() * 3);
#if 0
    for (const PrintRegion &region : this->all_regions())
        region.collect_object_printing_extruders(*this->print(), extruders);
#else
    const ModelObject* mo = this->model_object();
    if (const TextureMappingZone *bound =
            active_texture_mapping_object_zone(
                *mo, this->print()->texture_mapping_manager());
        bound != nullptr && bound->zone_id_1based)
        return this->print()->physical_extruders_for_runtime(
            {*bound->zone_id_1based - 1});
    for (const ModelVolume* mv : mo->volumes) {
        std::vector<int> volume_extruders = mv->get_extruders();
        for (int extruder : volume_extruders) {
            assert(extruder > 0);
            extruders.push_back(extruder - 1);
        }
    }
#endif
    sort_remove_duplicates(extruders);
    return this->print()->physical_extruders_for_runtime(extruders);
}

bool PrintObject::update_layer_height_profile(const ModelObject&       model_object,
                                              const SlicingParameters& slicing_parameters,
                                              std::vector<coordf_t>&   layer_height_profile)
{
    bool updated = false;

    if (layer_height_profile.empty()) {
        // use the constructor because the assignement is crashing on ASAN OsX
        layer_height_profile = std::vector<coordf_t>(model_object.layer_height_profile.get());
        // Convert authored curves once when copying them into the slicing workspace.
        if (slicing_parameters.layer_grid_subdivision != slicing_parameters.layer_grid_multiplier)
            for (size_t i = 1; i < layer_height_profile.size(); i += 2)
                layer_height_profile[i] = slicing_parameters.to_layer_height(layer_height_profile[i]);
        //        layer_height_profile = model_object.layer_height_profile;
        // The layer height returned is sampled with high density for the UI layer height painting
        // and smoothing tool to work.
        updated = true;
    }

    // Verify the layer_height_profile.
    if (!layer_height_profile.empty() &&
        // Must not be of even length.
        ((layer_height_profile.size() & 1) != 0 ||
         // Last entry must be at the top of the object. The profile is stored in object-local Z,
         // so raft/contact offsets in object_print_z_min must not be included here.
         std::abs(layer_height_profile[layer_height_profile.size() - 2] - slicing_parameters.object_print_z_height()) > 1e-3))
        layer_height_profile.clear();

    if (layer_height_profile.empty() || (slicing_parameters.first_object_layer_height_fixed() &&
                                         !is_approx(layer_height_profile[1], slicing_parameters.first_object_layer_height))) {
        // layer_height_profile = layer_height_profile_adaptive(slicing_parameters, model_object.layer_config_ranges, model_object.volumes);
        layer_height_profile = layer_height_profile_from_ranges(slicing_parameters, model_object.layer_config_ranges);
        // The layer height profile is already compressed.
        updated = true;
    }

    return updated;
}
// BBS:
void PrintObject::get_certain_layers(float start, float end, std::vector<LayerPtrs>& out, std::vector<BoundingBox>& boundingbox_objects)
{
    BoundingBox temp;
    LayerPtrs   out_temp;
    for (const auto& layer : layers()) {
        if (layer->print_z < start)
            continue;

        if (layer->print_z > end + EPSILON)
            break;
        temp.merge(layer->loverhangs_bbox);
        out_temp.emplace_back(layer);
    }
    boundingbox_objects.emplace_back(std::move(temp));
    out.emplace_back(std::move(out_temp));
};

std::vector<Point> PrintObject::get_instances_shift_without_plate_offset()
{
    std::vector<Point> out;
    out.reserve(m_instances.size());
    for (const auto& instance : m_instances)
        out.push_back(instance.shift_without_plate_offset());

    return out;
}

// Only active if config->infill_only_where_needed. This step trims the sparse infill,
// so it acts as an internal support. It maintains all other infill types intact.
// Here the internal surfaces and perimeters have to be supported by the sparse infill.
// FIXME The surfaces are supported by a sparse infill, but the sparse infill is only as large as the area to support.
// Likely the sparse infill will not be anchored correctly, so it will not work as intended.
// Also one wishes the perimeters to be supported by a full infill.
// Idempotence of this method is guaranteed by the fact that we don't remove things from
// fill_surfaces but we only turn them into VOID surfaces, thus preserving the boundaries.
void PrintObject::clip_fill_surfaces()
{
    if (!PrintObject::infill_only_where_needed)
        return;
    bool has_infill = false;
    for (size_t i = 0; i < this->num_printing_regions(); ++i)
        if (this->printing_region(i).config().sparse_infill_density > 0) {
            has_infill = true;
            break;
        }
    if (!has_infill)
        return;

    // We only want infill under ceilings; this is almost like an
    // internal support material.
    // Proceed top-down, skipping the bottom layer.
    Polygons upper_internal;
    for (int layer_id = int(m_layers.size()) - 1; layer_id > 0; --layer_id) {
        Layer* layer       = m_layers[layer_id];
        Layer* lower_layer = m_layers[layer_id - 1];
        // Detect things that we need to support.
        // Cummulative fill surfaces.
        Polygons fill_surfaces;
        // Solid surfaces to be supported.
        Polygons overhangs;
        for (const LayerRegion* layerm : layer->m_regions)
            for (const Surface& surface : layerm->fill_surfaces.surfaces) {
                Polygons polygons = to_polygons(surface.expolygon);
                if (surface.is_solid())
                    polygons_append(overhangs, polygons);
                polygons_append(fill_surfaces, std::move(polygons));
            }
        Polygons lower_layer_fill_surfaces;
        Polygons lower_layer_internal_surfaces;
        for (const LayerRegion* layerm : lower_layer->m_regions)
            for (const Surface& surface : layerm->fill_surfaces.surfaces) {
                Polygons polygons = to_polygons(surface.expolygon);
                if (surface.surface_type == stInternal || surface.surface_type == stInternalVoid)
                    polygons_append(lower_layer_internal_surfaces, polygons);
                polygons_append(lower_layer_fill_surfaces, std::move(polygons));
            }
        // We also need to support perimeters when there's at least one full unsupported loop
        {
            // Get perimeters area as the difference between slices and fill_surfaces
            // Only consider the area that is not supported by lower perimeters
            Polygons perimeters = intersection(diff(layer->lslices, fill_surfaces), lower_layer_fill_surfaces);
            // Only consider perimeter areas that are at least one extrusion width thick.
            // FIXME Offset2 eats out from both sides, while the perimeters are create outside in.
            // Should the pw not be half of the current value?
            float pw = FLT_MAX;
            for (const LayerRegion* layerm : layer->m_regions)
                pw = std::min(pw, (float) layerm->flow(frPerimeter).scaled_width());
            // Append such thick perimeters to the areas that need support
            polygons_append(overhangs, opening(perimeters, pw));
        }
        // Merge the new overhangs, find new internal infill.
        polygons_append(upper_internal, std::move(overhangs));
        const auto closing_radius = scaled<float>(2.f);
        upper_internal            = intersection(
            // Regularize the overhang regions, so that the infill areas will not become excessively jagged.
            smooth_outward(closing(upper_internal, closing_radius, ClipperLib::jtSquare, 0.), scaled<coord_t>(0.1)),
            lower_layer_internal_surfaces);
        // Apply new internal infill to regions.
        for (LayerRegion* layerm : lower_layer->m_regions) {
            if (layerm->region().config().sparse_infill_density.value == 0)
                continue;
            Polygons internal;
            for (Surface& surface : layerm->fill_surfaces.surfaces)
                if (surface.surface_type == stInternal || surface.surface_type == stInternalVoid)
                    polygons_append(internal, std::move(surface.expolygon));
            layerm->fill_surfaces.remove_types({stInternal, stInternalVoid});
            layerm->fill_surfaces.append(intersection_ex(internal, upper_internal, ApplySafetyOffset::Yes), stInternal);
            layerm->fill_surfaces.append(diff_ex(internal, upper_internal, ApplySafetyOffset::Yes), stInternalVoid);
            // If there are voids it means that our internal infill is not adjacent to
            // perimeters. In this case it would be nice to add a loop around infill to
            // make it more robust and nicer. TODO.
#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
            layerm->export_region_fill_surfaces_to_svg_debug("6_clip_fill_surfaces");
#endif
        }
        m_print->throw_if_canceled();
    }
}

void PrintObject::discover_horizontal_shells()
{
    BOOST_LOG_TRIVIAL(trace) << "discover_horizontal_shells()";

    for (size_t region_id = 0; region_id < this->num_printing_regions(); ++region_id) {
        for (size_t i = 0; i < m_layers.size(); ++i) {
            m_print->throw_if_canceled();
            Layer*                   layer         = m_layers[i];
            LayerRegion*             layerm        = layer->regions()[region_id];
            const PrintRegionConfig& region_config = layerm->region().config();
            const auto top_shell = effective_shell_parameters(*this, region_config, layer->height, true);
            const auto bottom_shell = effective_shell_parameters(*this, region_config, layer->height, false);
#if 0
            if (region_config.solid_infill_every_layers.value > 0 && region_config.sparse_infill_density.value > 0 &&
                (i % region_config.solid_infill_every_layers) == 0) {
                // Insert a solid internal layer. Mark stInternal surfaces as stInternalSolid or stInternalBridge.
                SurfaceType type = (region_config.sparse_infill_density == 100 || region_config.solid_infill_every_layers == 1) ? stInternalSolid : stInternalBridge;
                for (Surface &surface : layerm->fill_surfaces.surfaces)
                    if (surface.surface_type == stInternal)
                        surface.surface_type = type;
            }
#endif

            // If ensure_vertical_shell_thickness, then the rest has already been performed by discover_vertical_shells().
            if (region_config.ensure_vertical_shell_thickness.value == evstAll)
                continue;

            coordf_t print_z  = layer->print_z;
            coordf_t bottom_z = layer->bottom_z();
            for (size_t idx_surface_type = 0; idx_surface_type < 3; ++idx_surface_type) {
                m_print->throw_if_canceled();
                SurfaceType type     = (idx_surface_type == 0) ? stTop : (idx_surface_type == 1) ? stBottom : stBottomBridge;
                int num_solid_layers = (type == stTop) ? top_shell.layers : bottom_shell.layers;
                if (num_solid_layers == 0)
                    continue;
                // Find slices of current type for current layer.
                // Use slices instead of fill_surfaces, because they also include the perimeter area,
                // which needs to be propagated in shells; we need to grow slices like we did for
                // fill_surfaces though. Using both ungrown slices and grown fill_surfaces will
                // not work in some situations, as there won't be any grown region in the perimeter
                // area (this was seen in a model where the top layer had one extra perimeter, thus
                // its fill_surfaces were thinner than the lower layer's infill), however it's the best
                // solution so far. Growing the external slices by external_infill_margin will put
                // too much solid infill inside nearly-vertical slopes.

                // Surfaces including the area of perimeters. Everything, that is visible from the top / bottom
                // (not covered by a layer above / below).
                // This does not contain the areas covered by perimeters!
                Polygons solid;
                for (const Surface& surface : layerm->slices.surfaces)
                    if (surface.surface_type == type)
                        polygons_append(solid, to_polygons(surface.expolygon));
                // Infill areas (slices without the perimeters).
                for (const Surface& surface : layerm->fill_surfaces.surfaces)
                    if (surface.surface_type == type)
                        polygons_append(solid, to_polygons(surface.expolygon));
                if (solid.empty())
                    continue;
                //                Slic3r::debugf "Layer %d has %s surfaces\n", $i, ($type == stTop) ? 'top' : 'bottom';

                // Scatter top / bottom regions to other layers. Scattering process is inherently serial, it is difficult to parallelize
                // without locking.
                for (int n = (type == stTop) ? int(i) - 1 : int(i) + 1;
                     (type == stTop) ? (n >= 0 && (int(i) - n < num_solid_layers ||
                                                   print_z - m_layers[n]->print_z < top_shell.thickness - EPSILON)) :
                                       (n < int(m_layers.size()) &&
                                        (n - int(i) < num_solid_layers ||
                                         m_layers[n]->bottom_z() - bottom_z < bottom_shell.thickness - EPSILON));
                     (type == stTop) ? --n : ++n) {
                    //                    Slic3r::debugf "  looking for neighbors on layer %d...\n", $n;
                    // Reference to the lower layer of a TOP surface, or an upper layer of a BOTTOM surface.
                    LayerRegion* neighbor_layerm = m_layers[n]->regions()[region_id];

                    // find intersection between neighbor and current layer's surfaces
                    // intersections have contours and holes
                    // we update $solid so that we limit the next neighbor layer to the areas that were
                    // found on this one - in other words, solid shells on one layer (for a given external surface)
                    // are always a subset of the shells found on the previous shell layer
                    // this approach allows for DWIM in hollow sloping vases, where we want bottom
                    // shells to be generated in the base but not in the walls (where there are many
                    // narrow bottom surfaces): reassigning $solid will consider the 'shadow' of the
                    // upper perimeter as an obstacle and shell will not be propagated to more upper layers
                    // FIXME How does it work for stInternalBRIDGE? This is set for sparse infill. Likely this does not work.
                    Polygons new_internal_solid;
                    {
                        Polygons internal;
                        for (const Surface& surface : neighbor_layerm->fill_surfaces.surfaces)
                            if (surface.surface_type == stInternal || surface.surface_type == stInternalSolid)
                                polygons_append(internal, to_polygons(surface.expolygon));
                        new_internal_solid = intersection(solid, internal, ApplySafetyOffset::Yes);
                    }
                    if (new_internal_solid.empty()) {
                        // No internal solid needed on this layer. In order to decide whether to continue
                        // searching on the next neighbor (thus enforcing the configured number of solid
                        // layers, use different strategies according to configured infill density:

                        // Orca: Also use the same strategy if the user has selected to further reduce
                        // the amount of solid infill on walls.
                        if (region_config.sparse_infill_density.value == 0 ||
                            region_config.ensure_vertical_shell_thickness.value == evstCriticalOnly ||
                            region_config.ensure_vertical_shell_thickness.value == evstNone) {
                            // If user expects the object to be void (for example a hollow sloping vase),
                            // don't continue the search. In this case, we only generate the external solid
                            // shell if the object would otherwise show a hole (gap between perimeters of
                            // the two layers), and internal solid shells are a subset of the shells found
                            // on each previous layer.
                            goto EXTERNAL;
                        } else {
                            // If we have internal infill, we can generate internal solid shells freely.
                            continue;
                        }
                    }

                    float factor = 0.0f;
                    if (region_config.sparse_infill_density.value == 0)
                        factor = 1.0f;
                    else if (region_config.ensure_vertical_shell_thickness.value == evstNone)
                        factor = 0.5f;
                    else if (region_config.ensure_vertical_shell_thickness.value == evstCriticalOnly)
                        factor = 0.2f;
                    if (factor > 0.0f) {
                        // if we're printing a hollow object we discard any solid shell thinner
                        // than a perimeter width, since it's probably just crossing a sloping wall
                        // and it's not wanted in a hollow print even if it would make sense when
                        // obeying the solid shell count option strictly (DWIM!)

                        // Orca: Also use the same strategy if the user has selected to reduce
                        // the amount of solid infill on walls. However reduce the margin to 20% overhang
                        // as we want to generate infill on sloped vertical surfaces but still keep a small amount of
                        // filtering. This is an arbitrary value to make this option safe
                        // by ensuring that top surfaces, especially slanted ones dont go **completely** unsupported
                        // especially when using single perimeter top layers.
                        float    margin              = float(neighbor_layerm->flow(frExternalPerimeter).scaled_width()) * factor;
                        Polygons width_check_regular = opening(new_internal_solid, margin,
                                                               margin + ClipperSafetyOffset, jtMiter, 5);
                        // A - (A - opening(A)) is A intersect opening(A). Computing the intersection
                        // directly avoids the second difference producing and propagating tiny slivers.
                        new_internal_solid = width_check_regular.empty() ? Polygons{} :
                            intersection(new_internal_solid, width_check_regular);
                        solid = new_internal_solid;
                    }

                    // make sure the new internal solid is wide enough, as it might get collapsed
                    // when spacing is added in Fill.pm
                    {
                        // FIXME Vojtech: Disable this and you will be sorry.
                        float margin = (region_config.ensure_vertical_shell_thickness.value != evstNone ? 3.f : 1.0f) *
                                       layerm->flow(frSolidInfill).scaled_width(); // require at least this size
                        // we use a higher miterLimit here to handle areas with acute angles
                        // in those cases, the default miterLimit would cut the corner and we'd
                        // get a triangle in $too_narrow; if we grow it below then the shell
                        // would have a different shape from the external surface and we'd still
                        // have the same angle, so the next shell would be grown even more and so on.
                        Polygons width_check_regular = opening(new_internal_solid, margin,
                                                               margin + ClipperSafetyOffset, ClipperLib::jtMiter, 5);
                        // If opening removes the complete region, the complete region is too narrow.
                        Polygons too_narrow = width_check_regular.empty() ? new_internal_solid :
                            diff(new_internal_solid, width_check_regular);
                        if (!too_narrow.empty()) {
                            // grow the collapsing parts and add the extra area to  the neighbor layer
                            // as well as to our original surfaces so that we support this
                            // additional area in the next shell too
                            // make sure our grown surfaces don't exceed the fill area
                            Polygons internal;
                            for (const Surface& surface : neighbor_layerm->fill_surfaces.surfaces)
                                if (surface.is_internal() && !surface.is_bridge())
                                    polygons_append(internal, to_polygons(surface.expolygon));
                            polygons_append(new_internal_solid, intersection(expand(too_narrow, +margin),
                                                                             // Discard bridges as they are grown for anchoring and we can't
                                                                             // remove such anchors. (This may happen when a bridge is being
                                                                             // anchored onto a wall where little space remains after the
                                                                             // bridge is grown, and that little space is an internal solid
                                                                             // shell so it triggers this too_narrow logic.)
                                                                             internal));
                            // solid = new_internal_solid;
                        }
                    }

                    // internal-solid are the union of the existing internal-solid surfaces
                    // and new ones
                    SurfaceCollection backup = std::move(neighbor_layerm->fill_surfaces);
                    polygons_append(new_internal_solid, to_polygons(backup.filter_by_type(stInternalSolid)));
                    ExPolygons internal_solid = union_ex(new_internal_solid);
                    // assign new internal-solid surfaces to layer
                    neighbor_layerm->fill_surfaces.set(internal_solid, stInternalSolid);
                    // subtract intersections from layer surfaces to get resulting internal surfaces
                    Polygons   polygons_internal = to_polygons(std::move(internal_solid));
                    ExPolygons internal          = diff_ex(backup.filter_by_type(stInternal), polygons_internal, ApplySafetyOffset::Yes);
                    // assign resulting internal surfaces to layer
                    neighbor_layerm->fill_surfaces.append(internal, stInternal);
                    polygons_append(polygons_internal, to_polygons(std::move(internal)));
                    // assign top and bottom surfaces to layer
                    backup.keep_types({stTop, stBottom, stBottomBridge});
                    std::vector<SurfacesPtr> top_bottom_groups;
                    backup.group(&top_bottom_groups);
                    for (SurfacesPtr& group : top_bottom_groups)
                        neighbor_layerm->fill_surfaces.append(diff_ex(group, polygons_internal),
                                                              // Use an existing surface as a template, it carries the bridge angle etc.
                                                              *group.front());
                }
            EXTERNAL:;
            } // foreach type (stTop, stBottom, stBottomBridge)
        } // for each layer
    } // for each region

#ifdef SLIC3R_DEBUG_SLICE_PROCESSING
    for (size_t region_id = 0; region_id < this->num_printing_regions(); ++region_id) {
        for (const Layer* layer : m_layers) {
            const LayerRegion* layerm = layer->m_regions[region_id];
            layerm->export_region_slices_to_svg_debug("5_discover_horizontal_shells");
            layerm->export_region_fill_surfaces_to_svg_debug("5_discover_horizontal_shells");
        } // for each layer
    } // for each region
#endif /* SLIC3R_DEBUG_SLICE_PROCESSING */
} // void PrintObject::discover_horizontal_shells()

// combine fill surfaces across layers to honor the "infill every N layers" option
// Idempotence of this method is guaranteed by the fact that we don't remove things from
// fill_surfaces but we only turn them into VOID surfaces, thus preserving the boundaries.
void PrintObject::combine_infill()
{
    // Work on each region separately.
    for (size_t region_id = 0; region_id < this->num_printing_regions(); ++region_id) {
        const PrintRegion& region = this->printing_region(region_id);
        // BBS
        const bool enable_combine_infill = region.config().infill_combination.value;
        if (enable_combine_infill == false || region.config().sparse_infill_density == 0.)
            continue;

        // Support internal solid infill when sparse_infill_density is 100%
        const bool          use_solid_infill = fabs(region.config().sparse_infill_density.value - 100.) < EPSILON;
        const SurfaceType   surface_type     = use_solid_infill ? stInternalSolid : stInternal;
        const InfillPattern infill_pattern   = use_solid_infill ? region.config().internal_solid_infill_pattern :
                                                                  region.config().sparse_infill_pattern;

        // Limit the number of combined layers to the maximum height allowed by this regions' nozzle.
        // FIXME limit the layer height to max_layer_height
        double nozzle_diameter = std::min(get_physical_nozzle_diameter(this->print()->config(), region.config().sparse_infill_filament.value - 1),
                                          get_physical_nozzle_diameter(this->print()->config(), region.config().solid_infill_filament.value - 1));
        // define the combinations
        std::vector<size_t> combine(m_layers.size(), 0);
        {
            double current_height = 0.;
            size_t num_layers     = 0;
            for (size_t layer_idx = 0; layer_idx < m_layers.size(); ++layer_idx) {
                m_print->throw_if_canceled();
                const Layer* layer = m_layers[layer_idx];
                if (layer->id() == 0)
                    // Skip first print layer (which may not be first layer in array because of raft).
                    continue;
                // Check whether the combination of this layer with the lower layers' buffer
                // would exceed max layer height or max combined layer count.
                // BBS: automatically calculate how many layers should be combined
                if (current_height + layer->height >= nozzle_diameter + EPSILON) {
                    // Append combination to lower layer.
                    combine[layer_idx - 1] = num_layers;
                    current_height         = 0.;
                    num_layers             = 0;
                }
                current_height += layer->height;
                ++num_layers;
            }

            // Append lower layers (if any) to uppermost layer.
            combine[m_layers.size() - 1] = num_layers;
        }

        // loop through layers to which we have assigned layers to combine
        for (size_t layer_idx = 0; layer_idx < m_layers.size(); ++layer_idx) {
            m_print->throw_if_canceled();
            size_t num_layers = combine[layer_idx];
            if (num_layers <= 1)
                continue;
            // Get all the LayerRegion objects to be combined.
            std::vector<LayerRegion*> layerms;
            layerms.reserve(num_layers);
            for (size_t i = layer_idx + 1 - num_layers; i <= layer_idx; ++i)
                layerms.emplace_back(m_layers[i]->regions()[region_id]);
            // We need to perform a multi-layer intersection, so let's split it in pairs.
            // Initialize the intersection with the candidates of the lowest layer.
            ExPolygons intersection = to_expolygons(layerms.front()->fill_surfaces.filter_by_type(surface_type));
            // Start looping from the second layer and intersect the current intersection with it.
            for (size_t i = 1; i < layerms.size(); ++i)
                intersection = intersection_ex(layerms[i]->fill_surfaces.filter_by_type(surface_type), intersection);
            double area_threshold = layerms.front()->infill_area_threshold();
            if (!intersection.empty() && area_threshold > 0.)
                intersection.erase(std::remove_if(intersection.begin(), intersection.end(),
                                                  [area_threshold](const ExPolygon& expoly) { return expoly.area() <= area_threshold; }),
                                   intersection.end());
            if (intersection.empty())
                continue;
            //            Slic3r::debugf "  combining %d %s regions from layers %d-%d\n",
            //                scalar(@$intersection),
            //                ($type == stInternal ? 'internal' : 'internal-solid'),
            //                $layer_idx-($every-1), $layer_idx;
            // intersection now contains the regions that can be combined across the full amount of layers,
            // so let's remove those areas from all layers.
            Polygons intersection_with_clearance;
            intersection_with_clearance.reserve(intersection.size());
            float clearance_offset = 0.5f * layerms.back()->flow(frPerimeter).scaled_width() +
                                     // Because fill areas for rectilinear and honeycomb are grown
                                     // later to overlap perimeters, we need to counteract that too.
                                     ((infill_pattern == ipRectilinear || infill_pattern == ipMonotonic || infill_pattern == ipGrid ||
                                       infill_pattern == ipLine || infill_pattern == ipHoneycomb) ?
                                          1.5f :
                                          0.5f) *
                                         layerms.back()->flow(frSolidInfill).scaled_width();
            for (ExPolygon& expoly : intersection)
                polygons_append(intersection_with_clearance, offset(expoly, clearance_offset));
            for (LayerRegion* layerm : layerms) {
                Polygons internal = to_polygons(std::move(layerm->fill_surfaces.filter_by_type(surface_type)));
                layerm->fill_surfaces.remove_type(surface_type);
                layerm->fill_surfaces.append(diff_ex(internal, intersection_with_clearance), surface_type);
                if (layerm == layerms.back()) {
                    // Apply surfaces back with adjusted depth to the uppermost layer.
                    Surface templ(surface_type, ExPolygon());
                    templ.thickness = 0.;
                    for (LayerRegion* layerm2 : layerms)
                        templ.thickness += layerm2->layer()->height;
                    templ.thickness_layers = (unsigned short) layerms.size();
                    layerm->fill_surfaces.append(intersection, templ);
                } else {
                    // Save void surfaces.
                    layerm->fill_surfaces.append(intersection_ex(internal, intersection_with_clearance), stInternalVoid);
                }
            }
        }
    }
}

void PrintObject::_generate_support_material()
{
    auto performance_scope = Diagnostics::performance("path.support.total", *this);

    // Support module input fingerprint.
    Diagnostics::fingerprint("module.support.input", *this,
                             Diagnostics::SupportModuleInput{*this});

    if (m_config.enable_support.value && is_tree(m_config.support_type.value)) {
        TreeSupport tree_support(*this, m_slicing_params);
        tree_support.throw_on_cancel = [this]() { this->throw_if_canceled(); };
        tree_support.generate();
    } else {
        PrintObjectSupportMaterial support_material(this, m_slicing_params);
        support_material.generate(*this);
    }

    // Support module output fingerprint.
    Diagnostics::fingerprint("module.support.output", *this,
                             static_cast<const PrintObject &>(*this).support_layers());
}

// BBS
#define SUPPORT_SURFACES_OFFSET_PARAMETERS ClipperLib::jtSquare, 0.
#define SUPPORT_MATERIAL_MARGIN 1.2
template<typename PolysType>
void PrintObject::remove_bridges_from_contacts(const Layer* lower_layer,
                                               const Layer* current_layer,
                                               float        extrusion_width,
                                               PolysType*   overhang_regions,
                                               float        max_bridge_length,
                                               bool         break_bridge)
{
    // Extrusion width accounts for the roundings of the extrudates.
    // It is the maximum widh of the extrudate.
    float                    fw                   = extrusion_width;
    Lines                    overhang_perimeters  = to_lines(*overhang_regions);
    auto                     layer_regions        = current_layer->regions();
    Polygons                 lower_layer_polygons = to_polygons(lower_layer->lslices);
    const PrintObjectConfig& object_config        = current_layer->object()->config();

    Polygons all_bridges;
    for (LayerRegion* layerm : layer_regions) {
        Polygons bridges;
        // Surface supporting this layer, expanded by 0.5 * nozzle_diameter, as we consider this kind of overhang to be sufficiently supported.
        Polygons lower_grown_slices =
            offset(lower_layer_polygons,
                   // FIXME to mimic the decision in the perimeter generator, we should use half the external perimeter width.
                   0.5f * fw, SUPPORT_SURFACES_OFFSET_PARAMETERS);
        Polylines overhang_perimeters = diff_pl(layerm->perimeters.as_polylines(), lower_grown_slices);
        // only consider straight overhangs
        // only consider overhangs having endpoints inside layer's slices
        // convert bridging polylines into polygons by inflating them with their thickness
        // since we're dealing with bridges, we can't assume width is larger than spacing,
        // so we take the largest value and also apply safety offset to be ensure no gaps
        // are left in between
        Flow  bridge_flow = layerm->bridging_flow(frPerimeter, object_config.thick_bridges);
        float w           = float(std::max(bridge_flow.scaled_width(), bridge_flow.scaled_spacing()));
        for (Polyline& polyline : overhang_perimeters)
            if (polyline.is_straight()) {
                // This is a bridge
                polyline.extend_start(fw);
                polyline.extend_end(fw);
                // Is the straight perimeter segment supported at both sides?
                Point pts[2]       = {polyline.first_point(), polyline.last_point()};
                bool  supported[2] = {false, false};
                for (size_t i = 0; i < lower_layer->lslices.size() && !(supported[0] && supported[1]); ++i)
                    for (int j = 0; j < 2; ++j)
                        if (!supported[j] && lower_layer->lslices_bboxes[i].contains(pts[j]) && lower_layer->lslices[i].contains(pts[j]))
                            supported[j] = true;
                if (supported[0] && supported[1]) {
                    Polylines lines;
                    if (polyline.length() > max_bridge_length + 10) {
                        if (break_bridge) {
                            // equally divide the polyline
                            float len = polyline.length() / ceil(polyline.length() / max_bridge_length);
                            lines     = polyline.equally_spaced_lines(len);
                            for (auto& line : lines) {
                                if (line.is_valid())
                                    line.clip_start(fw);
                                if (line.is_valid())
                                    line.clip_end(fw);
                            }
                        }
                    } else
                        lines.push_back(polyline);
                    // Offset a polyline into a thick line.
                    // polygons_append(bridges, offset(lines, 0.5f * w + 10.f));

                    // 多层墙的时候，这里桥接路径的间距不太好确定（可以参考make_perimeters函数），所以统一使用外墙的宽度
                    // 解决bug https://zentao.creality.com/zentao/bug-view-11937.html
                    polygons_append(bridges, offset(lines, 0.5f * (w + fw) + 10.f));
                }
            }
        bridges = union_(bridges);

        // remove the entire bridges and only support the unsupported edges
        // FIXME the brided regions are already collected as layerm->bridged. Use it?
        for (const Surface& surface : layerm->fill_surfaces.surfaces)
            if (surface.surface_type == stBottomBridge && surface.bridge_angle != -1) {
                auto bbox      = get_extents(surface.expolygon);
                auto bbox_size = bbox.size();
                if (bbox_size[0] < max_bridge_length && bbox_size[1] < max_bridge_length)
                    polygons_append(bridges, surface.expolygon);
                else {
                    if (break_bridge) {
                        Polygons  holes;
                        coord_t   x0      = bbox.min.x();
                        coord_t   x1      = bbox.max.x();
                        coord_t   y0      = bbox.min.y();
                        coord_t   y1      = bbox.max.y();
                        const int grid_lw = int(w / 2); // grid line width

                        Vec2f bridge_direction{cos(surface.bridge_angle), sin(surface.bridge_angle)};
                        if (fabs(bridge_direction(0)) >
                            fabs(bridge_direction(
                                1))) { // cut bridge along x-axis if bridge direction is aligned to x-axis more than to y-axis
                            // Note: surface.bridge_angle may be pi, so we can't compare it to 0 & pi/2.
                            int step = bbox_size(0) / ceil(bbox_size(0) / max_bridge_length);
                            for (int x = x0 + step; x < x1; x += step) {
                                Polygon poly;
                                poly.points = {Point(x - grid_lw, y0), Point(x + grid_lw, y0), Point(x + grid_lw, y1),
                                               Point(x - grid_lw, y1)};
                                holes.emplace_back(poly);
                            }
                        } else {
                            int step = bbox_size(1) / ceil(bbox_size(1) / max_bridge_length);
                            for (int y = y0 + step; y < y1; y += step) {
                                Polygon poly;
                                poly.points = {Point(x0, y - grid_lw), Point(x0, y + grid_lw), Point(x1, y + grid_lw),
                                               Point(x1, y - grid_lw)};
                                holes.emplace_back(poly);
                            }
                        }
                        auto expoly = diff_ex(surface.expolygon, holes);
                        polygons_append(bridges, expoly);
                    }
                }
            }
        // FIXME add the gap filled areas. Extrude the gaps with a bridge flow?
        //  Remove the unsupported ends of the bridges from the bridged areas.
        // FIXME add supports at regular intervals to support long bridges!
        bridges = diff(bridges,
                       // Offset unsupported edges into polygons.
                       offset(layerm->unsupported_bridge_edges, scale_(SUPPORT_MATERIAL_MARGIN), SUPPORT_SURFACES_OFFSET_PARAMETERS));
        append(all_bridges, bridges);
    }
    if (typeid(overhang_regions) == typeid(ExPolygons*)) {
        *(ExPolygons*) overhang_regions = diff_ex(*overhang_regions, all_bridges, ApplySafetyOffset::Yes);
    } else if (typeid(overhang_regions) == typeid(Polygons*)) {
        *(Polygons*) overhang_regions = diff(*overhang_regions, all_bridges, ApplySafetyOffset::Yes);
    }
}

template void PrintObject::remove_bridges_from_contacts<ExPolygons>(const Layer* lower_layer,
                                                                    const Layer* current_layer,
                                                                    float        extrusion_width,
                                                                    ExPolygons*  overhang_regions,
                                                                    float        max_bridge_length,
                                                                    bool         break_bridge);
template void PrintObject::remove_bridges_from_contacts<Polygons>(const Layer* lower_layer,
                                                                  const Layer* current_layer,
                                                                  float        extrusion_width,
                                                                  Polygons*    overhang_regions,
                                                                  float        max_bridge_length,
                                                                  bool         break_bridge);

SupportNecessaryType PrintObject::is_support_necessary()
{
    static const double super_overhang_area_threshold = SQ(scale_(5.0));
    const double        cantilevel_dist_thresh        = scale_(6);
#if 0
    double threshold_rad = (m_config.support_threshold_angle.value < EPSILON ? 30 : m_config.support_threshold_angle.value + 1) * M_PI / 180.;
    int enforce_support_layers = m_config.enforce_support_layers;
    // not fixing in extrusion width % PR b/c never called 
    const coordf_t extrusion_width = m_config.line_width.value;
    const coordf_t extrusion_width_scaled = scale_(extrusion_width);
    float max_bridge_length = scale_(m_config.max_bridge_length.value);
    const bool bridge_no_support = max_bridge_length > 0;// config.bridge_no_support.value;

    for (size_t layer_nr = enforce_support_layers + 1; layer_nr < this->layer_count(); layer_nr++) {
        Layer* layer = m_layers[layer_nr];
        Layer* lower_layer = layer->lower_layer;

        coordf_t support_offset_scaled = extrusion_width_scaled * 0.9;
        ExPolygons lower_layer_offseted = offset_ex(lower_layer->lslices, support_offset_scaled, SUPPORT_SURFACES_OFFSET_PARAMETERS);

        // 1. check sharp tail
        for (const LayerRegion* layerm : layer->regions()) {
            for (const ExPolygon& expoly : layerm->raw_slices) {
                // detect sharp tail
                if (intersection_ex({ expoly }, lower_layer_offseted).empty())
                    return SharpTail;
            }
        }

        // 2. check overhang area
        ExPolygons super_overhang_expolys = std::move(diff_ex(layer->lslices, lower_layer_offseted));
        super_overhang_expolys.erase(std::remove_if(
            super_overhang_expolys.begin(),
            super_overhang_expolys.end(),
            [extrusion_width_scaled](ExPolygon& area) {
                return offset_ex(area, -0.1 * extrusion_width_scaled).empty();
            }),
            super_overhang_expolys.end());

        // remove bridge
        if (bridge_no_support)
            remove_bridges_from_contacts(lower_layer, layer, extrusion_width_scaled, &super_overhang_expolys, max_bridge_length);

        Polygons super_overhang_polys = to_polygons(super_overhang_expolys);


        super_overhang_polys.erase(std::remove_if(
            super_overhang_polys.begin(),
            super_overhang_polys.end(),
            [extrusion_width_scaled](Polygon& area) {
                return offset_ex(area, -0.1 * extrusion_width_scaled).empty();
            }),
            super_overhang_polys.end());

        double super_overhang_area = 0.0;
        for (Polygon& poly : super_overhang_polys) {
            bool is_ccw = poly.is_counter_clockwise();
            double area_  = poly.area();
            if (is_ccw) {
                if (area_ > super_overhang_area_threshold)
                    return LargeOverhang;
                super_overhang_area += area_;
            }
            else {
                super_overhang_area -= area_;
            }
        }

        //if (super_overhang_area > super_overhang_area_threshold)
        //    return LargeOverhang;

        // 3. check overhang distance
        const double distance_threshold_scaled = extrusion_width_scaled * 2;
        ExPolygons lower_layer_offseted_2 = offset_ex(lower_layer->lslices, distance_threshold_scaled, SUPPORT_SURFACES_OFFSET_PARAMETERS);
        ExPolygons exceed_overhang = std::move(diff_ex(super_overhang_polys, lower_layer_offseted_2));
        exceed_overhang.erase(std::remove_if(
            exceed_overhang.begin(),
            exceed_overhang.end(),
            [extrusion_width_scaled](ExPolygon& area) {
                // tolerance for 1 extrusion width offset
                return offset_ex(area, -0.5 * extrusion_width_scaled).empty();
            }),
            exceed_overhang.end());
        if (!exceed_overhang.empty())
            return LargeOverhang;
    }
#else
    TreeSupport tree_support(*this, m_slicing_params);
    tree_support.support_type = SupportType::stTreeAuto; // need to set support type to fully utilize the power of feature detection
    tree_support.detect_overhangs(true);
    this->clear_support_layers();
    if (tree_support.has_sharp_tails)
        return SharpTail;
    else if (tree_support.has_cantilever && tree_support.max_cantilever_dist > cantilevel_dist_thresh)
        return Cantilever;
    else if (tree_support.has_bridge)
        return Bridge;
#endif
    return NoNeedSupp;
}

static void project_triangles_to_slabs(
    ConstLayerPtrsAdaptor layers, const indexed_triangle_set& custom_facets, const Transform3f& tr, bool seam, std::vector<Polygons>& out)
{
    if (custom_facets.indices.empty())
        return;

    const float tr_det_sign = (tr.matrix().determinant() > 0. ? 1.f : -1.f);

    // The projection will be at most a pentagon. Let's minimize heap
    // reallocations by saving in in the following struct.
    // Points are used so that scaling can be done in parallel
    // and they can be moved from to create an ExPolygon later.
    struct LightPolygon
    {
        LightPolygon() { pts.reserve(5); }
        LightPolygon(const std::array<Vec2f, 3>& tri)
        {
            pts.reserve(3);
            pts.emplace_back(scaled<coord_t>(tri.front()));
            pts.emplace_back(scaled<coord_t>(tri[1]));
            pts.emplace_back(scaled<coord_t>(tri.back()));
        }

        Points pts;

        void add(const Vec2f& pt)
        {
            pts.emplace_back(scaled<coord_t>(pt));
            assert(pts.size() <= 5);
        }
    };

    // Structure to collect projected polygons. One element for each triangle.
    // Saves vector of polygons and layer_id of the first one.
    struct TriangleProjections
    {
        size_t                    first_layer_id;
        std::vector<LightPolygon> polygons;
    };

    // Vector to collect resulting projections from each triangle.
    std::vector<TriangleProjections> projections_of_triangles(custom_facets.indices.size());

    // Iterate over all triangles.
    tbb::parallel_for(tbb::blocked_range<size_t>(0, custom_facets.indices.size()),
                      [&custom_facets, &tr, tr_det_sign, seam, layers, &projections_of_triangles](const tbb::blocked_range<size_t>& range) {
                          for (size_t idx = range.begin(); idx < range.end(); ++idx) {
                              std::array<Vec3f, 3> facet;

                              // Transform the triangle into worlds coords.
                              for (int i = 0; i < 3; ++i)
                                  facet[i] = tr * custom_facets.vertices[custom_facets.indices[idx](i)];

                              // Ignore triangles with upward-pointing normal. Don't forget about mirroring.
                              float z_comp = (facet[1] - facet[0]).cross(facet[2] - facet[0]).z();
                              if (!seam && tr_det_sign * z_comp > 0.)
                                  continue;

                              // The algorithm does not process vertical triangles, but it should for seam.
                              // In that case, tilt the triangle a bit so the projection does not degenerate.
                              if (seam && z_comp == 0.f)
                                  facet[0].x() += float(EPSILON);

                              // Sort the three vertices according to z-coordinate.
                              std::sort(facet.begin(), facet.end(), [](const Vec3f& pt1, const Vec3f& pt2) { return pt1.z() < pt2.z(); });

                              std::array<Vec2f, 3> trianglef;
                              for (int i = 0; i < 3; ++i)
                                  trianglef[i] = to_2d(facet[i]);

                              // Find lowest slice not below the triangle.
                              auto it = std::lower_bound(layers.begin(), layers.end(), facet[0].z() + EPSILON,
                                                         [](const Layer* l1, float z) { return l1->slice_z < z; });

                              // Count how many projections will be generated for this triangle
                              // and allocate respective amount in projections_of_triangles.
                              size_t first_layer_id = projections_of_triangles[idx].first_layer_id = it - layers.begin();
                              size_t last_layer_id                                                 = first_layer_id;
                              // The cast in the condition below is important. The comparison must
                              // be an exact opposite of the one lower in the code where
                              // the polygons are appended. And that one is on floats.
                              while (last_layer_id + 1 < layers.size() && float(layers[last_layer_id]->slice_z) <= facet[2].z())
                                  ++last_layer_id;

                              if (first_layer_id == last_layer_id) {
                                  // The triangle fits just a single slab, just project it. This also avoids division by zero for horizontal
                                  // triangles.
                                  float dz = facet[2].z() - facet[0].z();
                                  assert(dz >= 0);
                                  // The face is nearly horizontal and it crosses the slicing plane at first_layer_id - 1.
                                  // Rather add this face to both the planes.
                                  bool add_below = dz < float(2. * EPSILON) && first_layer_id > 0 &&
                                                   layers[first_layer_id - 1]->slice_z > facet[0].z() - EPSILON;
                                  projections_of_triangles[idx].polygons.reserve(add_below ? 2 : 1);
                                  projections_of_triangles[idx].polygons.emplace_back(trianglef);
                                  if (add_below) {
                                      --projections_of_triangles[idx].first_layer_id;
                                      projections_of_triangles[idx].polygons.emplace_back(trianglef);
                                  }
                                  continue;
                              }

                              projections_of_triangles[idx].polygons.resize(last_layer_id - first_layer_id + 1);

                              // Calculate how to move points on triangle sides per unit z increment.
                              Vec2f ta(trianglef[1] - trianglef[0]);
                              Vec2f tb(trianglef[2] - trianglef[0]);
                              ta *= 1.f / (facet[1].z() - facet[0].z());
                              tb *= 1.f / (facet[2].z() - facet[0].z());

                              // Projection on current slice will be built directly in place.
                              LightPolygon* proj = &projections_of_triangles[idx].polygons[0];
                              proj->add(trianglef[0]);

                              bool passed_first = false;
                              bool stop         = false;

                              // Project a sub-polygon on all slices intersecting the triangle.
                              while (it != layers.end()) {
                                  const float z = float((*it)->slice_z);

                                  // Projections of triangle sides intersections with slices.
                                  // a moves along one side, b tracks the other.
                                  Vec2f a;
                                  Vec2f b;

                                  // If the middle vertex was already passed, append the vertex
                                  // and use ta for tracking the remaining side.
                                  if (z > facet[1].z() && !passed_first) {
                                      proj->add(trianglef[1]);
                                      ta = trianglef[2] - trianglef[1];
                                      ta *= 1.f / (facet[2].z() - facet[1].z());
                                      passed_first = true;
                                  }

                                  // This slice is above the triangle already.
                                  if (z > facet[2].z() || it + 1 == layers.end()) {
                                      proj->add(trianglef[2]);
                                      stop = true;
                                  } else {
                                      // Move a, b along the side it currently tracks to get
                                      // projected intersection with current slice.
                                      a = passed_first ? (trianglef[1] + ta * (z - facet[1].z())) :
                                                         (trianglef[0] + ta * (z - facet[0].z()));
                                      b = trianglef[0] + tb * (z - facet[0].z());
                                      proj->add(a);
                                      proj->add(b);
                                  }

                                  if (stop)
                                      break;

                                  // Advance to the next layer.
                                  ++it;
                                  ++proj;
                                  assert(proj <= &projections_of_triangles[idx].polygons.back());

                                  // a, b are first two points of the polygon for the next layer.
                                  proj->add(b);
                                  proj->add(a);
                              }
                          }
                      }); // end of parallel_for

    // Make sure that the output vector can be used.
    out.resize(layers.size());

    // Now append the collected polygons to respective layers.
    for (auto& trg : projections_of_triangles) {
        int layer_id = int(trg.first_layer_id);
        for (LightPolygon& poly : trg.polygons) {
            if (layer_id >= int(out.size()))
                break; // part of triangle could be projected above top layer
            assert(!poly.pts.empty());
            // The resulting triangles are fed to the Clipper library, which seem to handle flipped triangles well.
            //                if (cross2(Vec2d((poly.pts[1] - poly.pts[0]).cast<double>()), Vec2d((poly.pts[2] -
            //                poly.pts[1]).cast<double>())) < 0)
            //                    std::swap(poly.pts.front(), poly.pts.back());

            out[layer_id].emplace_back(std::move(poly.pts));
            ++layer_id;
        }
    }
}

void PrintObject::project_and_append_custom_facets(bool                                  seam,
                                                   EnforcerBlockerType                   type,
                                                   std::vector<Polygons>&                out,
                                                   std::vector<std::pair<Vec3f, Vec3f>>* vertical_points) const
{
    if (!seam && !m_config.enable_support.value)
        return;

    for (const ModelVolume* mv : this->model_object()->volumes)
        if (mv->is_model_part()) {
            const indexed_triangle_set custom_facets = seam ? mv->seam_facets.get_facets_strict(*mv, type) :
                                                              mv->supported_facets.get_facets_strict(*mv, type);
            if (!custom_facets.indices.empty()) {
                if (seam)
                    project_triangles_to_slabs(this->layers(), custom_facets, (this->trafo_centered() * mv->get_matrix()).cast<float>(),
                                               seam, out);
                else {
                    std::vector<Polygons> projected;
                    // Support blockers or enforcers. Project downward facing painted areas upwards to their respective slicing plane.
                    slice_mesh_slabs(custom_facets, zs_from_layers(this->layers()), this->trafo_centered() * mv->get_matrix(), nullptr,
                                     &projected, vertical_points, []() {});
                    // Merge these projections with the output, layer by layer.
                    assert(!projected.empty());
                    assert(out.empty() || out.size() == projected.size());
                    if (out.empty())
                        out = std::move(projected);
                    else
                        for (size_t i = 0; i < out.size(); ++i)
                            append(out[i], std::move(projected[i]));
                }
            }
        }
}

const Layer* PrintObject::get_layer_at_printz(coordf_t print_z) const
{
    auto it = Slic3r::lower_bound_by_predicate(m_layers.begin(), m_layers.end(),
                                               [print_z](const Layer* layer) { return layer->print_z < print_z; });
    return (it == m_layers.end() || (*it)->print_z != print_z) ? nullptr : *it;
}

Layer* PrintObject::get_layer_at_printz(coordf_t print_z) { return const_cast<Layer*>(std::as_const(*this).get_layer_at_printz(print_z)); }

// Get a layer approximately at print_z.
const Layer* PrintObject::get_layer_at_printz(coordf_t print_z, coordf_t epsilon) const
{
    coordf_t limit = print_z - epsilon;
    auto     it    = Slic3r::lower_bound_by_predicate(m_layers.begin(), m_layers.end(),
                                                      [limit](const Layer* layer) { return layer->print_z < limit; });
    return (it == m_layers.end() || (*it)->print_z > print_z + epsilon) ? nullptr : *it;
}

Layer* PrintObject::get_layer_at_printz(coordf_t print_z, coordf_t epsilon)
{
    return const_cast<Layer*>(std::as_const(*this).get_layer_at_printz(print_z, epsilon));
}

const Layer* PrintObject::get_first_layer_bellow_printz(coordf_t print_z, coordf_t epsilon) const
{
    coordf_t limit = print_z + epsilon;
    auto     it    = Slic3r::lower_bound_by_predicate(m_layers.begin(), m_layers.end(),
                                                      [limit](const Layer* layer) { return layer->print_z < limit; });
    return (it == m_layers.begin()) ? nullptr : *(--it);
}
int PrintObject::get_layer_idx_get_printz(coordf_t print_z, coordf_t epsilon)
{
    coordf_t limit = print_z + epsilon;
    auto     it    = Slic3r::lower_bound_by_predicate(m_layers.begin(), m_layers.end(),
                                                      [limit](const Layer* layer) { return layer->print_z < limit; });
    return (it == m_layers.begin()) ? -1 : std::distance(m_layers.begin(), it);
}
// BBS
const Layer* PrintObject::get_layer_at_bottomz(coordf_t bottom_z, coordf_t epsilon) const
{
    coordf_t limit_upper = bottom_z + epsilon;
    coordf_t limit_lower = bottom_z - epsilon;

    for (const Layer* layer : m_layers) {
        if (layer->bottom_z() > limit_lower)
            return layer->bottom_z() < limit_upper ? layer : nullptr;
    }

    return nullptr;
}

Layer* PrintObject::get_layer_at_bottomz(coordf_t bottom_z, coordf_t epsilon)
{
    return const_cast<Layer*>(std::as_const(*this).get_layer_at_bottomz(bottom_z, epsilon));
}

// Anonymous namespace for mixed filament helper functions
namespace {

// Mixed state cadence for height-based dithering
struct MixedStateCadence {
    size_t state_id { 0 };
    coordf_t height_a { 0.f };
    coordf_t height_b { 0.f };
    std::vector<t_layer_height_range> ranges;
};

// Collect Z-ranges where mixed filaments are painted
static std::vector<t_layer_height_range> collect_mixed_painted_z_ranges(const PrintObject& print_object, coordf_t object_height)
{
    std::vector<t_layer_height_range> mixed_ranges;
    const Print* print = print_object.print();
    if (object_height <= EPSILON || print == nullptr)
        return mixed_ranges;

    const size_t num_physical = print->config().filament_diameter.size();
    const size_t num_total    = print->mixed_filament_manager().total_filaments(num_physical);
    if (num_total <= num_physical)
        return mixed_ranges;

    // Simplified: return the full object height range for mixed filaments.
    // In production, painted facets should be analyzed to get precise ranges.
    mixed_ranges.emplace_back(0.0f, object_height);

    return mixed_ranges;
}

// Calculate height A and B for a mixed filament state
static bool mixed_state_heights(const MixedFilamentManager& mixed_mgr,
                                size_t                      num_physical,
                                size_t                      state_id,
                                coordf_t                    lower_bound,
                                coordf_t                    upper_bound,
                                coordf_t&                   height_a,
                                coordf_t&                   height_b)
{
    if (state_id <= num_physical)
        return false;

    const size_t idx   = state_id - num_physical - 1;
    const auto&  mixed = mixed_mgr.mixed_filaments();
    if (idx >= mixed.size())
        return false;

    const int      mix_b = std::clamp(mixed[idx].mix_b_percent, 0, 100);
    const coordf_t pct_b = coordf_t(mix_b) / coordf_t(100.f);
    const coordf_t pct_a = coordf_t(1.f) - pct_b;
    const coordf_t lo    = std::max<coordf_t>(0.01f, lower_bound);
    const coordf_t hi    = std::max<coordf_t>(lo, upper_bound);

    height_a = std::max<coordf_t>(0.01f, lo + pct_a * (hi - lo));
    height_b = std::max<coordf_t>(0.01f, lo + pct_b * (hi - lo));
    return true;
}

// Get the height for a mixed state at a specific Z position
static coordf_t mixed_state_height_at_z(const MixedStateCadence& state, coordf_t z)
{
    const coordf_t cycle = std::max<coordf_t>(0.01f, state.height_a + state.height_b);
    coordf_t       phase = std::fmod(std::max<coordf_t>(0.f, z), cycle);
    if (phase < 0.f)
        phase += cycle;
    return (phase < state.height_a) ? state.height_a : state.height_b;
}

} // anonymous namespace

} // namespace Slic3r
