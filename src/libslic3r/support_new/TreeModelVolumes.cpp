// [FORMATTED BY CLANG-FORMAT 2026-05-11 18:37:05]
// Tree supports by Thomas Rahm, losely based on Tree Supports by CuraEngine.
// Original source of Thomas Rahm's tree supports:
// https://github.com/ThomasRahm/CuraEngine
//
// Original CuraEngine copyright:
// Copyright (c) 2021 Ultimaker B.V.
// CuraEngine is released under the terms of the AGPLv3 or higher.

#include "TreeModelVolumes.hpp"
#include "TreeSupportCommon.hpp"

#include "../BuildVolume.hpp"
#include "../ClipperUtils.hpp"
#include "../Flow.hpp"
#include "../I18N.hpp"
#include "../Layer.hpp"
#include "../Point.hpp"
#include "../Print.hpp"
#include "../PrintConfig.hpp"
#include "../Utils.hpp"
#include "../format.hpp"

#include <atomic>
#include <chrono>
#include <limits>
#include <string_view>

#include <boost/log/trivial.hpp>

#include <tbb/parallel_for.h>
#include <tbb/parallel_invoke.h>
#include <tbb/task_group.h>

namespace Slic3r::TreeSupport3D {

using namespace std::literals;

Polygons& TreeModelVolumes::LayerPolygonCache::operator[](LayerIndex idx)
{
    if (!has(idx)) {
        BOOST_LOG_TRIVIAL(error) << "TreeModelVolumes::LayerPolygonCache index " << idx
                                 << " out of range [" << m_idx_begin << "," << m_idx_end << ")";
        throw Slic3r::RuntimeError("TreeModelVolumes LayerPolygonCache index out of range");
    }
    return m_polygons[idx - m_idx_begin];
}

// or warning
// had to use a define beacuse the macro processing inside macro BOOST_LOG_TRIVIAL()
#define error_level_not_in_cache error

// FIXME Machine border is currently ignored.
static Polygons calculateMachineBorderCollision(Polygon machine_border)
{
    // Create a collision region covering the area outside the bed boundary so that
    // support influence areas are constrained to stay within the print bed.
    // Use a 100mm-expanded bounding box instead of a 1000mm offset to avoid
    // integer coordinate overflow (SCALING_FACTOR = 1e-6, 100mm = 1e8 units << INT32_MAX).
    BoundingBox   bbox   = get_extents(machine_border);
    const coord_t margin = coord_t(scaled<float>(100.f));
    bbox.min -= Point{margin, margin};
    bbox.max += Point{margin, margin};
    Polygons out;
    out.emplace_back(bbox.polygon()); // Large outer CCW rectangle
    machine_border.reverse();         // Bed boundary as CW hole, creating an annular region outside the bed
    out.emplace_back(std::move(machine_border));
    return out;
}

static Polygons simplify_avoidance_polygons(const Polygons& source, double tolerance)
{
    // Avoid nested task overhead for the common small case. Large avoidance layers contain
    // independent contours; simplify those in parallel while retaining the original contour
    // order so the result is bit-for-bit compatible with polygons_simplify().
    static constexpr size_t parallel_threshold = 64;
    if (source.size() < parallel_threshold)
        return polygons_simplify(source, tolerance);

    std::vector<Polygons> simplified_by_source(source.size());
    tbb::parallel_for(tbb::blocked_range<size_t>(0, source.size(), 8),
                      [&source, tolerance, &simplified_by_source](const tbb::blocked_range<size_t>& range) {
                          for (size_t source_idx = range.begin(); source_idx != range.end(); ++source_idx) {
                              const Polygon& source_polygon = source[source_idx];
                              Points simplified = MultiPoint::_douglas_peucker(to_polyline(source_polygon).points, tolerance);
                              simplified.pop_back();
                              const bool ccw = ClipperLib::Area(simplified) > 0.;
                              Polygons& output = simplified_by_source[source_idx];
                              for (Points& path : ClipperLib::SimplifyPolygons(
                                       ClipperUtils::SinglePathProvider(simplified), ClipperLib::pftNonZero, true)) {
                                  if (!ccw)
                                      std::reverse(path.begin(), path.end());
                                  output.emplace_back(std::move(path));
                              }
                          }
                      });

    size_t output_size = 0;
    for (const Polygons& polygons : simplified_by_source)
        output_size += polygons.size();
    Polygons output;
    output.reserve(output_size);
    for (Polygons& polygons : simplified_by_source)
        std::move(polygons.begin(), polygons.end(), std::back_inserter(output));
    return output;
}

TreeModelVolumes::TreeModelVolumes(const PrintObject& print_object,
                                   const BuildVolume& build_volume,
                                   const coord_t      max_move,
                                   const coord_t      max_move_slow,
                                   size_t             current_mesh_idx,
#ifdef SLIC3R_TREESUPPORTS_PROGRESS
                                   double progress_multiplier,
                                   double progress_offset,
#endif // SLIC3R_TREESUPPORTS_PROGRESS
                                   const std::vector<Polygons>& additional_excluded_areas)
    : // -2 to avoid rounding errors
    m_max_move{std::max<coord_t>(max_move - 2, 0)}
    , m_max_move_slow{std::max<coord_t>(max_move_slow - 2, 0)}
    ,
#ifdef SLIC3R_TREESUPPORTS_PROGRESS
    m_progress_multiplier{progress_multiplier}
    , m_progress_offset{progress_offset}
    ,
#endif // SLIC3R_TREESUPPORTS_PROGRESS
    m_machine_border{calculateMachineBorderCollision(build_volume.polygon())}
{
    m_bed_area = build_volume.polygon();
#if 0
    std::unordered_map<size_t, size_t> mesh_to_layeroutline_idx;
    for (size_t mesh_idx = 0; mesh_idx < storage.meshes.size(); ++ mesh_idx) {
        SliceMeshStorage mesh = storage.meshes[mesh_idx];
        bool added = false;
        for (size_t idx = 0; idx < m_layer_outlines.size(); ++ idx)
            if (TreeSupport::TreeSupportSettings(m_layer_outlines[idx].first) == TreeSupport::TreeSupportSettings(mesh.settings)) {
                added = true;
                mesh_to_layeroutline_idx[mesh_idx] = idx;
            }
        if (! added) {
            mesh_to_layeroutline_idx[mesh_idx] = m_layer_outlines.size();
            m_layer_outlines.emplace_back(mesh.settings, std::vector<Polygons>(storage.support.supportLayers.size(), Polygons()));
        }
    }
    for (size_t idx = 0; idx < m_layer_outlines.size(); ++ idx) {
        tbb::parallel_for(tbb::blocked_range<size_t>(0, m_layer_outlines[idx].second.size()),
            [&](const tbb::blocked_range<size_t> &range) {
            for (const size_t layer_idx = range.begin(); layer_idx < range.end(); ++ layer_idx)
                m_layer_outlines[idx].second[layer_idx] = union_(m_layer_outlines[idx].second[layer_idx]); 
        });
    }
    m_current_outline_idx = mesh_to_layeroutline_idx[current_mesh_idx];

#else
    {
        m_anti_overhang = print_object.slice_support_blockers();
        TreeSupportMeshGroupSettings mesh_settings(print_object);
        const TreeSupportSettings    config{mesh_settings, print_object.slicing_parameters()};
        m_current_min_xy_dist       = config.xy_min_distance;
        m_current_min_xy_dist_delta = config.xy_distance - m_current_min_xy_dist;
        assert(m_current_min_xy_dist_delta >= 0);
        m_increase_until_radius = config.increase_radius_until_radius;
        m_radius_0              = config.getRadius(0);
        m_raft_layers           = config.raft_layers;
        m_current_outline_idx   = 0;
        m_layer_outlines.emplace_back(mesh_settings, std::vector<Polygons>{});
        std::vector<Polygons>& outlines        = m_layer_outlines.front().second;
        size_t                 num_raft_layers = m_raft_layers.size();
        size_t                 num_layers      = print_object.layer_count() + num_raft_layers;

        m_support_layer_z.resize(num_layers);
        for (size_t layer_idx = 0; layer_idx < num_layers; ++layer_idx)
            m_support_layer_z[layer_idx] = layer_z(print_object.slicing_parameters(), config, layer_idx);

        m_model_surface_mesh = std::make_unique<TriangleMesh>(print_object.model_object()->raw_mesh());
        m_model_surface_mesh->transform(print_object.trafo_centered());

        outlines.assign(num_layers, Polygons{});
        tbb::parallel_for(tbb::blocked_range<size_t>(num_raft_layers, num_layers,
                                                     std::min<size_t>(1,
                                                                      std::max<size_t>(16,
                                                                                       num_layers /
                                                                                           (8 * tbb::this_task_arena::max_concurrency())))),
                          [&](const tbb::blocked_range<size_t>& range) {
                              for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++layer_idx)
                                  outlines[layer_idx] = polygons_simplify(to_polygons(
                                                                              print_object.get_layer(layer_idx - num_raft_layers)->lslices),
                                                                          mesh_settings.resolution);
                          });
    }
#endif

    m_support_rests_on_model = false;
    m_min_resolution         = std::numeric_limits<coord_t>::max();
    for (auto data_pair : m_layer_outlines) {
        m_support_rests_on_model |= !data_pair.first.support_material_buildplate_only;
        m_min_resolution = std::min(m_min_resolution, data_pair.first.resolution);
    }

#if 0
    for (size_t mesh_idx = 0; mesh_idx < storage.meshes.size(); mesh_idx++) {
        SliceMeshStorage mesh = storage.meshes[mesh_idx];
        tbb::parallel_for(tbb::blocked_range<size_t>(0, m_layer_outlines[mesh_to_layeroutline_idx[mesh_idx]].second.size()),
            [&](const tbb::blocked_range<size_t> &range) {
            for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++ layer_idx)
                if (layer_idx < mesh.layer_nr_max_filled_layer) {
                    Polygons outline = extractOutlineFromMesh(mesh, layer_idx);
                    append(m_layer_outlines[mesh_to_layeroutline_idx[mesh_idx]].second[layer_idx], outline);
                }
        });
    }
    if (! additional_excluded_areas.empty()) {
        tbb::parallel_for(tbb::blocked_range<size_t>(0, m_anti_overhang.size()),
            [&](const tbb::blocked_range<size_t> &range) {
            for (size_t layer_idx = range.begin(); layer_idx < range.end(); ++ layer_idx) {
                if (layer_idx < coord_t(additional_excluded_areas.size()))
                    append(m_anti_overhang[layer_idx], additional_excluded_areas[layer_idx]);
    //          if (SUPPORT_TREE_AVOID_SUPPORT_BLOCKER)
    //              append(m_anti_overhang[layer_idx], storage.support.supportLayers[layer_idx].anti_overhang);
    //FIXME block wipe tower
    //          if (storage.primeTower.enabled)
    //              append(m_anti_overhang[layer_idx], layer_idx == 0 ? storage.primeTower.outer_poly_first_layer : storage.primeTower.outer_poly);
                m_anti_overhang[layer_idx] = union_(m_anti_overhang[layer_idx]);
            }
        });
    }
#endif
}

std::optional<TreeModelVolumes::ModelSurfaceInfo> TreeModelVolumes::getModelSurfaceInfo(const Point&      target_position,
                                                                                        const LayerIndex target_layer) const
{
    if (m_model_surface_mesh == nullptr || m_model_surface_aabb_once == nullptr || target_layer < 0 ||
        size_t(target_layer) >= m_support_layer_z.size())
        return std::nullopt;

    std::call_once(*m_model_surface_aabb_once, [this]() { m_model_surface_aabb = std::make_unique<AABBMesh>(*m_model_surface_mesh); });

    const Vec2d target_xy_mm = unscaled<double>(target_position);
    const Vec3d query_point{target_xy_mm.x(), target_xy_mm.y(), m_support_layer_z[size_t(target_layer)]};
    int         face_id = -1;
    Vec3d       closest_point;
    const double distance_sq = m_model_surface_aabb->squared_distance(query_point, face_id, closest_point);
    if (face_id < 0 || !std::isfinite(distance_sq))
        return std::nullopt;

    return ModelSurfaceInfo{closest_point, m_model_surface_aabb->normal_by_face_id(face_id), std::sqrt(distance_sq)};
}

void TreeModelVolumes::precalculate(const PrintObject& print_object, const coord_t max_layer, std::function<void()> throw_on_cancel)
{
    auto t_start    = std::chrono::high_resolution_clock::now();
    m_precalculated = true;
    const std::string precalculating_text = _u8L("Precalculating tree support");
    constexpr int64_t progress_report_interval_ms = 5000;
    const auto now_ms = []() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    std::atomic<int64_t> next_progress_report_ms{now_ms()};
    const auto report_progress = [&print_object, progress_report_interval_ms, &next_progress_report_ms, &now_ms](
                                     const std::string& phase, size_t completed, size_t total, bool force) {
        const int64_t current_ms = now_ms();
        if (force) {
            next_progress_report_ms.store(current_ms + progress_report_interval_ms, std::memory_order_relaxed);
        } else {
            int64_t next_ms = next_progress_report_ms.load(std::memory_order_relaxed);
            if (current_ms < next_ms ||
                !next_progress_report_ms.compare_exchange_strong(
                    next_ms, current_ms + progress_report_interval_ms, std::memory_order_relaxed))
                return;
        }
        const size_t percent_hundredths =
            total == 0 || completed >= total ? 10000 : completed * 10000 / total;
        const size_t decimal = percent_hundredths % 100;
        const std::string percent = std::to_string(percent_hundredths / 100) + "." +
                                    (decimal < 10 ? "0" : "") + std::to_string(decimal) + "%";
        const std::string message = !phase.empty() && phase.back() == ')' ?
                                        phase.substr(0, phase.size() - 1) + ", " + percent + ")" :
                                        phase + ": " + percent;
        print_object.print()->set_status(55, message);
        BOOST_LOG_TRIVIAL(info) << message;
    };
    const auto make_status_progress = [&report_progress, &precalculating_text](size_t step) -> StatusProgress {
        const std::string phase = precalculating_text + " (" + std::to_string(step) + "/5)";
        return [&report_progress, phase](size_t completed, size_t total, bool force) {
            report_progress(phase, completed, total, force);
        };
    };

    // Get the config corresponding to one mesh that is in the current group. Which one has to be irrelevant.
    // Not the prettiest way to do this, but it ensures some calculations that may be a bit more complex
    // like inital layer diameter are only done in once.
    TreeSupportSettings config(m_layer_outlines[m_current_outline_idx].first, print_object.slicing_parameters());

    {
        // calculate which radius each layer in the tip may have.
        std::vector<coord_t> possible_tip_radiis;
        for (size_t distance_to_top = 0; distance_to_top <= config.tip_layers; ++distance_to_top) {
            possible_tip_radiis.emplace_back(ceilRadius(config.getRadius(distance_to_top)));
            possible_tip_radiis.emplace_back(ceilRadius(config.getRadius(distance_to_top) + m_current_min_xy_dist_delta));
        }
        sort_remove_duplicates(possible_tip_radiis);
        // It theoretically may happen in the tip, that the radius can change so much in-between 2 layers,
        // that a ceil step is skipped (as in there is a radius r so that ceilRadius(radius(dtt))<ceilRadius(r)<ceilRadius(radius(dtt+1))).
        // As such a radius will not reasonable happen in the tree and it will most likely not be requested,
        // there is no need to calculate them. So just skip these.
        for (coord_t radius_eval = m_radius_0; radius_eval <= config.branch_radius; radius_eval = ceilRadius(radius_eval + 1))
            if (!std::binary_search(possible_tip_radiis.begin(), possible_tip_radiis.end(), radius_eval))
                m_ignorable_radii.emplace_back(radius_eval);
    }

    if (throw_on_cancel)
        throw_on_cancel();

    // it may seem that the required avoidance can be of a smaller radius when going to model (no initial layer diameter for to model
    // branches) but as for every branch going towards the bp, the to model avoidance is required to check for possible merges with to model
    // branches, this assumption is in-fact wrong.
    std::unordered_map<coord_t, LayerIndex> radius_until_layer;
    // while it is possible to calculate, up to which layer the avoidance should be calculated, this simulation is easier to understand, and
    // does not need to be adjusted if something of the radius calculation is changed. Overhead with an assumed worst case of 6600 layers
    // was about 2ms
    for (LayerIndex distance_to_top = 0; distance_to_top <= max_layer; ++distance_to_top) {
        const LayerIndex current_layer             = max_layer - distance_to_top;
        auto             update_radius_until_layer = [&radius_until_layer, current_layer](coord_t r) {
            auto it = radius_until_layer.find(r);
            if (it == radius_until_layer.end())
                radius_until_layer.emplace_hint(it, r, current_layer);
        };
        // regular radius
        update_radius_until_layer(ceilRadius(config.getRadius(distance_to_top, 0) + m_current_min_xy_dist_delta));
        // the maximum radius that the radius with the min_xy_dist can achieve
        update_radius_until_layer(ceilRadius(config.getRadius(distance_to_top, 0)));
        update_radius_until_layer(ceilRadius(config.recommendedMinRadius(current_layer) + m_current_min_xy_dist_delta));
    }

    if (throw_on_cancel)
        throw_on_cancel();

    // Copy to deque to use in parallel for later.
    std::vector<RadiusLayerPair> relevant_avoidance_radiis{radius_until_layer.begin(), radius_until_layer.end()};
    const auto heavier_radius_first = [](const RadiusLayerPair& lhs, const RadiusLayerPair& rhs) {
        if (lhs.second != rhs.second)
            return lhs.second > rhs.second;
        return lhs.first < rhs.first;
    };
    std::sort(relevant_avoidance_radiis.begin(), relevant_avoidance_radiis.end(), heavier_radius_first);

    // Append additional radiis needed for collision.
    // To calculate collision holefree for every radius, the collision of radius m_increase_until_radius will be required.
    radius_until_layer[ceilRadius(m_increase_until_radius + m_current_min_xy_dist_delta)] = max_layer;
    // Collision for radius 0 needs to be calculated everywhere, as it will be used to ensure valid xy_distance in drawAreas.
    radius_until_layer[0] = max_layer;
    if (m_current_min_xy_dist_delta != 0)
        radius_until_layer[m_current_min_xy_dist_delta] = max_layer;

    // Now that required_avoidance_limit contains the maximum of ild and regular required radius just copy.
    std::vector<RadiusLayerPair> relevant_collision_radiis{radius_until_layer.begin(), radius_until_layer.end()};
    std::sort(relevant_collision_radiis.begin(), relevant_collision_radiis.end(), heavier_radius_first);

    // Calculate the relevant collisions
    calculateCollision(relevant_collision_radiis, throw_on_cancel, make_status_progress(1));

    // calculate a separate Collisions with all holes removed. These are relevant for some avoidances that try to avoid holes (called safe)
    std::vector<RadiusLayerPair> relevant_hole_collision_radiis;
    for (RadiusLayerPair key : relevant_avoidance_radiis)
        if (key.first < m_increase_until_radius + m_current_min_xy_dist_delta)
            relevant_hole_collision_radiis.emplace_back(key);

    // Hole-free collisions and placeable areas both depend on regular collisions, but not on each other.
    // Calculate them concurrently before avoidance propagation consumes both caches.
    {
        tbb::task_group task_group;
        task_group.run([this, &print_object, relevant_hole_collision_radiis, throw_on_cancel,
                        status_progress = make_status_progress(2)] {
            calculateCollisionHolefree(relevant_hole_collision_radiis, throw_on_cancel, status_progress);
        });
        if (m_support_rests_on_model)
            task_group.run([this, &print_object, relevant_avoidance_radiis, throw_on_cancel,
                            status_progress = make_status_progress(3)] {
                calculatePlaceables(relevant_avoidance_radiis, throw_on_cancel, status_progress);
            });
        task_group.wait();
    }

    auto t_coll = std::chrono::high_resolution_clock::now();

    // Calculate the relevant avoidances in parallel as far as possible
    {
        tbb::task_group task_group;
        task_group.run([this, &print_object, relevant_avoidance_radiis, throw_on_cancel, status_progress = make_status_progress(4)] {
            calculateAvoidance(relevant_avoidance_radiis, true, m_support_rests_on_model, throw_on_cancel, status_progress);
        });
        task_group.run([this, &print_object, relevant_avoidance_radiis, throw_on_cancel, status_progress = make_status_progress(5)] {
            calculateWallRestrictions(relevant_avoidance_radiis, throw_on_cancel, status_progress);
        });
        task_group.wait();
    }
    auto t_end   = std::chrono::high_resolution_clock::now();
    auto dur_col = 0.001 * std::chrono::duration_cast<std::chrono::microseconds>(t_coll - t_start).count();
    auto dur_avo = 0.001 * std::chrono::duration_cast<std::chrono::microseconds>(t_end - t_coll).count();

    //    m_precalculated = true;
    BOOST_LOG_TRIVIAL(info) << "Precalculating collision took" << dur_col << " ms. Precalculating avoidance took " << dur_avo << " ms.";

#if 0
    // Paint caches into SVGs:
    auto paint_cache_into_SVGs = [this](const RadiusLayerPolygonCache &cache, std::string_view name) {
        const std::vector<std::pair<RadiusLayerPair, std::reference_wrapper<const Polygons>>> sorted = cache.sorted();
        static constexpr const std::string_view colors[] = {
            "red", "green", "blue", "magenta", "orange"
        };
        static constexpr const size_t num_colors = sizeof(colors) / sizeof(colors[0]);
        for (size_t i = 0; i < sorted.size();) {
            // Find range of cache items with the same layer index.
            size_t j = i;
            for (++ j; j < sorted.size() && sorted[i].first.second == sorted[j].first.second; ++ j) ;
            // Collect expolygons in reverse order (largest to smallest).
            std::vector<std::pair<Slic3r::ExPolygons, SVG::ExPolygonAttributes>> expolygons_with_attributes;
            for (int k = int(j - 1); k >= int(i); -- k) {
                std::string legend = format("radius-%1%", unscaled<float>(sorted[k].first.first));
                expolygons_with_attributes.push_back({ union_ex(sorted[k].second), SVG::ExPolygonAttributes(legend, std::string(colors[(k - int(i)) % num_colors]), 1.) });
                SVG::export_expolygons(debug_out_path("treesupport_cache-%s-%d-%s.svg", name.data(), sorted[i].first.second, legend.c_str()), { expolygons_with_attributes.back() });
            }
            // Render the range of per radius collision polygons into a common SVG.
            SVG::export_expolygons(debug_out_path("treesupport_cache-%s-%d.svg", name.data(), sorted[i].first.second), expolygons_with_attributes);
            i = j;
        }
    };
    paint_cache_into_SVGs(m_collision_cache,                    "collision_cache");
    paint_cache_into_SVGs(m_collision_cache_holefree,           "collision_cache_holefree");
    paint_cache_into_SVGs(m_avoidance_cache,                    "avoidance_cache");
    paint_cache_into_SVGs(m_avoidance_cache_slow,               "avoidance_cache_slow");
    paint_cache_into_SVGs(m_avoidance_cache_to_model,           "avoidance_cache_to_model");
    paint_cache_into_SVGs(m_avoidance_cache_to_model_slow,      "avoidance_cache_to_model_slow");
    paint_cache_into_SVGs(m_placeable_areas_cache,              "placable_areas_cache");
    paint_cache_into_SVGs(m_avoidance_cache_holefree,           "avoidance_cache_holefree");
    paint_cache_into_SVGs(m_avoidance_cache_holefree_to_model,  "avoidance_cache_holefree_to_model");
    paint_cache_into_SVGs(m_wall_restrictions_cache,            "wall_restrictions_cache");
    paint_cache_into_SVGs(m_wall_restrictions_cache_min,        "wall_restrictions_cache_min");
#endif
}

const Polygons& TreeModelVolumes::getCollision(const coord_t orig_radius, LayerIndex layer_idx, bool min_xy_dist) const
{
    const coord_t radius = this->ceilRadius(orig_radius, min_xy_dist);
    if (std::optional<std::reference_wrapper<const Polygons>> result = m_collision_cache.getArea({radius, layer_idx}); result)
        return (*result).get();
    if (m_precalculated) {
        BOOST_LOG_TRIVIAL(error_level_not_in_cache) << "Had to calculate collision at radius " << radius << " and layer " << layer_idx
                                                    << ", but precalculate was called. Performance may suffer!";
        tree_supports_show_error("Not precalculated Collision requested."sv, false);
    }
    const_cast<TreeModelVolumes*>(this)->calculateCollision(radius, layer_idx, [] {});
    return getCollision(orig_radius, layer_idx, min_xy_dist);
}

// Get a collision area at a given layer for a radius that is a lower or equial to the key radius.
// It is expected that the collision area is precalculated for a given layer at least for the radius zero.
// Used for pushing tree supports away from object during the final Organic optimization step.
std::optional<std::pair<coord_t, std::reference_wrapper<const Polygons>>> TreeModelVolumes::get_collision_lower_bound_area(
    LayerIndex layer_id, coord_t max_radius) const
{
    return m_collision_cache.get_lower_bound_area({max_radius, layer_id});
}

// Private. Only called internally by calculateAvoidance() and calculateAvoidanceToModel(), radius is already snapped to grid.
const Polygons& TreeModelVolumes::getCollisionHolefree(coord_t radius, LayerIndex layer_idx) const
{
    assert(radius == this->ceilRadius(radius));
    assert(radius < m_increase_until_radius + m_current_min_xy_dist_delta);
    if (std::optional<std::reference_wrapper<const Polygons>> result = m_collision_cache_holefree.getArea({radius, layer_idx}); result)
        return (*result).get();
    if (m_precalculated) {
        BOOST_LOG_TRIVIAL(error_level_not_in_cache) << "Had to calculate collision holefree at radius " << radius << " and layer "
                                                    << layer_idx << ", but precalculate was called. Performance may suffer!";
        tree_supports_show_error("Not precalculated Holefree Collision requested."sv, false);
    }
    const_cast<TreeModelVolumes*>(this)->calculateCollisionHolefree({radius, layer_idx});
    return getCollisionHolefree(radius, layer_idx);
}

const Polygons& TreeModelVolumes::getAvoidance(
    const coord_t orig_radius, LayerIndex layer_idx, AvoidanceType type, bool to_model, bool min_xy_dist) const
{
    if (layer_idx == 0) // What on the layer directly above buildplate do i have to avoid to reach the buildplate ...
        return getCollision(orig_radius, layer_idx, min_xy_dist);

    const coord_t radius = this->ceilRadius(orig_radius, min_xy_dist);
    if (type == AvoidanceType::FastSafe && radius >= m_increase_until_radius + m_current_min_xy_dist_delta)
        // no holes anymore by definition at this request
        type = AvoidanceType::Fast;

    if (std::optional<std::reference_wrapper<const Polygons>> result = this->avoidance_cache(type, to_model).getArea({radius, layer_idx});
        result)
        return (*result).get();

    if (m_precalculated) {
        if (to_model) {
            BOOST_LOG_TRIVIAL(error_level_not_in_cache) << "Had to calculate Avoidance to model at radius " << radius << " and layer "
                                                        << layer_idx << ", but precalculate was called. Performance may suffer!";
            tree_supports_show_error("Not precalculated Avoidance(to model) requested."sv, false);
        } else {
            BOOST_LOG_TRIVIAL(error_level_not_in_cache) << "Had to calculate Avoidance at radius " << radius << " and layer " << layer_idx
                                                        << ", but precalculate was called. Performance may suffer!";
            tree_supports_show_error("Not precalculated Avoidance(to buildplate) requested."sv, false);
        }
    }
    const_cast<TreeModelVolumes*>(this)->calculateAvoidance({radius, layer_idx}, !to_model, to_model);
    // Retrive failed and correct result was calculated. Now it has to be retrived.
    return getAvoidance(orig_radius, layer_idx, type, to_model, min_xy_dist);
}

const Polygons& TreeModelVolumes::getPlaceableAreas(const coord_t         orig_radius,
                                                    LayerIndex            layer_idx,
                                                    std::function<void()> throw_on_cancel) const
{
    const coord_t radius = ceilRadius(orig_radius);
    if (std::optional<std::reference_wrapper<const Polygons>> result = m_placeable_areas_cache.getArea({radius, layer_idx}); result)
        return (*result).get();
    if (m_precalculated) {
        BOOST_LOG_TRIVIAL(error_level_not_in_cache) << "Had to calculate Placeable Areas at radius " << radius << " and layer " << layer_idx
                                                    << ", but precalculate was called. Performance may suffer!";
        tree_supports_show_error("Not precalculated Placeable areas requested."sv, false);
    }
    if (orig_radius == 0)
        // Placable areas for radius 0 are calculated in the general collision code.
        return this->getCollision(0, layer_idx, true);
    const_cast<TreeModelVolumes*>(this)->calculatePlaceables(radius, layer_idx, throw_on_cancel);
    return getPlaceableAreas(orig_radius, layer_idx, throw_on_cancel);
}

const Polygons& TreeModelVolumes::getWallRestriction(const coord_t orig_radius, LayerIndex layer_idx, bool min_xy_dist) const
{
    assert(layer_idx > 0);
    if (layer_idx == 0)
        // Should never be requested as there will be no going below layer 0 ...,
        // but just to be sure some semi-sane catch. Alternative would be empty Polygon.
        return getCollision(orig_radius, layer_idx, min_xy_dist);

    min_xy_dist &= m_current_min_xy_dist_delta > 0;

    const coord_t radius = ceilRadius(orig_radius);
    if (std::optional<std::reference_wrapper<const Polygons>> result =
            (min_xy_dist ? m_wall_restrictions_cache_min : m_wall_restrictions_cache).getArea({radius, layer_idx});
        result)
        return (*result).get();
    if (m_precalculated) {
        BOOST_LOG_TRIVIAL(error_level_not_in_cache) << "Had to calculate Wall restricions at radius " << radius << " and layer "
                                                    << layer_idx << ", but precalculate was called. Performance may suffer!";
        tree_supports_show_error(min_xy_dist ? "Not precalculated Wall restriction of minimum xy distance requested )." :
                                               "Not precalculated Wall restriction requested )."sv,
                                 false);
    }
    const_cast<TreeModelVolumes*>(this)->calculateWallRestrictions({radius, layer_idx});
    return getWallRestriction(orig_radius, layer_idx,
                              min_xy_dist); // Retrieve failed and correct result was calculated. Now it has to be retrieved.
}

void TreeModelVolumes::calculateCollision(const std::vector<RadiusLayerPair>& keys, std::function<void()> throw_on_cancel,
                                          StatusProgress status_progress)
{
    if (keys.empty()) {
        if (status_progress)
            status_progress(0, 0, true);
        return;
    }

    // The union of the machine border and a model layer is independent of the
    // requested branch radius. Normalize it once and share it among all radius
    // calculations instead of repeating the same Clipper union for every key.
    std::vector<std::vector<ExPolygons>> normalized_collision_areas(m_layer_outlines.size());
    for (size_t outline_idx = 0; outline_idx < m_layer_outlines.size(); ++outline_idx) {
        const std::vector<Polygons>& outlines = m_layer_outlines[outline_idx].second;
        std::vector<ExPolygons>& normalized = normalized_collision_areas[outline_idx];
        normalized.resize(outlines.size());
        tbb::parallel_for(tbb::blocked_range<size_t>(0, outlines.size()), [&](const tbb::blocked_range<size_t>& range) {
            for (size_t layer_idx = range.begin(); layer_idx != range.end(); ++layer_idx) {
                Polygons collision_areas = m_machine_border;
                append(collision_areas, outlines[layer_idx]);
                normalized[layer_idx] = union_ex(collision_areas);
                if (throw_on_cancel)
                    throw_on_cancel();
            }
        });
    }

    std::atomic<size_t> completed{0};
    if (status_progress)
        status_progress(0, keys.size(), true);
    tbb::parallel_for(tbb::blocked_range<size_t>(0, keys.size()), [&](const tbb::blocked_range<size_t>& range) {
        for (size_t ikey = range.begin(); ikey != range.end(); ++ikey) {
            const LayerIndex radius        = keys[ikey].first;
            const size_t     max_layer_idx = keys[ikey].second;
            // recursive call to parallel_for.
            calculateCollision(radius, max_layer_idx, throw_on_cancel, &normalized_collision_areas);
            const size_t done = completed.fetch_add(1, std::memory_order_relaxed) + 1;
            if (status_progress)
                status_progress(done, keys.size(), false);
        }
    });
    if (status_progress)
        status_progress(completed.load(std::memory_order_relaxed), keys.size(), true);
}

void TreeModelVolumes::calculateCollision(const coord_t radius, const LayerIndex max_layer_idx, std::function<void()> throw_on_cancel,
                                          const std::vector<std::vector<ExPolygons>>* normalized_collision_areas)
{
    //    assert(radius == this->ceilRadius(radius));

    // Process the outlines from least layers to most layers so that the final union will run over the longest vector.
    std::vector<size_t> layer_outline_indices(m_layer_outlines.size(), 0);
    std::iota(layer_outline_indices.begin(), layer_outline_indices.end(), 0);
    std::sort(layer_outline_indices.begin(), layer_outline_indices.end(),
              [this](size_t i, size_t j) { return m_layer_outlines[i].second.size() < m_layer_outlines[j].second.size(); });

    // Do not clamp to outline size: support/raft can request a layer above the model.
    // Clamping left the cache empty, then getCollision retried forever.
    const LayerIndex collision_end   = std::max(LayerIndex(0), max_layer_idx) + 1;
    const LayerIndex collision_begin = std::min(m_collision_cache.getMaxCalculatedLayer(radius) + 1, collision_end);
    if (collision_begin >= collision_end)
        return;

    LayerPolygonCache data;
    data.allocate(collision_begin, collision_end);

    const bool        calculate_placable = m_support_rests_on_model && radius == 0;
    LayerPolygonCache data_placeable;
    if (calculate_placable)
        data_placeable.allocate(data.begin(), data.end());

    for (size_t outline_idx : layer_outline_indices)
        if (const std::vector<Polygons>& outlines = m_layer_outlines[outline_idx].second; !outlines.empty()) {
            const TreeSupportMeshGroupSettings& settings     = m_layer_outlines[outline_idx].first;
            const coord_t                       layer_height = settings.layer_height;
            const int     z_distance_bottom_layers           = int(round(double(settings.support_bottom_distance) / double(layer_height)));
            const int     z_distance_top_layers              = int(round(double(settings.support_top_distance) / double(layer_height)));
            const coord_t xy_distance =
                outline_idx == m_current_outline_idx ?
                    m_current_min_xy_dist :
                    // technically this causes collision for the normal xy_distance to be larger by m_current_min_xy_dist_delta for all
                    // not currently processing meshes as this delta will be added at request time.
                    // avoiding this would require saving each collision for each outline_idx separately.
                    // and later for each avoidance... But avoidance calculation has to be for the whole scene and can NOT be done for each
                    // outline_idx separately and combined later. so avoiding this inaccuracy seems infeasible as it would require 2x the
                    // avoidance calculations => 0.5x the performance.
                    // FIXME support_xy_distance is not corrected for "soluble" flag, see TreeSupportSettings constructor.
                    settings.support_xy_distance;

            // 1) Calculate offsets of collision areas in parallel.
            LayerPolygonCache collision_areas_offsetted;
            collision_areas_offsetted.allocate(std::max<LayerIndex>(0, data.begin() - z_distance_bottom_layers),
                                               std::min<LayerIndex>(outlines.size(), data.end() + z_distance_top_layers));
            tbb::parallel_for(tbb::blocked_range<LayerIndex>(collision_areas_offsetted.begin(), collision_areas_offsetted.end()),
                              [&outlines, &machine_border = std::as_const(m_machine_border), normalized_collision_areas, outline_idx,
                               offset_value = radius + xy_distance, &collision_areas_offsetted,
                               &throw_on_cancel](const tbb::blocked_range<LayerIndex>& range) {
                                  for (LayerIndex layer_idx = range.begin(); layer_idx != range.end(); ++layer_idx) {
                                      if (layer_idx < 0 || size_t(layer_idx) >= outlines.size() ||
                                          !collision_areas_offsetted.has(layer_idx))
                                          continue;
                                      const ExPolygons* normalized = normalized_collision_areas == nullptr ?
                                                                         nullptr :
                                                                         &(*normalized_collision_areas)[outline_idx][layer_idx];
                                      // jtRound is not needed here, as the overshoot can not cause errors in the algorithm, because no
                                      // assumptions are made about the model. if a key does not exist when it is accessed it is added!
                                      if (offset_value == 0 || normalized == nullptr) {
                                          Polygons collision_areas = machine_border;
                                          append(collision_areas, outlines[layer_idx]);
                                          collision_areas_offsetted[layer_idx] = offset_value == 0 ?
                                                                                     union_(collision_areas) :
                                                                                     offset(union_ex(collision_areas), offset_value,
                                                                                            ClipperLib::jtMiter, 1.2);
                                      } else
                                          collision_areas_offsetted[layer_idx] = offset(*normalized, offset_value, ClipperLib::jtMiter, 1.2);
                                      if (throw_on_cancel)
                                          throw_on_cancel();
                                  }
                              });

            // 2) Sum over top / bottom ranges.
            const bool processing_last_mesh = outline_idx == layer_outline_indices.size();
            tbb::parallel_for(tbb::blocked_range<LayerIndex>(data.begin(), data.end()),
                              [&collision_areas_offsetted, &outlines, &layer_outlines_sharp = m_layer_outlines_sharp,
                               &machine_border = m_machine_border, normalized_collision_areas, outline_idx,
                               &anti_overhang = m_anti_overhang, radius, xy_distance, z_distance_bottom_layers,
                               z_distance_top_layers, min_resolution = m_min_resolution, &data,
                               processing_last_mesh, &throw_on_cancel](const tbb::blocked_range<LayerIndex>& range) {
                                  for (LayerIndex layer_idx = range.begin(); layer_idx != range.end(); ++layer_idx) {
                                      Polygons collisions;

                                      auto iter = layer_outlines_sharp.find(layer_idx);
                                      if (iter != layer_outlines_sharp.end())
                                          append(collisions, iter->second);

                                      for (int i = -z_distance_bottom_layers; i <= 0; ++i)
                                          if (int j = layer_idx + i; collision_areas_offsetted.has(j))
                                              append(collisions, collision_areas_offsetted[j]);
                                      for (int i = 1; i <= z_distance_top_layers; ++i)
                                          if (int j = layer_idx + i; j < int(outlines.size())) {
                                              // If just the collision (including the xy distance) of the layers above is accumulated, it
                                              // leads to the following issue: Example: assuming the z distance is 2 layer
                                              // + = xy_distance
                                              // - = model
                                              // o = overhang of the area two layers above that should result in tips on this layer
                                              //
                                              //  +-----+
                                              //   +-----+
                                              //    +-----+
                                              //   o +-----+
                                              // If just the collision above is accumulated the overhang will get overwritten by the
                                              // xy_distance of the layer below the overhang...
                                              //
                                              // This only causes issues if the overhang area is thinner than xy_distance
                                              // Just accumulating areas of the model above without the xy distance is also problematic, as
                                              // then support may get closer to the model (on the diagonal downwards) than the user
                                              // intended. Example (s = support):
                                              //  +-----+
                                              //   +-----+
                                              //   +-----+
                                              //   s+-----+

                                              // technically the calculation below is off by one layer, as the actual distance between
                                              // plastic one layer down is 0 not layer height, as this layer is filled with said plastic.
                                              // But otherwise a part of the overhang that is expected to be supported is overwritten by the
                                              // remaining part of the xy distance of the layer below the to be supported area.
                                              coord_t required_range_x = (xy_distance - ((i - (z_distance_top_layers == 1 ? 0.5 : 0)) *
                                                                                         xy_distance / z_distance_top_layers));
                                              // the conditional -0.5 ensures that plastic can never touch on the diagonal
                                              // downward when the z_distance_top_layers = 1. It is assumed to be better to
                                              // not support an overhang<90 degree than to risk fusing to it.
                                              const ExPolygons* normalized = normalized_collision_areas == nullptr ?
                                                                                 nullptr :
                                                                                 &(*normalized_collision_areas)[outline_idx][j];
                                              if (normalized != nullptr)
                                                  append(collisions,
                                                         offset(*normalized, radius + required_range_x,
                                                                ClipperLib::jtMiter, 1.2));
                                              else {
                                                  Polygons collision_areas_original = machine_border;
                                                  append(collision_areas_original, outlines[j]);
                                                  append(collisions,
                                                         offset(union_ex(collision_areas_original), radius + required_range_x,
                                                                ClipperLib::jtMiter, 1.2));
                                              }
                                          }
                                      collisions = processing_last_mesh && layer_idx < int(anti_overhang.size()) ?
                                                       union_(collisions, offset(union_ex(anti_overhang[layer_idx]), radius,
                                                                                 ClipperLib::jtMiter, 1.2)) :
                                                       union_(collisions);
                                      auto& dst  = data[layer_idx];
                                      if (processing_last_mesh) {
                                          if (!dst.empty())
                                              collisions = union_(collisions, dst);
                                          dst = polygons_simplify(collisions, min_resolution);
                                      } else
                                          append(dst, std::move(collisions));
                                      if (throw_on_cancel)
                                          throw_on_cancel();
                                  }
                              });

            // 3) Optionally calculate placables.
            if (calculate_placable) {
                // Calculating both the collision areas and placable areas.
                tbb::parallel_for(tbb::blocked_range<LayerIndex>(std::max(z_distance_bottom_layers + 1, data.begin()), data.end()),
                                  [&collision_areas_offsetted, &outlines, &anti_overhang = m_anti_overhang, processing_last_mesh,
                                   min_resolution = m_min_resolution, z_distance_bottom_layers, xy_distance, &data_placeable,
                                   &throw_on_cancel](const tbb::blocked_range<LayerIndex>& range) {
                                      for (LayerIndex layer_idx = range.begin(); layer_idx != range.end(); ++layer_idx) {
                                          LayerIndex layer_idx_below = layer_idx - z_distance_bottom_layers - 1;
                                          if (layer_idx_below < 0 || size_t(layer_idx_below) >= outlines.size() ||
                                              !collision_areas_offsetted.has(layer_idx) || !data_placeable.has(layer_idx)) {
                                                continue;
                                          }
                                  
                                          const Polygons& current  = collision_areas_offsetted[layer_idx];
                                          const Polygons& below    = outlines[layer_idx_below];
                                          Polygons        placable = diff(
                                              // Inflate the surface to sit on by the separation distance to increase chance of a support
                                              // being placed on a sloped surface.
                                              offset(below, xy_distance), layer_idx_below < int(anti_overhang.size()) ?
                                                                                     union_(current, anti_overhang[layer_idx_below]) :
                                                                                     current);
                                          auto& dst = data_placeable[layer_idx];
                                          if (processing_last_mesh) {
                                              if (!dst.empty())
                                                  placable = union_(placable, dst);
                                              dst = polygons_simplify(placable, min_resolution);
                                          } else
                                              append(dst, placable);
                                          if (throw_on_cancel)
                                              throw_on_cancel();
                                      }
                                  });
            } else {
                // Calculating just the collision areas.
            }
        }
#ifdef SLIC3R_TREESUPPORTS_PROGRESS
    {
        std::lock_guard<std::mutex> critical_section(*m_critical_progress);
        if (m_precalculated && m_precalculation_progress < TREE_PROGRESS_PRECALC_COLL) {
            m_precalculation_progress += TREE_PROGRESS_PRECALC_COLL / keys.size();
            Progress::messageProgress(Progress::Stage::SUPPORT, m_precalculation_progress * m_progress_multiplier + m_progress_offset,
                                      TREE_PROGRESS_TOTAL);
        }
    }
#endif
    if (throw_on_cancel)
        throw_on_cancel();
    m_collision_cache.insert(std::move(data), radius);
    if (calculate_placable)
        m_placeable_areas_cache.insert(std::move(data_placeable), radius);
}

void TreeModelVolumes::calculateCollisionHolefree(const std::vector<RadiusLayerPair>& keys, std::function<void()> throw_on_cancel,
                                                  StatusProgress status_progress)
{
    if (keys.empty()) {
        if (status_progress)
            status_progress(0, 0, true);
        return;
    }
    LayerIndex max_layer = 0;
    for (long long unsigned int i = 0; i < keys.size(); i++)
        max_layer = std::max(max_layer, keys[i].second);

    const size_t total_layers = keys.empty() ? 0 : size_t(max_layer) + 1;
    std::atomic<size_t> completed{0};
    if (status_progress)
        status_progress(0, total_layers, true);
    tbb::parallel_for(tbb::blocked_range<LayerIndex>(0, max_layer + 1, keys.size()), [&](const tbb::blocked_range<LayerIndex>& range) {
        std::vector<std::pair<RadiusLayerPair, Polygons>> data;
        data.reserve(range.size() * keys.size());
        for (LayerIndex layer_idx = range.begin(); layer_idx < range.end(); ++layer_idx) {
            for (RadiusLayerPair key : keys)
                if (layer_idx <= key.second) {
                    // Logically increase the collision by m_increase_until_radius
                    coord_t radius = key.first;
                    assert(radius == this->ceilRadius(radius));
                    assert(radius < m_increase_until_radius + m_current_min_xy_dist_delta);
                    coord_t increase_radius_ceil = ceilRadius(m_increase_until_radius, false) - radius;
                    assert(increase_radius_ceil > 0);
                    // this union is important as otherwise holes(in form of lines that will increase to holes in a later step) can get
                    // unioned onto the area.
                    data.emplace_back(RadiusLayerPair(radius, layer_idx),
                                      polygons_simplify(offset(union_ex(this->getCollision(m_increase_until_radius, layer_idx, false)),
                                                               5 - increase_radius_ceil, ClipperLib::jtRound, m_min_resolution),
                                                        m_min_resolution));
                    if (throw_on_cancel)
                        throw_on_cancel();
                }
            const size_t done = completed.fetch_add(1, std::memory_order_relaxed) + 1;
            if (status_progress)
                status_progress(done, total_layers, false);
        }
        m_collision_cache_holefree.insert(std::move(data));
    });
    if (status_progress)
        status_progress(completed.load(std::memory_order_relaxed), total_layers, true);
}

void TreeModelVolumes::calculateAvoidance(const std::vector<RadiusLayerPair>& keys,
                                          bool                                to_build_plate,
                                          bool                                to_model,
                                          std::function<void()>               throw_on_cancel,
                                          StatusProgress                      status_progress)
{
    // For every RadiusLayer pair there are 3 avoidances that have to be calculated.
    // Prepare tasks for parallelization.
    struct AvoidanceTask
    {
        AvoidanceType type;
        coord_t       radius;
        LayerIndex    max_required_layer;
        bool          to_model;
        LayerIndex    start_layer;

        bool slow() const { return this->type == AvoidanceType::Slow; }
        bool holefree() const { return this->type == AvoidanceType::FastSafe; }
    };

    std::vector<AvoidanceTask> avoidance_tasks;
    avoidance_tasks.reserve((int(to_build_plate) + int(to_model)) * keys.size() * size_t(AvoidanceType::Count));

    for (int iter_idx = 0; iter_idx < 2 * int(keys.size()) * int(AvoidanceType::Count); ++iter_idx) {
        AvoidanceTask task{
            AvoidanceType(iter_idx % int(AvoidanceType::Count)),
            keys[iter_idx / 6].first,  // radius
            keys[iter_idx / 6].second, // max_layer
            ((iter_idx / 3) & 1) != 0  // to_model
        };
        // Ensure start_layer is at least 1 as if no avoidance was calculated yet getMaxCalculatedLayer() returns -1.
        task.start_layer = std::max<LayerIndex>(1, 1 + avoidance_cache(task.type, task.to_model).getMaxCalculatedLayer(task.radius));
        if (task.start_layer > task.max_required_layer) {
            BOOST_LOG_TRIVIAL(debug) << "Calculation requested for value already calculated?";
            continue;
        }
        if ((task.to_model ? to_model : to_build_plate) &&
            (!task.holefree() || task.radius < m_increase_until_radius + m_current_min_xy_dist_delta))
            avoidance_tasks.emplace_back(task);
    }

    std::sort(avoidance_tasks.begin(), avoidance_tasks.end(), [](const AvoidanceTask& lhs, const AvoidanceTask& rhs) {
        const LayerIndex lhs_layers = lhs.max_required_layer - lhs.start_layer + 1;
        const LayerIndex rhs_layers = rhs.max_required_layer - rhs.start_layer + 1;
        if (lhs_layers != rhs_layers)
            return lhs_layers > rhs_layers;
        if (lhs.to_model != rhs.to_model)
            return lhs.to_model > rhs.to_model;
        if (lhs.type != rhs.type)
            return lhs.type < rhs.type;
        return lhs.radius < rhs.radius;
    });

    if (throw_on_cancel)
        throw_on_cancel();

    // Buildplate and to-model chains retain their own numerical history.
    // Even an empty clipping operation may change the contour representation
    // consumed by the following simplification, so their prefixes cannot be shared.
    std::atomic<size_t> completed{0};
    if (status_progress)
        status_progress(0, avoidance_tasks.size(), true);
    tbb::parallel_for(tbb::blocked_range<size_t>(0, avoidance_tasks.size(), 1),
                      [this, &avoidance_tasks, &throw_on_cancel, &status_progress, &completed]
                      (const tbb::blocked_range<size_t>& range) {
        using AvoidanceData = std::vector<std::pair<RadiusLayerPair, Polygons>>;
        auto propagate = [this, &throw_on_cancel](const AvoidanceTask& task,
                                                  LayerIndex          start_layer,
                                                  LayerIndex          end_layer,
                                                  const Polygons&     initial_avoidance,
                                                  AvoidanceData&      data) -> const Polygons* {
            const Polygons* previous_avoidance = &initial_avoidance;
            if (start_layer > end_layer)
                return previous_avoidance;
            assert(!task.holefree() || task.radius < m_increase_until_radius + m_current_min_xy_dist_delta);
            const bool collision_holefree = (task.slow() || task.holefree()) &&
                                            task.radius < m_increase_until_radius + m_current_min_xy_dist_delta;
            const float max_move = task.slow() ? m_max_move_slow : m_max_move;
            // Limiting the offset step so that unioning the shrunk latest_avoidance with the current layer collisions
            // will not create gaps in the resulting avoidance region letting a tree support branch tunneling through an object wall.
            float move_step = 1.9 * std::max(task.radius, m_current_min_xy_dist);
            if (move_step <= 0.0f) // for min radius
                move_step = 1.9f * this->ceilRadius(1, 0);
            int move_steps = std::max(1, round_up_divide<int>(max_move, move_step));
            assert(move_steps > 0);
            float last_move_step = max_move - (move_steps - 1) * move_step;
            if (last_move_step < scaled<float>(0.05)) {
                // assert(move_steps > 1);
                if (move_steps > 1) {
                    // Avoid taking a very short last step, stretch the other steps a bit instead.
                    move_step      = max_move / (--move_steps);
                    last_move_step = move_step;
                }
            }
            for (LayerIndex layer_idx = start_layer; layer_idx <= end_layer; ++layer_idx) {
                // Merge current layer collisions with shrunk last_avoidance.
                const Polygons& current_layer_collisions = collision_holefree ? getCollisionHolefree(task.radius, layer_idx) :
                                                                                getCollision(task.radius, layer_idx, true);
                // For mildly steep branch angles only one step will be taken.
                Polygons latest_avoidance;
                for (int istep = 0; istep < move_steps; ++istep) {
                    const Polygons& step_input = istep == 0 ? *previous_avoidance : latest_avoidance;
                    latest_avoidance = union_(
                        current_layer_collisions,
                        offset(step_input, istep + 1 == move_steps ? -last_move_step : -move_step,
                               ClipperLib::jtRound, m_min_resolution));
                }
                if (task.to_model) {
                    const Polygons &placeable = getPlaceableAreas(task.radius, layer_idx, throw_on_cancel);
                    // Preserve the historical solve even when placeable is empty.
                    latest_avoidance = diff(latest_avoidance, placeable);
                }
                latest_avoidance = simplify_avoidance_polygons(latest_avoidance, m_min_resolution);
                data.emplace_back(RadiusLayerPair{task.radius, layer_idx}, std::move(latest_avoidance));
                previous_avoidance = &data.back().second;
                if (throw_on_cancel)
                    throw_on_cancel();
            }
            return previous_avoidance;
        };

        for (size_t task_idx = range.begin(); task_idx < range.end(); ++task_idx) {
            const AvoidanceTask &task = avoidance_tasks[task_idx];
            const LayerIndex total_layers = task.max_required_layer - task.start_layer + 1;
            if (task.to_model)
                getPlaceableAreas(task.radius, task.max_required_layer, throw_on_cancel);
            const Polygons& latest = getAvoidance(task.radius, task.start_layer - 1, task.type, task.to_model, true);
            AvoidanceData data;
            data.reserve(total_layers);
            propagate(task, task.start_layer, task.max_required_layer, latest, data);
            avoidance_cache(task.type, task.to_model).insert(std::move(data));
#ifdef SLIC3R_TREESUPPORTS_PROGRESS
            {
                std::lock_guard<std::mutex> critical_section(*m_critical_progress);
                if (m_precalculated && m_precalculation_progress < TREE_PROGRESS_PRECALC_COLL + TREE_PROGRESS_PRECALC_AVO) {
                    m_precalculation_progress += to_model                 ? 0.4 * TREE_PROGRESS_PRECALC_AVO / (keys.size() * 3) :
                                                 m_support_rests_on_model ? 0.4 :
                                                                            1 * TREE_PROGRESS_PRECALC_AVO / (keys.size() * 3);
                    Progress::messageProgress(Progress::Stage::SUPPORT,
                                              m_precalculation_progress * m_progress_multiplier + m_progress_offset, TREE_PROGRESS_TOTAL);
                }
            }
#endif
            const size_t done = completed.fetch_add(1, std::memory_order_relaxed) + 1;
            if (status_progress)
                status_progress(done, avoidance_tasks.size(), false);
        }
    });
    if (status_progress)
        status_progress(completed.load(std::memory_order_relaxed), avoidance_tasks.size(), true);
}

void TreeModelVolumes::calculatePlaceables(const std::vector<RadiusLayerPair>& keys, std::function<void()> throw_on_cancel,
                                           StatusProgress status_progress)
{
    // The zero-radius source of each layer is shared by all requested branch radii.
    // Normalize it once for this batch; per-radius offsets and published caches stay unchanged.
    std::vector<ExPolygons> normalized_placeables;
    if (keys.size() > 1) {
        LayerIndex max_layer = 0;
        for (const RadiusLayerPair& key : keys)
            max_layer = std::max(max_layer, key.second);
        std::vector<unsigned char> required(size_t(max_layer) + 1, 0);
        size_t requests = 0, unique_layers = 0;
        for (const RadiusLayerPair& key : keys) {
            const LayerIndex begin = std::max<LayerIndex>(1, 1 + m_placeable_areas_cache.getMaxCalculatedLayer(key.first));
            for (LayerIndex layer = begin; layer <= key.second; ++layer) {
                ++requests;
                if (!required[layer]) {
                    required[layer] = 1;
                    ++unique_layers;
                }
            }
        }
        // Do not retain a temporary geometry cache if no layer has multiple consumers.
        if (requests > unique_layers) {
            normalized_placeables.resize(size_t(max_layer) + 1);
            tbb::parallel_for(tbb::blocked_range<LayerIndex>(1, max_layer + 1),
                              [this, &required, &normalized_placeables, &throw_on_cancel](const tbb::blocked_range<LayerIndex>& range) {
                for (LayerIndex layer = range.begin(); layer != range.end(); ++layer) {
                    if (required[layer])
                        normalized_placeables[layer] = union_ex(getPlaceableAreas(0, layer, throw_on_cancel));
                    if (throw_on_cancel)
                        throw_on_cancel();
                }
            });
        }
    }
    const std::vector<ExPolygons>* normalized = normalized_placeables.empty() ? nullptr : &normalized_placeables;
    std::atomic<size_t> completed{0};
    if (status_progress)
        status_progress(0, keys.size(), true);
    tbb::parallel_for(tbb::blocked_range<size_t>(0, keys.size()), [&, keys](const tbb::blocked_range<size_t>& range) {
        for (size_t key_idx = range.begin(); key_idx < range.end(); ++key_idx) {
            this->calculatePlaceables(keys[key_idx].first, keys[key_idx].second, throw_on_cancel, normalized);
            const size_t done = completed.fetch_add(1, std::memory_order_relaxed) + 1;
            if (status_progress)
                status_progress(done, keys.size(), false);
        }
    });
    if (status_progress)
        status_progress(completed.load(std::memory_order_relaxed), keys.size(), true);
}

void TreeModelVolumes::calculatePlaceables(const coord_t radius, const LayerIndex max_required_layer,
                                           std::function<void()> throw_on_cancel,
                                           const std::vector<ExPolygons>* normalized_placeables)
{
    LayerIndex start_layer = 1 + m_placeable_areas_cache.getMaxCalculatedLayer(radius);
    if (start_layer > max_required_layer) {
        BOOST_LOG_TRIVIAL(debug) << "Requested calculation for value already calculated ?";
        return;
    }

    std::vector<Polygons> data(max_required_layer + 1 - start_layer, Polygons{});

    if (start_layer == 0)
        // Placeable area at layer 0 = available bed surface minus model collision.
        // Use m_bed_area (the actual bed polygon), not m_machine_border (the outside-bed collision).
        data[0] = diff(Polygons{m_bed_area}, getCollision(radius, 0, true));

    tbb::parallel_for(tbb::blocked_range<LayerIndex>(std::max(1, start_layer), max_required_layer + 1),
                      [this, &data, radius, start_layer, normalized_placeables, &throw_on_cancel](const tbb::blocked_range<LayerIndex>& range) {
                          for (LayerIndex layer_idx = range.begin(); layer_idx < range.end(); ++layer_idx) {
                              const ExPolygons layer_placeables = normalized_placeables == nullptr ?
                                  union_ex(getPlaceableAreas(0, layer_idx, throw_on_cancel)) : ExPolygons{};
                              const ExPolygons& source = normalized_placeables == nullptr ?
                                  layer_placeables : (*normalized_placeables)[layer_idx];
                              data[layer_idx - start_layer] =
                                  offset(source,
                                         // As a placeable area is calculated by (collision of the layer below) - (collision of the current
                                         // layer) and the collision is offset by xy_distance, it can happen that a small line is considered
                                         // a flat area to place something onto, even though it is mostly xy_distance that cant support it.
                                         // Making the area smaller by xy_distance fixes this.
                                         -(radius + m_current_min_xy_dist + m_current_min_xy_dist_delta), jtMiter, 1.2);
                              if (throw_on_cancel)
                                  throw_on_cancel();
                          }
                      });
#ifdef SLIC3R_TREESUPPORTS_PROGRESS
    {
        std::lock_guard<std::mutex> critical_section(*m_critical_progress);
        if (m_precalculated && m_precalculation_progress < TREE_PROGRESS_PRECALC_COLL + TREE_PROGRESS_PRECALC_AVO) {
            m_precalculation_progress += 0.2 * TREE_PROGRESS_PRECALC_AVO / (keys.size());
            Progress::messageProgress(Progress::Stage::SUPPORT, m_precalculation_progress * m_progress_multiplier + m_progress_offset,
                                      TREE_PROGRESS_TOTAL);
        }
    }
#endif
    m_placeable_areas_cache.insert(std::move(data), start_layer, radius);
}

void TreeModelVolumes::calculateWallRestrictions(const std::vector<RadiusLayerPair>& keys, std::function<void()> throw_on_cancel,
                                                 StatusProgress status_progress)
{
    // Wall restrictions are mainly important when they represent actual walls that are printed, and not "just" the configured z_distance,
    // because technically valid placement is no excuse for moving through a wall. As they exist to prevent accidentially moving though a
    // wall at high speed between layers like thie (x = wall,i = influence area,o= empty space,d = blocked area because of z distance)
    // Assume maximum movement distance is two characters and maximum safe movement distance of one character

    /* Potential issue addressed by the wall restrictions: Influence area may lag through a wall
     *  layer z+1:iiiiiiiiiiioooo
     *  layer z+0:xxxxxiiiiiiiooo
     *  layer z-1:ooooixxxxxxxxxx
     */

    // The radius for the upper collission has to be 0 as otherwise one may not enter areas that may be forbidden on layer_idx but not one
    // below (c = not an influence area even though it should ):
    /*
     *  layer z+1:xxxxxiiiiiioo
     *  layer z+0:dddddiiiiiiio
     *  layer z-1:dddocdddddddd
     */
    // Also there can not just the collision of the lower layer be used because if it were:
    /*
     *  layer z+1:dddddiiiiiiiiiio
     *  layer z+0:xxxxxddddddddddc
     *  layer z-1:dddddxxxxxxxxxxc
     */
    // Or of the upper layer be used because if it were:
    /*
     *  layer z+1:dddddiiiiiiiiiio
     *  layer z+0:xxxxcddddddddddc
     *  layer z-1:ddddcxxxxxxxxxxc
     */

    // And just offseting with maximum movement distance (and not in multiple steps) could cause:
    /*
     *  layer z:   oxiiiiiiiiioo
     *  layer z-1: ixiiiiiiiiiii
     */

    std::atomic<size_t> completed{0};
    if (status_progress)
        status_progress(0, keys.size(), true);
    tbb::parallel_for(tbb::blocked_range<size_t>(0, keys.size()), [&, keys](const tbb::blocked_range<size_t>& range) {
        for (size_t key_idx = range.begin(); key_idx < range.end(); ++key_idx) {
            const coord_t         radius             = keys[key_idx].first;
            const LayerIndex      max_required_layer = keys[key_idx].second;
            const coord_t         min_layer_bottom   = std::max(1, m_wall_restrictions_cache.getMaxCalculatedLayer(radius));
            const size_t          buffer_size        = max_required_layer + 1 - min_layer_bottom;
            std::vector<Polygons> data(buffer_size, Polygons{});
            std::vector<Polygons> data_min;
            if (m_current_min_xy_dist_delta > 0)
                data_min.assign(buffer_size, Polygons{});
            tbb::parallel_for(tbb::blocked_range<LayerIndex>(min_layer_bottom, max_required_layer + 1),
                              [this, &data, &data_min, radius, min_layer_bottom,
                               &throw_on_cancel](const tbb::blocked_range<LayerIndex>& range) {
                                  for (LayerIndex layer_idx = range.begin(); layer_idx < range.end(); ++layer_idx) {
                                      data[layer_idx - min_layer_bottom] = polygons_simplify(
                                          // radius contains m_current_min_xy_dist_delta already if required
                                          intersection(getCollision(0, layer_idx, false), getCollision(radius, layer_idx - 1, true)),
                                          m_min_resolution);
                                      if (!data_min.empty())
                                          data_min[layer_idx - min_layer_bottom] =
                                              polygons_simplify(intersection(getCollision(0, layer_idx, true),
                                                                             getCollision(radius, layer_idx - 1, true)),
                                                                m_min_resolution);
                                      if (throw_on_cancel)
                                          throw_on_cancel();
                                  }
                              });
            m_wall_restrictions_cache.insert(std::move(data), min_layer_bottom, radius);
            if (!data_min.empty())
                m_wall_restrictions_cache_min.insert(std::move(data_min), min_layer_bottom, radius);
            const size_t done = completed.fetch_add(1, std::memory_order_relaxed) + 1;
            if (status_progress)
                status_progress(done, keys.size(), false);
        }
    });
    if (status_progress)
        status_progress(completed.load(std::memory_order_relaxed), keys.size(), true);
}

coord_t TreeModelVolumes::ceilRadius(const coord_t radius) const
{
    if (radius == 0)
        return 0;

    coord_t out = m_radius_0;
    if (radius > m_radius_0) {
        // generate SUPPORT_TREE_PRE_EXPONENTIAL_STEPS of radiis before starting to exponentially increase them.
        coord_t initial_radius_delta = SUPPORT_TREE_EXPONENTIAL_THRESHOLD - m_radius_0;
        auto    ignore = [this](coord_t r) { return std::binary_search(m_ignorable_radii.begin(), m_ignorable_radii.end(), r); };
        if (initial_radius_delta > SUPPORT_TREE_COLLISION_RESOLUTION) {
            const int num_steps = round_up_divide(initial_radius_delta, SUPPORT_TREE_EXPONENTIAL_THRESHOLD);
            const int stepsize  = initial_radius_delta / num_steps;
            out += stepsize;
            for (auto step = 0; step < num_steps; ++step) {
                if (out >= radius && !ignore(out))
                    return out;
                out += stepsize;
            }
        } else
            out += SUPPORT_TREE_COLLISION_RESOLUTION;
        while (out < radius || ignore(out)) {
            assert(out * SUPPORT_TREE_EXPONENTIAL_FACTOR > out + SUPPORT_TREE_COLLISION_RESOLUTION);
            out = out * SUPPORT_TREE_EXPONENTIAL_FACTOR;
        }
    }
    return out;
}

void TreeModelVolumes::RadiusLayerPolygonCache::allocate_layers(size_t num_layers)
{
    if (num_layers > m_data.size()) {
        if (num_layers > m_data.capacity())
            m_data.reserve(next_highest_power_of_2(num_layers));
        m_data.resize(num_layers, {});
    }
}

// For debugging purposes, sorted by layer index, then by radius.
std::vector<std::pair<TreeModelVolumes::RadiusLayerPair, std::reference_wrapper<const Polygons>>>
TreeModelVolumes::RadiusLayerPolygonCache::sorted() const
{
    std::vector<std::pair<RadiusLayerPair, std::reference_wrapper<const Polygons>>> out;
    for (auto& layer : m_data) {
        auto layer_idx = LayerIndex(&layer - m_data.data());
        for (auto& radius_polygons : layer)
            out.emplace_back(std::make_pair(radius_polygons.first, layer_idx), radius_polygons.second);
    }
    assert(std::is_sorted(out.begin(), out.end(), [](auto& l, auto& r) {
        return l.first.second < r.first.second || (l.first.second == r.first.second) && l.first.first < r.first.first;
    }));
    return out;
}

void TreeModelVolumes::addSharpTail(const std::vector<std::pair<std::pair<int, int>, const ExPolygons>>& overhang_sharps)
{
    // std::vector<Polygons>& outlines        = m_layer_outlines.front().second;
    // size_t                 num_raft_layers = m_raft_layers.size();

    // for (const auto& overhang_sharp : overhang_sharps) {
    //     ExPolygons poly  = overhang_sharp.second;
    //     int  layer_idx = overhang_sharp.first.first - num_raft_layers;
    //     int   last_layer = std::max(layer_idx - 15, 10);
    //     if (last_layer < overhang_sharp.first.second)
    //         last_layer = overhang_sharp.first.second;
    //
    //     for (int idx = layer_idx - 1; idx > last_layer; idx--) {
    //         auto iter = m_layer_outlines_sharp.find(idx);
    //         if (iter != m_layer_outlines_sharp.end()) {
    //             append(iter->second, to_polygons(poly));
    //             iter->second = union_(iter->second);
    //         } else {
    //             m_layer_outlines_sharp.insert(std::pair(idx, to_polygons(poly)));
    //         }
    //     }
    // }
}

} // namespace Slic3r::TreeSupport3D
