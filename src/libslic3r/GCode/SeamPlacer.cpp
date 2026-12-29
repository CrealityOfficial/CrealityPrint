#include "SeamPlacer.hpp"
#include "ExtrusionProcessor.hpp"

#include "Polygon.hpp"
#include "PrintConfig.hpp"
#include "tbb/parallel_for.h"
#include "tbb/blocked_range.h"
#include "tbb/parallel_reduce.h"
#include <boost/log/trivial.hpp>
#include <random>
#include <algorithm>
#include <queue>

#include "libslic3r/AABBTreeLines.hpp"
#include "libslic3r/KDTreeIndirect.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/TextureMapping.hpp"

#include "libslic3r/Geometry/Curves.hpp"
#include "libslic3r/ShortEdgeCollapse.hpp"
#include "libslic3r/TriangleSetSampling.hpp"

#include "libslic3r/Utils.hpp"

#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/Diagnostics/SeamEvidence.hpp"

//#define DEBUG_FILES

#ifdef DEBUG_FILES
#include <boost/nowide/cstdio.hpp>
#include <SVG.hpp>
#endif

namespace Slic3r {

namespace SeamPlacerImpl {

template<typename T> int sgn(T val) {
  return int(T(0) < val) - int(val < T(0));
}

bool loop_roles_are_compatible(const std::optional<ExtrusionLoopRole> &first,
                               const std::optional<ExtrusionLoopRole> &second) {
  return !first.has_value() || !second.has_value() ||
         (((*first & elrHole) != 0) == ((*second & elrHole) != 0));
}

// base function: ((e^(((1)/(x^(2)+1)))-1)/(e-1))
// checkout e.g. here: https://www.geogebra.org/calculator
float gauss(float value, float mean_x_coord, float mean_value, float falloff_speed) {
  float shifted = value - mean_x_coord;
  float denominator = falloff_speed * shifted * shifted + 1.0f;
  float exponent = 1.0f / denominator;
  return mean_value * (std::exp(exponent) - 1.0f) / (std::exp(1.0f) - 1.0f);
}

float compute_angle_penalty(float ccw_angle) {
  // This function is used:
  // ((ℯ^(((1)/(x^(2)*3+1)))-1)/(ℯ-1))*1+((1)/(2+ℯ^(-x)))
  // looks scary, but it is gaussian combined with sigmoid,
  // so that concave points have much smaller penalty over convex ones
  // https://github.com/prusa3d/PrusaSlicer/tree/master/doc/seam_placement/corner_penalty_function.png
  return gauss(ccw_angle, 0.0f, 1.0f, 3.0f) +
         1.0f / (2 + std::exp(-ccw_angle));
}

/// Coordinate frame
class Frame {
public:
  Frame() {
    mX = Vec3f(1, 0, 0);
    mY = Vec3f(0, 1, 0);
    mZ = Vec3f(0, 0, 1);
  }

  Frame(const Vec3f &x, const Vec3f &y, const Vec3f &z) :
                                                          mX(x), mY(y), mZ(z) {
  }

  void set_from_z(const Vec3f &z) {
    mZ = z.normalized();
    Vec3f tmpZ = mZ;
    Vec3f tmpX = (std::abs(tmpZ.x()) > 0.99f) ? Vec3f(0, 1, 0) : Vec3f(1, 0, 0);
    mY = (tmpZ.cross(tmpX)).normalized();
    mX = mY.cross(tmpZ);
  }

  Vec3f to_world(const Vec3f &a) const {
    return a.x() * mX + a.y() * mY + a.z() * mZ;
  }

  Vec3f to_local(const Vec3f &a) const {
    return Vec3f(mX.dot(a), mY.dot(a), mZ.dot(a));
  }

  const Vec3f& binormal() const {
    return mX;
  }

  const Vec3f& tangent() const {
    return mY;
  }

  const Vec3f& normal() const {
    return mZ;
  }

private:
  Vec3f mX, mY, mZ;
};

Vec3f sample_sphere_uniform(const Vec2f &samples) {
  float term1 = 2.0f * float(PI) * samples.x();
  float term2 = 2.0f * sqrt(samples.y() - samples.y() * samples.y());
  return {cos(term1) * term2, sin(term1) * term2,
          1.0f - 2.0f * samples.y()};
}

Vec3f sample_hemisphere_uniform(const Vec2f &samples) {
  float term1 = 2.0f * float(PI) * samples.x();
  float term2 = 2.0f * sqrt(samples.y() - samples.y() * samples.y());
  return {cos(term1) * term2, sin(term1) * term2,
          abs(1.0f - 2.0f * samples.y())};
}

Vec3f sample_power_cosine_hemisphere(const Vec2f &samples, float power) {
  float term1 = 2.f * float(PI) * samples.x();
  float term2 = pow(samples.y(), 1.f / (power + 1.f));
  float term3 = sqrt(1.f - term2 * term2);

  return Vec3f(cos(term1) * term3, sin(term1) * term3, term2);
}

std::vector<float> raycast_visibility(const AABBTreeIndirect::Tree<3, float> &raycasting_tree,
                                      const indexed_triangle_set &triangles,
                                      const TriangleSetSamples &samples,
                                      size_t negative_volumes_start_index,
                                      SeamPosition seam_position = spAligned) {
  BOOST_LOG_TRIVIAL(debug)
      << "SeamPlacer: raycast visibility of " << samples.positions.size() << " samples over " << triangles.indices.size()
      << " triangles: end";

  //prepare uniform samples of a hemisphere
  float step_size = 1.0f / SeamPlacer::sqr_rays_per_sample_point;
  std::vector<Vec3f> precomputed_sample_directions(
      SeamPlacer::sqr_rays_per_sample_point * SeamPlacer::sqr_rays_per_sample_point);
  for (size_t x_idx = 0; x_idx < SeamPlacer::sqr_rays_per_sample_point; ++x_idx) {
    float sample_x = x_idx * step_size + step_size / 2.0;
    for (size_t y_idx = 0; y_idx < SeamPlacer::sqr_rays_per_sample_point; ++y_idx) {
      size_t dir_index = x_idx * SeamPlacer::sqr_rays_per_sample_point + y_idx;
      float sample_y = y_idx * step_size + step_size / 2.0;
      precomputed_sample_directions[dir_index] = sample_hemisphere_uniform( { sample_x, sample_y });
    }
  }

  bool model_contains_negative_parts = negative_volumes_start_index < triangles.indices.size();

  std::vector<float> result(samples.positions.size());
  tbb::parallel_for(tbb::blocked_range<size_t>(0, result.size()),
                    [&triangles, &precomputed_sample_directions, model_contains_negative_parts, negative_volumes_start_index,
                     &raycasting_tree, &result, &samples, seam_position](tbb::blocked_range<size_t> r) {
                      // Maintaining hits memory outside of the loop, so it does not have to be reallocated for each query.
                      std::vector<igl::Hit> hits;
                      for (size_t s_idx = r.begin(); s_idx < r.end(); ++s_idx) {
                        result[s_idx] = 1.0f;
                        constexpr float decrease_step = 1.0f
                                                        / (SeamPlacer::sqr_rays_per_sample_point * SeamPlacer::sqr_rays_per_sample_point);

                        const Vec3f &center = samples.positions[s_idx];
                        const Vec3f& normal = samples.normals[s_idx];
                        if (seam_position == spAlignedBack) {
                            const float front_adjustment = std::clamp((normal.dot(Vec3f(0.0f, -1.0f, 0.0f)) + 1.2f) * 0.5f, 0.0f, 1.0f);
                            result[s_idx] += front_adjustment;
                        }

                        // apply the local direction via Frame struct - the local_dir is with respect to +Z being forward
                        Frame f;
                        f.set_from_z(normal);

                        for (const auto &dir : precomputed_sample_directions) {
                          Vec3f final_ray_dir = (f.to_world(dir));
                          if (!model_contains_negative_parts) {
                            igl::Hit hitpoint;
                            // FIXME: This AABBTTreeIndirect query will not compile for float ray origin and
                            // direction.
                            Vec3d final_ray_dir_d = final_ray_dir.cast<double>();
                            Vec3d ray_origin_d = (center + normal * 0.01f).cast<double>(); // start above surface.
                            bool hit = AABBTreeIndirect::intersect_ray_first_hit(triangles.vertices,
                                                                                 triangles.indices, raycasting_tree, ray_origin_d, final_ray_dir_d, hitpoint);
                            if (hit && its_face_normal(triangles, hitpoint.id).dot(final_ray_dir) <= 0) {
                              result[s_idx] -= decrease_step;
                            }
                          } else { //TODO improve logic for order based boolean operations - consider order of volumes
                            bool casting_from_negative_volume = samples.triangle_indices[s_idx]
                                                                >= negative_volumes_start_index;

                            Vec3d ray_origin_d = (center + normal * 0.01f).cast<double>(); // start above surface.
                            if (casting_from_negative_volume) { // if casting from negative volume face, invert direction, change start pos
                              final_ray_dir = -1.0 * final_ray_dir;
                              ray_origin_d = (center - normal * 0.01f).cast<double>();
                            }
                            Vec3d final_ray_dir_d = final_ray_dir.cast<double>();
                            bool some_hit = AABBTreeIndirect::intersect_ray_all_hits(triangles.vertices,
                                                                                     triangles.indices, raycasting_tree,
                                                                                     ray_origin_d, final_ray_dir_d, hits);
                            if (some_hit) {
                              int counter = 0;
                              // NOTE: iterating in reverse, from the last hit for one simple reason: We know the state of the ray at that point;
                              //  It cannot be inside model, and it cannot be inside negative volume
                              for (int hit_index = int(hits.size()) - 1; hit_index >= 0; --hit_index) {
                                Vec3f face_normal = its_face_normal(triangles, hits[hit_index].id);
                                if (hits[hit_index].id >= int(negative_volumes_start_index)) { //negative volume hit
                                  counter -= sgn(face_normal.dot(final_ray_dir)); // if volume face aligns with ray dir, we are leaving negative space
                                                                                               // which in reverse hit analysis means, that we are entering negative space :) and vice versa
                                } else {
                                  counter += sgn(face_normal.dot(final_ray_dir));
                                }
                              }
                              if (counter == 0) {
                                result[s_idx] -= decrease_step;
                              }
                            }
                          }
                        }
                      }
                    });

  BOOST_LOG_TRIVIAL(debug)
      << "SeamPlacer: raycast visibility of " << samples.positions.size() << " samples over " << triangles.indices.size()
      << " triangles: end";

  return result;
}

std::vector<float> calculate_polygon_angles_at_vertices(const Polygon &polygon, const std::vector<float> &lengths,
                                                        float min_arm_length) {
  std::vector<float> result(polygon.size());

  if (polygon.size() == 1) {
    result[0] = 0.0f;
  }

  size_t idx_prev = 0;
  size_t idx_curr = 0;
  size_t idx_next = 0;

  float distance_to_prev = 0;
  float distance_to_next = 0;

  //push idx_prev far enough back as initialization
  while (distance_to_prev < min_arm_length) {
    idx_prev = Slic3r::prev_idx_modulo(idx_prev, polygon.size());
    distance_to_prev += lengths[idx_prev];
  }

  for (size_t _i = 0; _i < polygon.size(); ++_i) {
    // pull idx_prev to current as much as possible, while respecting the min_arm_length
    while (distance_to_prev - lengths[idx_prev] > min_arm_length) {
      distance_to_prev -= lengths[idx_prev];
      idx_prev = Slic3r::next_idx_modulo(idx_prev, polygon.size());
    }

    //push idx_next forward as far as needed
    while (distance_to_next < min_arm_length) {
      distance_to_next += lengths[idx_next];
      idx_next = Slic3r::next_idx_modulo(idx_next, polygon.size());
    }

    // Calculate angle between idx_prev, idx_curr, idx_next.
    const Point &p0 = polygon.points[idx_prev];
    const Point &p1 = polygon.points[idx_curr];
    const Point &p2 = polygon.points[idx_next];
    result[idx_curr] = float(angle(p1 - p0, p2 - p1));

    // increase idx_curr by one
    float curr_distance = lengths[idx_curr];
    idx_curr++;
    distance_to_prev += curr_distance;
    distance_to_next -= curr_distance;
  }

  return result;
}

struct CoordinateFunctor {
  const std::vector<Vec3f> *coordinates;
  CoordinateFunctor(const std::vector<Vec3f> *coords) :
                                                        coordinates(coords) {
  }
  CoordinateFunctor() :
                        coordinates(nullptr) {
  }

  const float& operator()(size_t idx, size_t dim) const {
    return coordinates->operator [](idx)[dim];
  }
};

// structure to store global information about the model - occlusion hits, enforcers, blockers
struct GlobalModelInfo {
  TriangleSetSamples mesh_samples;
  std::vector<float> mesh_samples_visibility;
  CoordinateFunctor mesh_samples_coordinate_functor;
  KDTreeIndirect<3, float, CoordinateFunctor> mesh_samples_tree { CoordinateFunctor { } };
  float mesh_samples_radius;

  indexed_triangle_set enforcers;
  indexed_triangle_set blockers;
  AABBTreeIndirect::Tree<3, float> enforcers_tree;
  AABBTreeIndirect::Tree<3, float> blockers_tree;

  bool is_enforced(const Vec3f &position, float radius) const {
    if (enforcers.empty()) {
      return false;
    }
    float radius_sqr = radius * radius;
    return AABBTreeIndirect::is_any_triangle_in_radius(enforcers.vertices, enforcers.indices,
                                                       enforcers_tree, position, radius_sqr);
  }

  bool is_blocked(const Vec3f &position, float radius) const {
    if (blockers.empty()) {
      return false;
    }
    float radius_sqr = radius * radius;
    return AABBTreeIndirect::is_any_triangle_in_radius(blockers.vertices, blockers.indices,
                                                       blockers_tree, position, radius_sqr);
  }

  float calculate_point_visibility(const Vec3f &position) const {
    std::vector<size_t> points = find_nearby_points(mesh_samples_tree, position, mesh_samples_radius);
    if (points.empty()) {
      return 1.0f;
    }

    auto compute_dist_to_plane = [](const Vec3f &position, const Vec3f &plane_origin, const Vec3f &plane_normal) {
      Vec3f orig_to_point = position - plane_origin;
      return std::abs(orig_to_point.dot(plane_normal));
    };

    float total_weight = 0;
    float total_visibility = 0;
    for (size_t i = 0; i < points.size(); ++i) {
      size_t sample_idx = points[i];

      Vec3f sample_point = this->mesh_samples.positions[sample_idx];
      Vec3f sample_normal = this->mesh_samples.normals[sample_idx];

      float weight = mesh_samples_radius - compute_dist_to_plane(position, sample_point, sample_normal);
      weight += (mesh_samples_radius - (position - sample_point).norm());
      total_visibility += weight * mesh_samples_visibility[sample_idx];
      total_weight += weight;
    }

    return total_visibility / total_weight;

  }

#ifdef DEBUG_FILES
  void debug_export(const indexed_triangle_set &obj_mesh) const {

    indexed_triangle_set divided_mesh = obj_mesh;
    Slic3r::CNumericLocalesSetter locales_setter;

    {
      auto filename = debug_out_path("visiblity.obj");
      FILE *fp = boost::nowide::fopen(filename.c_str(), "w");
      if (fp == nullptr) {
        BOOST_LOG_TRIVIAL(error)
            << "stl_write_obj: Couldn't open " << filename << " for writing";
        return;
      }

      for (size_t i = 0; i < divided_mesh.vertices.size(); ++i) {
        float visibility = calculate_point_visibility(divided_mesh.vertices[i]);
        Vec3f color = value_to_rgbf(0.0f, 1.0f, visibility);
        fprintf(fp, "v %f %f %f  %f %f %f\n",
                divided_mesh.vertices[i](0), divided_mesh.vertices[i](1), divided_mesh.vertices[i](2),
                color(0), color(1), color(2));
      }
      for (size_t i = 0; i < divided_mesh.indices.size(); ++i)
        fprintf(fp, "f %d %d %d\n", divided_mesh.indices[i][0] + 1, divided_mesh.indices[i][1] + 1,
                divided_mesh.indices[i][2] + 1);
      fclose(fp);
    }

    {
      auto filename = debug_out_path("visiblity_samples.obj");
      FILE *fp = boost::nowide::fopen(filename.c_str(), "w");
      if (fp == nullptr) {
        BOOST_LOG_TRIVIAL(error)
            << "stl_write_obj: Couldn't open " << filename << " for writing";
        return;
      }

      for (size_t i = 0; i < mesh_samples.positions.size(); ++i) {
        float visibility = mesh_samples_visibility[i];
        Vec3f color = value_to_rgbf(0.0f, 1.0f, visibility);
        fprintf(fp, "v %f %f %f  %f %f %f\n",
                mesh_samples.positions[i](0), mesh_samples.positions[i](1), mesh_samples.positions[i](2),
                color(0), color(1), color(2));
      }
      fclose(fp);
    }

  }
#endif
}
;

// Classic may reduce an individual small ring's width below the region flow.
// Use the external flow before overhang splitting, including all-overhang rings.
// Mixed-width/open entities retain their ordinary candidates.
std::optional<double> v2_reference_external_loop_width(const ExtrusionEntity &entity) {
  if (!entity.is_loop())
    return {};
  const ExtrusionLoop &loop = static_cast<const ExtrusionLoop &>(entity);
  std::optional<double> width = loop.external_perimeter_reference_width;
  if (width.has_value() && (!std::isfinite(*width) || *width <= 0.0))
    return {};
  for (const ExtrusionPath &path : loop.paths) {
    if (path.role() != ExtrusionRole::erExternalPerimeter)
      continue;
    if (!std::isfinite(path.width) || path.width <= 0.0)
      return {};
    const coord_t scaled_width = coord_t(scaled<double>(double(path.width)));
    if (scaled_width <= 0 ||
        (width.has_value() && coord_t(scaled<double>(*width)) != scaled_width))
      return {};
    width = double(path.width);
  }
  return width;
}
//Extract perimeter polygons of the given layer
Polygons extract_perimeter_polygons(const Layer *layer,
                                    std::vector<const LayerRegion*> &corresponding_regions_out,
                                    std::vector<std::optional<ExtrusionLoopRole>> &corresponding_loop_roles_out,
                                    std::vector<std::optional<double>> &corresponding_widths_out,
                                    std::vector<const ExtrusionEntity *> &corresponding_entities_out) {
  Polygons polygons;
  for (const LayerRegion *layer_region : layer->regions()) {
    for (const ExtrusionEntity *ex_entity : layer_region->perimeters.entities) {
      if (ex_entity->is_collection()) { //collection of inner, outer, and overhang perimeters
        for (const ExtrusionEntity *perimeter : static_cast<const ExtrusionEntityCollection*>(ex_entity)->entities) {
          ExtrusionRole role = perimeter->role();
          if (perimeter->is_loop()) {
            const ExtrusionLoop &loop = *static_cast<const ExtrusionLoop *>(perimeter);
            // A bridge role describes support, not whether this is an outer ring.
            // Keep ordinary slicing's candidate selection unchanged.
            if (layer_region->perimeter_path_modulation_v2_applied &&
                loop.external_perimeter_reference_width.has_value())
              role = ExtrusionRole::erExternalPerimeter;
            for (const ExtrusionPath &path : loop.paths) {
              if (path.role() == ExtrusionRole::erExternalPerimeter) {
                role = ExtrusionRole::erExternalPerimeter;
              }
            }
          }

          if (role == ExtrusionRole::erExternalPerimeter) {
            std::optional<ExtrusionLoopRole> loop_role;
            if (perimeter->is_loop()) {
              loop_role = static_cast<const ExtrusionLoop *>(perimeter)->loop_role();
            }
            Points p;
            perimeter->collect_points(p);
            polygons.emplace_back(std::move(p));
            corresponding_regions_out.push_back(layer_region);
            corresponding_loop_roles_out.push_back(loop_role);
            corresponding_widths_out.push_back(layer_region->perimeter_path_modulation_v2_applied ?
                v2_reference_external_loop_width(*perimeter) : std::nullopt);
            corresponding_entities_out.push_back(perimeter);
          }
        }
        if (polygons.empty()) {
          Points p;
          ex_entity->collect_points(p);
          polygons.emplace_back(std::move(p));
          corresponding_regions_out.push_back(layer_region);
          corresponding_loop_roles_out.push_back(std::nullopt);
          corresponding_widths_out.push_back(std::nullopt);
          corresponding_entities_out.push_back(ex_entity);
        }
      } else {
        std::optional<ExtrusionLoopRole> loop_role;
        if (ex_entity->is_loop()) {
          loop_role = static_cast<const ExtrusionLoop *>(ex_entity)->loop_role();
        }
        Points p;
        ex_entity->collect_points(p);
        polygons.emplace_back(std::move(p));
        corresponding_regions_out.push_back(layer_region);
        corresponding_loop_roles_out.push_back(loop_role);
        corresponding_widths_out.push_back(layer_region->perimeter_path_modulation_v2_applied ?
            v2_reference_external_loop_width(*ex_entity) : std::nullopt);
        corresponding_entities_out.push_back(ex_entity);
      }
    }
  }

  if (polygons.empty()) { // If there are no perimeter polygons for whatever reason (disabled perimeters .. ) insert dummy point
    // it is easier than checking everywhere if the layer is not emtpy, no seam will be placed to this layer anyway
    polygons.emplace_back(Points{ { 0, 0 } });
    corresponding_regions_out.push_back(nullptr);
    corresponding_loop_roles_out.push_back(std::nullopt);
    corresponding_widths_out.push_back(std::nullopt);
    corresponding_entities_out.push_back(nullptr);
  }

  return polygons;
}


// Plan aligned seams on the original same-flow centerline so texture-dependent
// corners do not change candidate quality between component layers. Actual
// extrusion geometry is retained; ambiguous topology keeps its own candidates.
struct V2ReferenceLayerPlan {
  Polygons candidates;
  ExPolygons material;
  std::vector<std::optional<V2ReferenceRing>> rings;
  bool ready() const { return !candidates.empty(); }
};

bool v2_reference_original_material(const Layer *layer, ExPolygons &material) {
  ExPolygons sources;
  size_t source_regions = 0;
  for (const LayerRegion *region : layer->regions()) {
    if (region == nullptr)
      continue;
    const ExPolygons &source = region->unmodulated_raw_slices;
    if (!source.empty()) {
      append(sources, source);
      ++source_regions;
    } else if (!region->slices.empty()) {
      // Never silently use a V2-modulated region as an original source.
      if (region->perimeter_path_modulation_v2_applied)
        return false;
      append(sources, to_expolygons(region->slices.surfaces));
      ++source_regions;
    }
  }
  if (sources.empty())
    return false;
  // Match Layer::make_slices(): only a multi-region layer adds its safety offset.
  material = source_regions == 1 ? std::move(sources) : union_safety_offset_ex(sources);
  return !material.empty() && std::all_of(material.begin(), material.end(), [](const ExPolygon &polygon) {
    return polygon.is_valid() && std::isfinite(polygon.area()) && polygon.area() > 0.0;
  });
}

// Bound pairwise correspondence work; unusually dense/complex groups keep
// their actual candidates rather than spending unbounded time in clipping.
constexpr size_t v2_max_correspondence_pairs = 250000;
constexpr size_t v2_max_reference_rings = 500;
constexpr size_t v2_fallback_track_id = std::numeric_limits<size_t>::max();

bool v2_reference_pair_budget(size_t first_count, size_t second_count) {
  return first_count == 0 || second_count <= v2_max_correspondence_pairs / first_count;
}

bool v2_reference_overlap_matches(const Polygon &first, const Polygon &second) {
  if (!first.is_valid() || !second.is_valid() || !get_extents(first).overlap(get_extents(second)))
    return false;
  Polygon actual = first;
  Polygon reference = second;
  remove_same_neighbor(actual);
  remove_same_neighbor(reference);
  if (!actual.is_valid() || !reference.is_valid())
    return false;
  actual.make_counter_clockwise();
  reference.make_counter_clockwise();
  const double actual_area = actual.area();
  const double reference_area = reference.area();
  if (!std::isfinite(actual_area) || !std::isfinite(reference_area) ||
      actual_area <= 0.0 || reference_area <= 0.0)
    return false;
  double common_area = 0.0;
  for (const ExPolygon &overlap : intersection_ex(Polygons{actual}, Polygons{reference}))
    common_area += overlap.area();
  return std::isfinite(common_area) && common_area >= 0.95 * std::min(actual_area, reference_area);
}

bool v2_reference_material_overlap_matches(const ExPolygon &first, const ExPolygon &second) {
  if (!first.is_valid() || !second.is_valid() ||
      !get_extents(first.contour).overlap(get_extents(second.contour)))
    return false;
  const double first_area = first.area();
  const double second_area = second.area();
  if (!std::isfinite(first_area) || !std::isfinite(second_area) || first_area <= 0.0 || second_area <= 0.0)
    return false;
  double common_area = 0.0;
  for (const ExPolygon &overlap : intersection_ex(ExPolygons{first}, ExPolygons{second}))
    common_area += overlap.area();
  return std::isfinite(common_area) && common_area >= 0.95 * std::min(first_area, second_area);
}

bool v2_reference_has_painted_seam(const PrintObject *po) {
  const ModelObject *object = po->model_object();
  return object != nullptr && std::any_of(object->volumes.begin(), object->volumes.end(), [](const ModelVolume *volume) {
    return volume != nullptr && volume->is_model_part() && volume->is_seam_painted();
  });
}

V2ReferenceLayerPlan v2_reference_layer_plan(
    const PrintObject *po, const Layer *layer, const Polygons &actual,
    const std::vector<const LayerRegion *> &regions,
    const std::vector<std::optional<ExtrusionLoopRole>> &roles,
    const std::vector<std::optional<double>> &widths) {
  V2ReferenceLayerPlan plan;
  const SeamPosition strategy = po->config().seam_position.value;
  if ((strategy != spAligned && strategy != spAlignedBack) ||
      po->config().wall_generator.value != PerimeterGeneratorType::Classic ||
      po->print()->config().spiral_mode.value || po->is_fuzzy_skin_painted() ||
      v2_reference_has_painted_seam(po) || actual.empty() ||
      actual.size() > v2_max_reference_rings || actual.size() != regions.size() ||
      actual.size() != roles.size() || actual.size() != widths.size())
    return plan;
  if (std::none_of(layer->regions().begin(), layer->regions().end(), [](const LayerRegion *region) {
        return region != nullptr && region->perimeter_path_modulation_v2_applied;
      }))
    return plan;

  if (po != nullptr && po->print()->canceled())
    throw CanceledException();
  if (!v2_reference_original_material(layer, plan.material))
    return {};
  if (layer->lower_layer != nullptr) {
    ExPolygons previous_material;
    if (!v2_reference_original_material(layer->lower_layer, previous_material))
      return {};
  }

  plan.candidates = actual;
  plan.rings.resize(actual.size());
  std::vector<const LayerRegion *> processed;
  size_t planned_rings = 0;
  for (const LayerRegion *first_region : layer->regions()) {
    if (first_region == nullptr ||
        std::find(processed.begin(), processed.end(), first_region) != processed.end())
      continue;
    if (po != nullptr && po->print()->canceled())
      throw CanceledException();
    const PrintRegionConfig &first_config = first_region->region().config();
    const TextureMappingZone *zone = first_config.wall_filament.value > 0 ?
        po->print()->texture_mapping_manager().zone_from_runtime_id(unsigned(first_config.wall_filament.value)) : nullptr;
    if (zone == nullptr || zone->sidewall_options.modulation_mode != TextureMappingModulationMode::PerimeterPathV2)
      continue;

    // Mirror the compatible perimeter group rather than merging unrelated
    // owners merely because their polygons happen to overlap.
    std::vector<const LayerRegion *> group;
    for (const LayerRegion *region : layer->regions()) {
      if (region == nullptr || (region->slices.empty() && region->unmodulated_raw_slices.empty()))
        continue;
      const PrintRegionConfig &config = region->region().config();
      const TextureMappingZone *other_zone = config.wall_filament.value > 0 ?
          po->print()->texture_mapping_manager().zone_from_runtime_id(unsigned(config.wall_filament.value)) : nullptr;
      if (other_zone == zone && const_cast<Layer *>(layer)->is_perimeter_compatible(first_region->region(), region->region()))
        group.push_back(region);
    }
    append(processed, group);
    if (group.empty())
      continue;
    bool compatible = true;
    ExPolygons source_material;
    for (const LayerRegion *region : group) {
      const PrintRegionConfig &config = region->region().config();
      if (config.wall_loops.value <= 0 || !region->perimeter_path_modulation_v2_applied ||
          region->unmodulated_raw_slices.empty() || config.detect_thin_wall.value ||
          config.fuzzy_skin.value != FuzzySkinType::None || config.seam_slope_type.value != SeamScarfType::None)
        compatible = false;
      append(source_material, region->unmodulated_raw_slices);
    }
    if (!compatible)
      continue;
    // The raw material island is a flow-independent owner. Individual Classic
    // rings may use different reduced widths, but must retain this ownership.
    if (group.size() > 1)
      source_material = offset_ex(source_material, float(ClipperSafetyOffset));
    std::vector<size_t> contours;
    std::vector<size_t> holes;
    for (size_t index = 0; index < actual.size(); ++index) {
      if (regions[index] == nullptr || !roles[index].has_value() || actual[index].size() < 3 ||
          std::find(group.begin(), group.end(), regions[index]) == group.end())
        continue;
      (((*roles[index] & elrHole) != 0) ? holes : contours).push_back(index);
    }
    size_t reference_ring_count = source_material.size();
    for (const ExPolygon &source : source_material)
      reference_ring_count += source.holes.size();
    if (contours.size() + holes.size() > v2_max_reference_rings - planned_rings ||
        !v2_reference_pair_budget(contours.size() + holes.size(), reference_ring_count) ||
        !v2_reference_pair_budget(contours.size(), holes.size()))
      continue;
    planned_rings += contours.size() + holes.size();

    struct FlowReferences {
      coord_t scaled_width;
      std::vector<std::optional<ExPolygons>> parents;
    };
    std::vector<FlowReferences> flow_references;
    auto reference_for = [&source_material, &flow_references](double width, size_t parent) -> const ExPolygon * {
      const coord_t scaled_width = coord_t(scaled<double>(width));
      auto found = std::find_if(flow_references.begin(), flow_references.end(), [scaled_width](const FlowReferences &flow) {
        return flow.scaled_width == scaled_width;
      });
      if (found == flow_references.end()) {
        flow_references.push_back({scaled_width, std::vector<std::optional<ExPolygons>>(source_material.size())});
        found = std::prev(flow_references.end());
      }
      if (!found->parents[parent].has_value())
        found->parents[parent] = offset_ex(ExPolygons{source_material[parent]}, -0.5f * float(scaled_width));
      const ExPolygons &offsets = *found->parents[parent];
      // A flow-specific eroded island that split or vanished has no unique
      // correspondence. It does not disable the other original islands.
      return offsets.size() == 1 && offsets.front().is_valid() ? &offsets.front() : nullptr;
    };
    std::vector<std::shared_ptr<const ExPolygon>> reference_parents(source_material.size());
    auto reference_parent = [&source_material, &reference_parents](size_t index) {
      if (reference_parents[index] == nullptr)
        reference_parents[index] = std::make_shared<const ExPolygon>(source_material[index]);
      return reference_parents[index];
    };
    // Reconstruct actual parent material including holes. Filled contour-only
    // overlap would confuse a small island inside a larger island's hole with
    // the surrounding frame, even though those materials are disjoint.
    ExPolygons actual_material;
    for (const size_t index : contours) {
      Polygon contour = actual[index];
      remove_same_neighbor(contour);
      contour.make_counter_clockwise();
      actual_material.emplace_back(std::move(contour));
    }
    std::vector<bool> actual_parent_valid(contours.size(), true);
    std::vector<std::optional<size_t>> actual_hole_parents(holes.size());
    for (size_t h = 0; h < holes.size(); ++h) {
      if ((h % 64) == 0 && po != nullptr && po->print()->canceled())
        throw CanceledException();
      const Polygon &hole = actual[holes[h]];
      double parent_area = std::numeric_limits<double>::max();
      for (size_t c = 0; c < actual_material.size(); ++c) {
        const Polygon &contour = actual_material[c].contour;
        const double area = contour.area();
        if (area < parent_area && std::all_of(hole.points.begin(), hole.points.end(),
                                             [&contour](const Point &point) { return contour.contains(point); })) {
          actual_hole_parents[h] = c;
          parent_area = area;
        }
      }
      if (!actual_hole_parents[h].has_value()) {
        // An unowned/crossing hole cannot be silently omitted from material:
        // only the potentially affected parent contours lose correspondence.
        for (size_t c = 0; c < actual_material.size(); ++c)
          if (get_extents(actual_material[c].contour).overlap(get_extents(hole)))
            actual_parent_valid[c] = false;
      } else {
        Polygon normalized_hole = hole;
        remove_same_neighbor(normalized_hole);
        normalized_hole.make_clockwise();
        actual_material[*actual_hole_parents[h]].holes.push_back(std::move(normalized_hole));
      }
    }
    // A parent is accepted only when the real contour and the same-flow
    // source centerline are a unique pair in both directions.
    std::vector<std::vector<size_t>> contour_links(contours.size());
    std::vector<size_t> reference_users(source_material.size(), 0);
    for (size_t c = 0; c < contours.size(); ++c) {
      if ((c % 64) == 0 && po->print()->canceled())
        throw CanceledException();
      const size_t index = contours[c];
      if (!actual_parent_valid[c] || !widths[index].has_value())
        continue;
      for (size_t r = 0; r < source_material.size(); ++r) {
        if (!get_extents(actual[index]).overlap(get_extents(source_material[r].contour)))
          continue;
        const ExPolygon *reference = reference_for(*widths[index], r);
        if (reference != nullptr && v2_reference_overlap_matches(actual[index], reference->contour) &&
            v2_reference_material_overlap_matches(actual_material[c], source_material[r])) {
          contour_links[c].push_back(r);
          ++reference_users[r];
        }
      }
    }
    std::vector<std::optional<size_t>> parents(contours.size());
    for (size_t c = 0; c < contours.size(); ++c) {
      if (contour_links[c].size() != 1 || reference_users[contour_links[c].front()] != 1)
        continue;
      const size_t r = contour_links[c].front();
      const size_t index = contours[c];
      const ExPolygon *reference = reference_for(*widths[index], r);
      parents[c] = r;
      plan.candidates[index] = reference->contour;
      plan.rings[index] = V2ReferenceRing{&regions[index]->region(), actual[index],
                                        reference->contour, reference_parent(r)};
    }

    size_t largest_source_holes = 0;
    for (const ExPolygon &source : source_material)
      largest_source_holes = std::max(largest_source_holes, source.holes.size());
    // Hole ownership compares actual, same-flow and raw rings. Bound that
    // third correspondence dimension before publishing any hole references.
    if (!v2_reference_pair_budget(holes.size(), largest_source_holes * largest_source_holes))
      continue;
    struct HoleLink { size_t parent; size_t source_hole; size_t reference_hole; };
    std::vector<std::vector<HoleLink>> hole_links(holes.size());
    std::vector<std::vector<size_t>> hole_users(source_material.size());
    for (size_t r = 0; r < source_material.size(); ++r)
      hole_users[r].resize(source_material[r].holes.size(), 0);
    for (size_t h = 0; h < holes.size(); ++h) {
      if ((h % 64) == 0 && po->print()->canceled())
        throw CanceledException();
      const size_t index = holes[h];
      if (!actual_hole_parents[h].has_value() || !widths[index].has_value())
        continue;
      const size_t parent = *actual_hole_parents[h];
      if (!parents[parent].has_value())
        continue;
      const size_t r = *parents[parent];
      const ExPolygon *reference = reference_for(*widths[index], r);
      if (reference == nullptr)
        continue;
      for (size_t rh = 0; rh < reference->holes.size(); ++rh) {
        if (!v2_reference_overlap_matches(actual[index], reference->holes[rh]))
          continue;
        // A merged/expanded hole may overlap several raw source holes. Do not
        // assign it arbitrarily, even when one nearest vertex looks suitable.
        std::vector<size_t> source_holes;
        for (size_t sh = 0; sh < source_material[r].holes.size(); ++sh)
          if (v2_reference_overlap_matches(reference->holes[rh], source_material[r].holes[sh]))
            source_holes.push_back(sh);
        if (source_holes.size() != 1 ||
            !v2_reference_overlap_matches(actual[index], source_material[r].holes[source_holes.front()]))
          continue;
        hole_links[h].push_back({r, source_holes.front(), rh});
        ++hole_users[r][source_holes.front()];
      }
    }
    for (size_t h = 0; h < holes.size(); ++h) {
      if (hole_links[h].size() != 1)
        continue;
      const HoleLink link = hole_links[h].front();
      if (hole_users[link.parent][link.source_hole] != 1)
        continue;
      const size_t index = holes[h];
      const ExPolygon *reference = reference_for(*widths[index], link.parent);
      plan.candidates[index] = reference->holes[link.reference_hole];
      plan.rings[index] = V2ReferenceRing{&regions[index]->region(), actual[index],
                                        reference->holes[link.reference_hole], reference_parent(link.parent)};
    }
  }
  if (std::none_of(plan.rings.begin(), plan.rings.end(), [](const auto &ring) { return ring.has_value(); }))
    return {};
  return plan;
}

// Reference identities are propagated only through a unique material-island
// correspondence and a unique same-role ring correspondence in adjacent layers.
// In particular, an actual split or merge starts new strings rather than linking
// one child arbitrarily to the preceding parent.
void v2_reference_assign_tracks(const PrintObject *po, std::vector<PrintObjectSeamData::LayerSeams> &layers) {
  size_t next_track = 0;
  std::vector<Perimeter *> previous;
  ExPolygons previous_material;
  bool previous_material_valid = false;
  for (size_t layer_index = 0; layer_index < layers.size(); ++layer_index) {
    auto &layer = layers[layer_index];
    if (po != nullptr && po->print()->canceled())
      throw CanceledException();
    std::vector<Perimeter *> current;
    for (Perimeter &perimeter : layer.perimeters) {
      if (perimeter.v2_reference.has_value())
        current.push_back(&perimeter);
      else if (perimeter.v2_track_id == v2_fallback_track_id)
        perimeter.v2_track_id = next_track++;
    }

    if (current.empty()) {
      previous.clear();
      previous_material.clear();
      previous_material_valid = false;
      continue;
    }
    ExPolygons current_material;
    const bool current_material_valid = v2_reference_original_material(po->get_layer(layer_index), current_material);
    if (!v2_reference_pair_budget(previous.size(), current.size()) ||
        !v2_reference_pair_budget(current.size(), current.size()) ||
        !v2_reference_pair_budget(previous.size(), previous.size())) {
      for (Perimeter *perimeter : current)
        perimeter->v2_track_id = next_track++;
      previous = std::move(current);
      previous_material = std::move(current_material);
      previous_material_valid = current_material_valid;
      continue;
    }

    using Parent = std::pair<const PrintRegion *, const ExPolygon *>;
    std::vector<Parent> previous_parents;
    std::vector<Parent> current_parents;
    auto parent_indices = [](const std::vector<Perimeter *> &perimeters, std::vector<Parent> &parents) {
      std::vector<size_t> indices;
      for (const Perimeter *perimeter : perimeters) {
        const V2ReferenceRing &ring = *perimeter->v2_reference;
        auto found = std::find_if(parents.begin(), parents.end(), [&ring](const Parent &parent) {
          return parent.first == ring.region && (parent.second == ring.parent.get() || *parent.second == *ring.parent);
        });
        if (found == parents.end()) {
          indices.push_back(parents.size());
          parents.emplace_back(ring.region, ring.parent.get());
        } else {
          indices.push_back(size_t(found - parents.begin()));
        }
      }
      return indices;
    };
    const std::vector<size_t> previous_parent_indices = parent_indices(previous, previous_parents);
    const std::vector<size_t> current_parent_indices = parent_indices(current, current_parents);
    auto uniquely_overlaps_material = [po](const std::vector<Parent> &parents, const ExPolygons &material,
                                          bool material_valid) {
      std::vector<bool> unique(parents.size(), false);
      if (!material_valid || !v2_reference_pair_budget(parents.size(), material.size()))
        return unique;
      for (size_t p = 0; p < parents.size(); ++p) {
        if ((p % 64) == 0 && po->print()->canceled())
          throw CanceledException();
        size_t matches = 0;
        for (const ExPolygon &source : material) {
          if (v2_reference_overlap_matches(parents[p].second->contour, source.contour) &&
              v2_reference_material_overlap_matches(*parents[p].second, source) && ++matches > 1)
            break;
        }
        unique[p] = matches == 1;
      }
      return unique;
    };
    const std::vector<bool> current_parent_unique = uniquely_overlaps_material(
        current_parents, previous_material, previous_material_valid);
    const std::vector<bool> previous_parent_unique = uniquely_overlaps_material(
        previous_parents, current_material, current_material_valid);
    std::vector<std::vector<size_t>> parent_links(current_parents.size());
    std::vector<size_t> parent_users(previous_parents.size(), 0);
    for (size_t c = 0; c < current_parents.size(); ++c) {
      if ((c % 64) == 0 && po != nullptr && po->print()->canceled())
        throw CanceledException();
      for (size_t p = 0; p < previous_parents.size(); ++p)
        if (current_parent_unique[c] && previous_parent_unique[p] &&
            current_parents[c].first == previous_parents[p].first &&
            v2_reference_overlap_matches(current_parents[c].second->contour, previous_parents[p].second->contour) &&
            v2_reference_material_overlap_matches(*current_parents[c].second, *previous_parents[p].second)) {
          parent_links[c].push_back(p);
          ++parent_users[p];
        }
    }

    // A persistent hole may belong to a unique child when its outer material
    // island splits. Track that raw hole independently of the outer contour,
    // while still requiring overlapping material ancestry and a unique match
    // among *all* source holes, including holes without printable references.
    auto raw_holes = [](const std::vector<Perimeter *> &perimeters) {
      std::vector<const Polygon *> holes(perimeters.size(), nullptr);
      for (size_t p = 0; p < perimeters.size(); ++p) {
        if (!perimeters[p]->loop_role.has_value() || ((*perimeters[p]->loop_role & elrHole) == 0))
          continue;
        const V2ReferenceRing &ring = *perimeters[p]->v2_reference;
        size_t matches = 0;
        for (const Polygon &hole : ring.parent->holes)
          if (v2_reference_overlap_matches(ring.reference, hole)) {
            holes[p] = &hole;
            ++matches;
          }
        if (matches != 1)
          holes[p] = nullptr;
      }
      return holes;
    };
    const std::vector<const Polygon *> current_holes = raw_holes(current);
    const std::vector<const Polygon *> previous_holes = raw_holes(previous);
    auto uniquely_overlaps_holes = [po](const std::vector<Perimeter *> &perimeters,
                                       const std::vector<const Polygon *> &holes,
                                       const ExPolygons &material, bool material_valid) {
      std::vector<bool> unique(perimeters.size(), false);
      size_t source_holes = 0;
      for (const ExPolygon &source : material)
        source_holes += source.holes.size();
      if (!material_valid || !v2_reference_pair_budget(perimeters.size(), source_holes) ||
          !v2_reference_pair_budget(perimeters.size(), material.size()))
        return unique;
      for (size_t p = 0; p < perimeters.size(); ++p) {
        if ((p % 64) == 0 && po->print()->canceled())
          throw CanceledException();
        if (holes[p] == nullptr)
          continue;
        size_t matches = 0;
        for (const ExPolygon &source : material) {
          if (!v2_reference_material_overlap_matches(*perimeters[p]->v2_reference->parent, source))
            continue;
          for (const Polygon &hole : source.holes)
            if (v2_reference_overlap_matches(*holes[p], hole))
              ++matches;
          if (matches > 1)
            break;
        }
        unique[p] = matches == 1;
      }
      return unique;
    };
    const std::vector<bool> current_hole_unique = uniquely_overlaps_holes(
        current, current_holes, previous_material, previous_material_valid);
    const std::vector<bool> previous_hole_unique = uniquely_overlaps_holes(
        previous, previous_holes, current_material, current_material_valid);
    std::vector<std::vector<size_t>> links(current.size());
    std::vector<size_t> users(previous.size(), 0);
    for (size_t c = 0; c < current.size(); ++c) {
      const auto &parents = parent_links[current_parent_indices[c]];
      const bool is_hole = current[c]->loop_role.has_value() && ((*current[c]->loop_role & elrHole) != 0);
      if (!is_hole && (parents.size() != 1 || parent_users[parents.front()] != 1))
        continue;
      for (size_t p = 0; p < previous.size(); ++p) {
        if (!loop_roles_are_compatible(current[c]->loop_role, previous[p]->loop_role))
          continue;
        bool matches;
        if (is_hole) {
          matches = current_hole_unique[c] && previous_hole_unique[p] &&
              current[c]->v2_reference->region == previous[p]->v2_reference->region &&
              v2_reference_material_overlap_matches(*current[c]->v2_reference->parent, *previous[p]->v2_reference->parent) &&
              v2_reference_overlap_matches(*current_holes[c], *previous_holes[p]);
        } else {
          matches = previous_parent_indices[p] == parents.front() &&
              v2_reference_overlap_matches(current[c]->v2_reference->reference, previous[p]->v2_reference->reference);
        }
        if (matches) {
          links[c].push_back(p);
          ++users[p];
        }
      }
    }
    for (size_t c = 0; c < current.size(); ++c) {
      if (links[c].size() == 1 && users[links[c].front()] == 1)
        current[c]->v2_track_id = previous[links[c].front()]->v2_track_id;
      else
        current[c]->v2_track_id = next_track++;
    }
    previous = std::move(current);
    previous_material = std::move(current_material);
    previous_material_valid = current_material_valid;
  }
}

// Detached walls preserve each native path's actual dimensions at their band top.
const ExtrusionPath *first_perimeter_path(const ExtrusionEntity *entity) {
  if (entity == nullptr)
    return nullptr;
  if (const auto *path = dynamic_cast<const ExtrusionPath *>(entity))
    return path;
  if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(entity))
    return loop->paths.empty() ? nullptr : &loop->paths.front();
  if (const auto *multi = dynamic_cast<const ExtrusionMultiPath *>(entity))
    return multi->paths.empty() ? nullptr : &multi->paths.front();
  if (const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(entity))
    for (const ExtrusionEntity *child : collection->entities)
      if (const ExtrusionPath *path = first_perimeter_path(child))
        return path;
  return nullptr;
}

// Insert SeamCandidates created from perimeter polygons in to the result vector.
// Compute its type (Enfrocer,Blocker), angle, and position
//each SeamCandidate also contains pointer to shared Perimeter structure representing the polygon
// if Custom Seam modifiers are present, oversamples the polygon if necessary to better fit user intentions
void process_perimeter_polygon(const Polygon &orig_polygon, float z_coord, const LayerRegion *region,
                               std::optional<ExtrusionLoopRole> loop_role,
                               const ExtrusionPath *actual_path,
                               const GlobalModelInfo &global_model_info,
                               PrintObjectSeamData::LayerSeams &result) {
  if (orig_polygon.size() == 0) {
    return;
  }
  Polygon polygon = orig_polygon;
  bool was_clockwise = polygon.make_counter_clockwise();
  float angle_arm_len = actual_path != nullptr ? actual_path->width :
      region != nullptr ? region->flow(FlowRole::frExternalPerimeter).nozzle_diameter() : 0.5f;

  std::vector<float> lengths { };
  for (size_t point_idx = 0; point_idx < polygon.size() - 1; ++point_idx) {
    lengths.push_back((unscale(polygon[point_idx]) - unscale(polygon[point_idx + 1])).norm());
  }
  lengths.push_back(std::max((unscale(polygon[0]) - unscale(polygon[polygon.size() - 1])).norm(), 0.1));
  std::vector<float> polygon_angles = calculate_polygon_angles_at_vertices(polygon, lengths,
                                                                           angle_arm_len);

  result.perimeters.push_back( { });
  Perimeter &perimeter = result.perimeters.back();

  std::queue<Vec3f> orig_polygon_points { };
  for (size_t index = 0; index < polygon.size(); ++index) {
    Vec2f unscaled_p = unscale(polygon[index]).cast<float>();
    orig_polygon_points.emplace(unscaled_p.x(), unscaled_p.y(), z_coord);
  }
  Vec3f first = orig_polygon_points.front();
  std::queue<Vec3f> oversampled_points { };
  size_t orig_angle_index = 0;
  perimeter.start_index = result.points.size();
  perimeter.flow_width = actual_path != nullptr ? actual_path->width :
      region != nullptr ? region->flow(FlowRole::frExternalPerimeter).width() : 0.0f;
  perimeter.actual_height = actual_path != nullptr ? actual_path->height : 0.0f;
  perimeter.loop_role = loop_role;
  bool some_point_enforced = false;
  while (!orig_polygon_points.empty() || !oversampled_points.empty()) {
    EnforcedBlockedSeamPoint type = EnforcedBlockedSeamPoint::Neutral;
    Vec3f position;
    float local_ccw_angle = 0;
    bool orig_point = false;
    if (!oversampled_points.empty()) {
      position = oversampled_points.front();
      oversampled_points.pop();
    } else {
      position = orig_polygon_points.front();
      orig_polygon_points.pop();
      local_ccw_angle = was_clockwise ? -polygon_angles[orig_angle_index] : polygon_angles[orig_angle_index];
      orig_angle_index++;
      orig_point = true;
    }

    if (global_model_info.is_enforced(position, perimeter.flow_width)) {
      type = EnforcedBlockedSeamPoint::Enforced;
    }

    if (global_model_info.is_blocked(position, perimeter.flow_width)) {
      type = EnforcedBlockedSeamPoint::Blocked;
    }
    some_point_enforced = some_point_enforced || type == EnforcedBlockedSeamPoint::Enforced;

    if (orig_point) {
      Vec3f pos_of_next = orig_polygon_points.empty() ? first : orig_polygon_points.front();
      float distance_to_next = (position - pos_of_next).norm();
      if (global_model_info.is_enforced(position, distance_to_next)) 
      {
        Vec3f vec_to_next = (pos_of_next - position).normalized();
        float step_size = SeamPlacer::enforcer_oversampling_distance;
        float step = step_size;
        while (step < distance_to_next) {
          oversampled_points.push(position + vec_to_next * step);
          step += step_size;
        }
      }
    }

    result.points.emplace_back(position, perimeter, local_ccw_angle, type);
  }

  perimeter.end_index = result.points.size();

  if (some_point_enforced) {
    // We will patches of enforced points (patch: continuous section of enforced points), choose
    // the longest patch, and select the middle point or sharp point (depending on the angle)
    // this point will have high priority on this perimeter
    size_t perimeter_size = perimeter.end_index - perimeter.start_index;
    const auto next_index = [&](size_t idx) {
      return perimeter.start_index + Slic3r::next_idx_modulo(idx - perimeter.start_index, perimeter_size);
    };

    std::vector<size_t> patches_starts_ends;
    for (size_t i = perimeter.start_index; i < perimeter.end_index; ++i) {
      if (result.points[i].type != EnforcedBlockedSeamPoint::Enforced &&
          result.points[next_index(i)].type == EnforcedBlockedSeamPoint::Enforced) {
        patches_starts_ends.push_back(next_index(i));
      }
      if (result.points[i].type == EnforcedBlockedSeamPoint::Enforced &&
          result.points[next_index(i)].type != EnforcedBlockedSeamPoint::Enforced) {
        patches_starts_ends.push_back(next_index(i));
      }
    }
    //if patches_starts_ends are empty, it means that the whole perimeter is enforced.. don't do anything in that case
    if (!patches_starts_ends.empty()) {
      //if the first point in the patches is not enforced, it marks a patch end. in that case, put it to the end and start on next
      // to simplify the processing
      assert(patches_starts_ends.size() % 2 == 0);
      bool start_on_second = false;
      if (result.points[patches_starts_ends[0]].type != EnforcedBlockedSeamPoint::Enforced) {
        start_on_second = true;
        patches_starts_ends.push_back(patches_starts_ends[0]);
      }
      //now pick the longest patch
      std::pair<size_t, size_t> longest_patch { 0, 0 };
      auto patch_len = [perimeter_size](const std::pair<size_t, size_t> &start_end) {
        if (start_end.second < start_end.first) {
          return start_end.first + (perimeter_size - start_end.second);
        } else {
          return start_end.second - start_end.first;
        }
      };
      for (size_t patch_idx = start_on_second ? 1 : 0; patch_idx < patches_starts_ends.size(); patch_idx += 2) {
        std::pair<size_t, size_t> current_patch { patches_starts_ends[patch_idx], patches_starts_ends[patch_idx
                                                                                                    + 1] };
        if (patch_len(longest_patch) < patch_len(current_patch)) {
          longest_patch = current_patch;
        }
      }
      std::vector<size_t> viable_points_indices;
      std::vector<size_t> large_angle_points_indices;
      for (size_t point_idx = longest_patch.first; point_idx != longest_patch.second;
           point_idx = next_index(point_idx)) {
        viable_points_indices.push_back(point_idx);
        if (std::abs(result.points[point_idx].local_ccw_angle)
            > SeamPlacer::sharp_angle_snapping_threshold) {
          large_angle_points_indices.push_back(point_idx);
        }
      }
      assert(viable_points_indices.size() > 0);
      if (large_angle_points_indices.empty()) {
        size_t central_idx = viable_points_indices[viable_points_indices.size() / 2];
        result.points[central_idx].central_enforcer = true;
      } else {
        size_t central_idx = large_angle_points_indices.size() / 2;
        result.points[large_angle_points_indices[central_idx]].central_enforcer = true;
      }
    }
  }

}

// Get index of previous and next perimeter point of the layer. Because SeamCandidates of all polygons of the given layer
// are sequentially stored in the vector, each perimeter contains info about start and end index. These vales are used to
// deduce index of previous and next neigbour in the corresponding perimeter.
std::pair<size_t, size_t> find_previous_and_next_perimeter_point(const std::vector<SeamCandidate> &perimeter_points,
                                                                 size_t point_index) {
  const SeamCandidate &current = perimeter_points[point_index];
  int prev = point_index - 1; //for majority of points, it is true that neighbours lie behind and in front of them in the vector
  int next = point_index + 1;

  if (point_index == current.perimeter.start_index) {
    // if point_index is equal to start, it means that the previous neighbour is at the end
    prev = current.perimeter.end_index;
  }

  if (point_index == current.perimeter.end_index - 1) {
    // if point_index is equal to end, than next neighbour is at the start
    next = current.perimeter.start_index;
  }

  assert(prev >= 0);
  assert(next >= 0);
  return {size_t(prev),size_t(next)};
}

// Computes all global model info - transforms object, performs raycasting
void compute_global_occlusion(GlobalModelInfo &result, const PrintObject *po,
                              std::function<void(void)> throw_if_canceled,
                              SeamPosition seam_position = spAligned) {
  BOOST_LOG_TRIVIAL(debug)
      << "SeamPlacer: gather occlusion meshes: start";
  auto obj_transform = po->trafo_centered();
  indexed_triangle_set triangle_set;
  indexed_triangle_set negative_volumes_set;
  //add all parts
  for (const ModelVolume *model_volume : po->model_object()->volumes) {
    if (model_volume->type() == ModelVolumeType::MODEL_PART
        || model_volume->type() == ModelVolumeType::NEGATIVE_VOLUME) {
      auto model_transformation = model_volume->get_matrix();
      indexed_triangle_set model_its = model_volume->mesh().its;
      its_transform(model_its, model_transformation);
      if (model_volume->type() == ModelVolumeType::MODEL_PART) {
        its_merge(triangle_set, model_its);
      } else {
        its_merge(negative_volumes_set, model_its);
      }
    }
  }
  throw_if_canceled();

  BOOST_LOG_TRIVIAL(debug)
      << "SeamPlacer: gather occlusion meshes: end";

  BOOST_LOG_TRIVIAL(debug)
      << "SeamPlacer: decimate: start";
  its_short_edge_collpase(triangle_set, SeamPlacer::fast_decimation_triangle_count_target);
  its_short_edge_collpase(negative_volumes_set, SeamPlacer::fast_decimation_triangle_count_target);

  size_t negative_volumes_start_index = triangle_set.indices.size();
  its_merge(triangle_set, negative_volumes_set);
  its_transform(triangle_set, obj_transform);
  BOOST_LOG_TRIVIAL(debug)
      << "SeamPlacer: decimate: end";

  BOOST_LOG_TRIVIAL(debug)
      << "SeamPlacer: Compute visibility sample points: start";

  result.mesh_samples = sample_its_uniform_parallel(SeamPlacer::raycasting_visibility_samples_count,
                                                    triangle_set);
  result.mesh_samples_coordinate_functor = CoordinateFunctor(&result.mesh_samples.positions);
  result.mesh_samples_tree = KDTreeIndirect<3, float, CoordinateFunctor>(result.mesh_samples_coordinate_functor,
                                                                         result.mesh_samples.positions.size());

  // The following code determines search area for random visibility samples on the mesh when calculating visibility of each perimeter point
  // number of random samples in the given radius (area) is approximately poisson distribution
  // to compute ideal search radius (area), we use exponential distribution (complementary distr to poisson)
  // parameters of exponential distribution to compute area that will have with probability="probability" more than given number of samples="samples"
  float probability = 0.9f;
  float samples = 4;
  float density = SeamPlacer::raycasting_visibility_samples_count / result.mesh_samples.total_area;
  // exponential probability distrubtion function is : f(x) = P(X > x) = e^(l*x) where l is the rate parameter (computed as 1/u where u is mean value)
  // probability that sampled area A with S samples contains more than samples count:
  //  P(S > samples in A) = e^-(samples/(density*A));   express A:
  float search_area = samples / (-logf(probability) * density);
  float search_radius = sqrt(search_area / PI);
  result.mesh_samples_radius = search_radius;

  BOOST_LOG_TRIVIAL(debug)
      << "SeamPlacer: Compute visiblity sample points: end";
  throw_if_canceled();

  BOOST_LOG_TRIVIAL(debug)
      << "SeamPlacer: Mesh sample raidus: " << result.mesh_samples_radius;

  BOOST_LOG_TRIVIAL(debug)
      << "SeamPlacer: build AABB tree: start";
  auto raycasting_tree = AABBTreeIndirect::build_aabb_tree_over_indexed_triangle_set(triangle_set.vertices,
                                                                                     triangle_set.indices);

  throw_if_canceled();
  BOOST_LOG_TRIVIAL(debug)
      << "SeamPlacer: build AABB tree: end";
  result.mesh_samples_visibility = raycast_visibility(raycasting_tree, triangle_set, result.mesh_samples,
                                                      negative_volumes_start_index, seam_position);
  throw_if_canceled();
#ifdef DEBUG_FILES
  result.debug_export(triangle_set);
#endif
}

void gather_enforcers_blockers(GlobalModelInfo &result, const PrintObject *po) {
  BOOST_LOG_TRIVIAL(debug)
      << "SeamPlacer: build AABB trees for raycasting enforcers/blockers: start";

  auto obj_transform = po->trafo_centered();

  for (const ModelVolume *mv : po->model_object()->volumes) {
    if (mv->is_seam_painted()) {
      auto model_transformation = obj_transform * mv->get_matrix();

      indexed_triangle_set enforcers = mv->seam_facets.get_facets(*mv, EnforcerBlockerType::ENFORCER);
      its_transform(enforcers, model_transformation);
      its_merge(result.enforcers, enforcers);

      indexed_triangle_set blockers = mv->seam_facets.get_facets(*mv, EnforcerBlockerType::BLOCKER);
      its_transform(blockers, model_transformation);
      its_merge(result.blockers, blockers);
    }
  }

  result.enforcers_tree = AABBTreeIndirect::build_aabb_tree_over_indexed_triangle_set(result.enforcers.vertices,
                                                                                      result.enforcers.indices);
  result.blockers_tree = AABBTreeIndirect::build_aabb_tree_over_indexed_triangle_set(result.blockers.vertices,
                                                                                     result.blockers.indices);

  BOOST_LOG_TRIVIAL(debug)
      << "SeamPlacer: build AABB trees for raycasting enforcers/blockers: end";
}

struct SeamComparator {
  SeamPosition setup;
  float angle_importance;
  explicit SeamComparator(SeamPosition setup) :
                                                setup(setup) {
    angle_importance =
        setup == spNearest ? SeamPlacer::angle_importance_nearest : SeamPlacer::angle_importance_aligned;
  }

  // Standard comparator, must respect the requirements of comparators (e.g. give same result on same inputs) for sorting usage
  // should return if a is better seamCandidate than b
  bool is_first_better(const SeamCandidate &a, const SeamCandidate &b, const Vec2f &preffered_location = Vec2f { 0.0f,
                                                                                                               0.0f }) const {
    if ((setup == SeamPosition::spAligned || setup == SeamPosition::spAlignedBack) && a.central_enforcer != b.central_enforcer) {
      return a.central_enforcer;
    }

    // Blockers/Enforcers discrimination, top priority
    if (a.type != b.type) {
      return a.type > b.type;
    }

    //avoid overhangs
    if (a.overhang > 0.0f || b.overhang > 0.0f) {
      return a.overhang < b.overhang;
    }

    // prefer hidden points (more than 0.5 mm inside)
    if (a.embedded_distance < -0.5f && b.embedded_distance > -0.5f) {
      return true;
    }
    if (b.embedded_distance < -0.5f && a.embedded_distance > -0.5f) {
      return false;
    }

    if (setup == SeamPosition::spRear && a.position.y() != b.position.y()) {
      return a.position.y() > b.position.y();
    }

    float distance_penalty_a = 0.0f;
    float distance_penalty_b = 0.0f;
    if (setup == spNearest) {
      distance_penalty_a = 1.0f - gauss((a.position.head<2>() - preffered_location).norm(), 0.0f, 1.0f, 0.005f);
      distance_penalty_b = 1.0f - gauss((b.position.head<2>() - preffered_location).norm(), 0.0f, 1.0f, 0.005f);
    }

    // the penalites are kept close to range [0-1.x] however, it should not be relied upon
    float penalty_a = a.overhang + a.visibility +
                      angle_importance * compute_angle_penalty(a.local_ccw_angle)
                      + distance_penalty_a;
    float penalty_b = b.overhang + b.visibility +
                      angle_importance * compute_angle_penalty(b.local_ccw_angle)
                      + distance_penalty_b;

    return penalty_a < penalty_b;
  }

  // Comparator used during alignment. If there is close potential aligned point, it is compared to the current
  // seam point of the perimeter, to find out if the aligned point is not much worse than the current seam
  // Also used by the random seam generator.
  bool is_first_not_much_worse(const SeamCandidate &a, const SeamCandidate &b) const {
    // Blockers/Enforcers discrimination, top priority
    if ((setup == SeamPosition::spAligned || setup == SeamPosition::spAlignedBack) && a.central_enforcer != b.central_enforcer) {
      // Prefer centers of enforcers.
      return a.central_enforcer;
    }

    if (a.type == EnforcedBlockedSeamPoint::Enforced) {
      return true;
    }

    if (a.type == EnforcedBlockedSeamPoint::Blocked) {
      return false;
    }

    if (a.type != b.type) {
      return a.type > b.type;
    }

    //avoid overhangs
    if ((a.overhang > 0.0f || b.overhang > 0.0f)
        && abs(a.overhang - b.overhang) > (0.1f * a.perimeter.flow_width)) {
      return a.overhang < b.overhang;
    }

    // prefer hidden points (more than 0.5 mm inside)
    if (a.embedded_distance < -0.5f && b.embedded_distance > -0.5f) {
      return true;
    }
    if (b.embedded_distance < -0.5f && a.embedded_distance > -0.5f) {
      return false;
    }

    if (setup == SeamPosition::spRandom) {
      return true;
    }

    if (setup == SeamPosition::spRear) {
      return a.position.y() + SeamPlacer::seam_align_score_tolerance * 5.0f > b.position.y();
    }

    float penalty_a = a.overhang + a.visibility
                      + angle_importance * compute_angle_penalty(a.local_ccw_angle);
    float penalty_b = b.overhang + b.visibility +
                      angle_importance * compute_angle_penalty(b.local_ccw_angle);

    return penalty_a <= penalty_b || penalty_a - penalty_b < SeamPlacer::seam_align_score_tolerance;
  }

  bool are_similar(const SeamCandidate &a, const SeamCandidate &b) const {
    return is_first_not_much_worse(a, b) && is_first_not_much_worse(b, a);
  }
};

#ifdef DEBUG_FILES
void debug_export_points(const std::vector<PrintObjectSeamData::LayerSeams> &layers,
                         const BoundingBox &bounding_box, const SeamComparator &comparator) {
  for (size_t layer_idx = 0; layer_idx < layers.size(); ++layer_idx) {
    std::string angles_file_name = debug_out_path(
        ("angles_" + std::to_string(layer_idx) + ".svg").c_str());
    SVG angles_svg { angles_file_name, bounding_box };
    float min_vis = 0;
    float max_vis = min_vis;

    float min_weight = std::numeric_limits<float>::min();
    float max_weight = min_weight;

    for (const SeamCandidate &point : layers[layer_idx].points) {
      Vec3i32 color = value_to_rgbi(-PI, PI, point.local_ccw_angle);
      std::string fill = "rgb(" + std::to_string(color.x()) + "," + std::to_string(color.y()) + ","
                         + std::to_string(color.z()) + ")";
      angles_svg.draw(scaled(Vec2f(point.position.head<2>())), fill);
      min_vis = std::min(min_vis, point.visibility);
      max_vis = std::max(max_vis, point.visibility);

      min_weight = std::min(min_weight, -compute_angle_penalty(point.local_ccw_angle));
      max_weight = std::max(max_weight, -compute_angle_penalty(point.local_ccw_angle));

    }

    std::string visiblity_file_name = debug_out_path(
        ("visibility_" + std::to_string(layer_idx) + ".svg").c_str());
    SVG visibility_svg { visiblity_file_name, bounding_box };
    std::string weights_file_name = debug_out_path(
        ("weight_" + std::to_string(layer_idx) + ".svg").c_str());
    SVG weight_svg { weights_file_name, bounding_box };
    std::string overhangs_file_name = debug_out_path(
        ("overhang_" + std::to_string(layer_idx) + ".svg").c_str());
    SVG overhangs_svg { overhangs_file_name, bounding_box };

    for (const SeamCandidate &point : layers[layer_idx].points) {
      Vec3i32 color = value_to_rgbi(min_vis, max_vis, point.visibility);
      std::string visibility_fill = "rgb(" + std::to_string(color.x()) + "," + std::to_string(color.y()) + ","
                                    + std::to_string(color.z()) + ")";
      visibility_svg.draw(scaled(Vec2f(point.position.head<2>())), visibility_fill);

      Vec3i32 weight_color = value_to_rgbi(min_weight, max_weight,
                                         -compute_angle_penalty(point.local_ccw_angle));
      std::string weight_fill = "rgb(" + std::to_string(weight_color.x()) + "," + std::to_string(weight_color.y())
                                + ","
                                + std::to_string(weight_color.z()) + ")";
      weight_svg.draw(scaled(Vec2f(point.position.head<2>())), weight_fill);

      Vec3i32 overhang_color = value_to_rgbi(-0.5, 0.5, std::clamp(point.overhang, -0.5f, 0.5f));
      std::string overhang_fill = "rgb(" + std::to_string(overhang_color.x()) + ","
                                  + std::to_string(overhang_color.y())
                                  + ","
                                  + std::to_string(overhang_color.z()) + ")";
      overhangs_svg.draw(scaled(Vec2f(point.position.head<2>())), overhang_fill);
    }
  }
}
#endif

// Pick best seam point based on the given comparator
void pick_seam_point(std::vector<SeamCandidate> &perimeter_points, size_t start_index,
                     const SeamComparator &comparator) {
  size_t end_index = perimeter_points[start_index].perimeter.end_index;

  size_t seam_index = start_index;
  std::vector<size_t> idxs;
  for (size_t index = start_index; index < end_index; ++index) {
    if (comparator.is_first_better(perimeter_points[index], perimeter_points[seam_index])) {
      seam_index = index;
    }
    if (comparator.setup == spAssemble_zgap) {
        idxs.push_back(index);
    }
  }
  perimeter_points[start_index].perimeter.seam_index = seam_index;
  if (comparator.setup == spAssemble_zgap) {
      idxs.erase(std::remove(idxs.begin(), idxs.end(), seam_index), idxs.end());
      std::stable_sort(idxs.begin(), idxs.end(), [&](const size_t& left, const size_t& right) {
          return comparator.is_first_better(perimeter_points[left], perimeter_points[right]);
      });

      for (size_t i = 0; i < idxs.size(); i++) {
          perimeter_points[start_index].perimeter.candidate_seam_indexs.push_back(idxs[i]);
      }
  }
}

size_t pick_nearest_seam_point_index(const std::vector<SeamCandidate> &perimeter_points, size_t start_index,
                                     const Vec2f &preffered_location) {
  size_t end_index = perimeter_points[start_index].perimeter.end_index;
  SeamComparator comparator { spNearest };

  size_t seam_index = start_index;
  for (size_t index = start_index; index < end_index; ++index) {
    if (comparator.is_first_better(perimeter_points[index], perimeter_points[seam_index], preffered_location)) {
      seam_index = index;
    }
  }
  return seam_index;
}

// picks random seam point uniformly, respecting enforcers blockers and overhang avoidance.
void pick_random_seam_point(const std::vector<SeamCandidate> &perimeter_points, size_t start_index) {
  SeamComparator comparator { spRandom };

  // algorithm keeps a list of viable points and their lengths. If it finds a point
  // that is much better than the viable_example_index (e.g. better type, no overhang; see is_first_not_much_worse)
  // then it throws away stored lists and starts from start
  // in the end, the list should contain points with same type (Enforced > Neutral > Blocked) and also only those which are not
  // big overhang.
  size_t viable_example_index = start_index;
  size_t end_index = perimeter_points[start_index].perimeter.end_index;
  struct Viable {
    // Candidate seam point index.
    size_t index;
    float edge_length;
    Vec3f edge;
  };
  std::vector<Viable> viables;

  const Vec3f pseudornd_seed = perimeter_points[viable_example_index].position;
  float rand = std::abs(sin(pseudornd_seed.dot(Vec3f(12.9898f,78.233f, 133.3333f))) * 43758.5453f);
  rand = rand - (int) rand;

  for (size_t index = start_index; index < end_index; ++index) {
    if (comparator.are_similar(perimeter_points[index], perimeter_points[viable_example_index])) {
      // index ok, push info into viables
      Vec3f edge_to_next { perimeter_points[index == end_index - 1 ? start_index : index + 1].position
                         - perimeter_points[index].position };
      float dist_to_next = edge_to_next.norm();
      viables.push_back( { index, dist_to_next, edge_to_next });
    } else if (comparator.is_first_not_much_worse(perimeter_points[viable_example_index],
                                                  perimeter_points[index])) {
      // index is worse then viable_example_index, skip this point
    } else {
      // index is better than viable example index, update example, clear gathered info, start again
      // clear up all gathered info, start from scratch, update example index
      viable_example_index = index;
      viables.clear();

      Vec3f edge_to_next = (perimeter_points[index == end_index - 1 ? start_index : index + 1].position
                            - perimeter_points[index].position);
      float dist_to_next = edge_to_next.norm();
      viables.push_back( { index, dist_to_next, edge_to_next });
    }
  }

  // now pick random point from the stored options
  float len_sum = std::accumulate(viables.begin(), viables.end(), 0.0f, [](const float acc, const Viable &v) {
    return acc + v.edge_length;
  });
  float picked_len = len_sum * rand;

  size_t point_idx = 0;
  while (picked_len - viables[point_idx].edge_length > 0) {
    picked_len = picked_len - viables[point_idx].edge_length;
    point_idx++;
  }

  Perimeter &perimeter = perimeter_points[start_index].perimeter;
  perimeter.seam_index = viables[point_idx].index;
  perimeter.final_seam_position = perimeter_points[perimeter.seam_index].position
                                  + viables[point_idx].edge.normalized() * picked_len;
  perimeter.finalized = true;
}

} // namespace SeamPlacerImpl

// Parallel process and extract each perimeter polygon of the given print object.
// Gather SeamCandidates of each layer into vector and build KDtree over them
// Store results in the SeamPlacer variables m_seam_per_object
void SeamPlacer::gather_seam_candidates(const PrintObject *po, const SeamPlacerImpl::GlobalModelInfo &global_model_info) {
  using namespace SeamPlacerImpl;
  PrintObjectSeamData &seam_data = m_seam_per_object.emplace(po, PrintObjectSeamData { }).first->second;
  seam_data.layers.resize(po->layer_count());

  tbb::parallel_for(tbb::blocked_range<size_t>(0, po->layers().size()),
                    [po, &global_model_info, &seam_data]
                    (tbb::blocked_range<size_t> r) {
                      for (size_t layer_idx = r.begin(); layer_idx < r.end(); ++layer_idx) {
                        PrintObjectSeamData::LayerSeams &layer_seams = seam_data.layers[layer_idx];
                        const Layer *layer = po->get_layer(layer_idx);
                        auto unscaled_z = layer->slice_z;
                        std::vector<const LayerRegion*> regions;
                        std::vector<std::optional<ExtrusionLoopRole>> loop_roles;
                        //NOTE corresponding region ptr may be null, if the layer has zero perimeters
                        std::vector<const ExtrusionEntity *> entities;
                        std::vector<std::optional<double>> widths;
                        Polygons polygons = extract_perimeter_polygons(layer, regions, loop_roles, widths, entities);
                        V2ReferenceLayerPlan reference = v2_reference_layer_plan(po, layer, polygons, regions, loop_roles, widths);
                        const bool has_reference = reference.ready();
                        if (has_reference)
                          polygons = std::move(reference.candidates);
                        for (size_t poly_index = 0; poly_index < polygons.size(); ++poly_index) {
                          process_perimeter_polygon(polygons[poly_index], unscaled_z,
                                                    regions[poly_index], loop_roles[poly_index],
                                                    po->is_detached_model_geometry() ? first_perimeter_path(entities[poly_index]) : nullptr,
                                                    global_model_info, layer_seams);
                          if (has_reference && reference.rings[poly_index].has_value() &&
                              !polygons[poly_index].empty()) {
                            layer_seams.perimeters.back().v2_reference = std::move(reference.rings[poly_index]);
                            layer_seams.perimeters.back().flow_width = float(*widths[poly_index]);
                          } else if (has_reference && regions[poly_index] != nullptr &&
                                     regions[poly_index]->perimeter_path_modulation_v2_applied &&
                                     loop_roles[poly_index].has_value() && polygons[poly_index].size() >= 3) {
                            // Fallback rings keep their own real candidates and
                            // terminate strings instead of borrowing a sibling.
                            layer_seams.perimeters.back().v2_track_id = v2_fallback_track_id;
                          }
                        }
                        auto functor = SeamCandidateCoordinateFunctor { layer_seams.points };
                        seam_data.layers[layer_idx].points_tree =
                            std::make_unique<PrintObjectSeamData::SeamCandidatesTree>(functor,
                                                                                      layer_seams.points.size());
                      }
                    }
  );
  v2_reference_assign_tracks(po, seam_data.layers);
}

void SeamPlacer::calculate_candidates_visibility(const PrintObject *po,
                                                 const SeamPlacerImpl::GlobalModelInfo &global_model_info) {
  using namespace SeamPlacerImpl;

  std::vector<PrintObjectSeamData::LayerSeams> &layers = m_seam_per_object[po].layers;
  tbb::parallel_for(tbb::blocked_range<size_t>(0, layers.size()),
                    [&layers, &global_model_info](tbb::blocked_range<size_t> r) {
                      for (size_t layer_idx = r.begin(); layer_idx < r.end(); ++layer_idx) {
                        for (auto &perimeter_point : layers[layer_idx].points) {
                          perimeter_point.visibility = global_model_info.calculate_point_visibility(
                              perimeter_point.position);
                        }
                      }
                    });
}

void SeamPlacer::calculate_overhangs_and_layer_embedding(const PrintObject *po) {
  using namespace SeamPlacerImpl;
  using PerimeterDistancer = AABBTreeLines::LinesDistancer<Linef>;

  std::vector<PrintObjectSeamData::LayerSeams> &layers = m_seam_per_object[po].layers;
  tbb::parallel_for(tbb::blocked_range<size_t>(0, layers.size()),
                    [po, &layers](tbb::blocked_range<size_t> r) {
                      std::unique_ptr<PerimeterDistancer> prev_layer_distancer;
                      std::unordered_map<size_t, std::unique_ptr<PerimeterDistancer>> actual_support;
                      if (r.begin() > 0 && !po->is_detached_model_geometry()) { // previous layer exists
                        prev_layer_distancer = std::make_unique<PerimeterDistancer>(to_unscaled_linesf(po->layers()[r.begin() - 1]->lslices));
                      }

                      for (size_t layer_idx = r.begin(); layer_idx < r.end(); ++layer_idx) {
                        size_t regions_with_perimeter = 0;
                        for (const LayerRegion *region : po->layers()[layer_idx]->regions()) {
                          if (region->perimeters.entities.size() > 0) {
                            regions_with_perimeter++;
                          }
                        };
                        bool should_compute_layer_embedding = regions_with_perimeter > 1;
                        // Detached perimeters use their actual band floor below. The
                        // current-layer union is needed only for an embedding query.
                        std::unique_ptr<PerimeterDistancer> current_layer_distancer;
                        if (!po->is_detached_model_geometry() || (should_compute_layer_embedding && !layers[layer_idx].points.empty()))
                          current_layer_distancer = std::make_unique<PerimeterDistancer>(
                              to_unscaled_linesf(po->is_detached_model_geometry() ?
                                  MultiDiameter::execution_layer_footprint(*po->layers()[layer_idx]) :
                                  po->layers()[layer_idx]->lslices));

                        // Keep the original current/previous distancers for every
                        // ordinary layer. Reference candidates alone query original
                        // same-source material, including the preceding layer.
                        const bool has_reference = std::any_of(layers[layer_idx].perimeters.begin(),
                            layers[layer_idx].perimeters.end(), [](const Perimeter &perimeter) {
                              return perimeter.v2_reference.has_value();
                            });
                        std::unique_ptr<PerimeterDistancer> reference_current;
                        std::unique_ptr<PerimeterDistancer> reference_previous;
                        if (has_reference) {
                          ExPolygons original_material;
                          if (v2_reference_original_material(po->layers()[layer_idx], original_material))
                            reference_current = std::make_unique<PerimeterDistancer>(to_unscaled_linesf(original_material));
                          if (layer_idx > 0) {
                            ExPolygons previous_material;
                            if (v2_reference_original_material(po->layers()[layer_idx - 1], previous_material))
                              reference_previous = std::make_unique<PerimeterDistancer>(to_unscaled_linesf(previous_material));
                          }
                        }
                        double previous_floor_z = 0.;
                        const PerimeterDistancer *previous_floor = nullptr;
                        auto& layer_seams = layers[layer_idx];
                        for (SeamCandidate &perimeter_point : layer_seams.points) {
                          const bool use_reference = perimeter_point.perimeter.v2_reference.has_value();
                          const PerimeterDistancer *candidate_previous = use_reference ?
                              reference_previous.get() : prev_layer_distancer.get();
                          const PerimeterDistancer *candidate_current = use_reference && reference_current != nullptr ?
                              reference_current.get() : current_layer_distancer.get();
                          Vec2f point = Vec2f { perimeter_point.position.head<2>() };
                          const PerimeterDistancer *support = candidate_previous;
                          double actual_height = po->layers()[layer_idx]->height;
                          if (po->is_detached_model_geometry()) {
                            support = nullptr;
                            actual_height = perimeter_point.perimeter.actual_height;
                            perimeter_point.unsupported_dist = 0.f;
                            const double floor_z = po->layers()[layer_idx]->print_z - actual_height;
                            if (actual_height > 0. && floor_z > EPSILON && floor_z == previous_floor_z) {
                              support = previous_floor;
                            } else if (actual_height > 0. && floor_z > EPSILON) {
                              const auto floor = std::lower_bound(po->layers().begin(), po->layers().end(), floor_z - EPSILON,
                                  [](const Layer *layer, double z) { return layer->print_z < z; });
                              if (floor != po->layers().end() && std::abs((*floor)->print_z - floor_z) <= EPSILON) {
                                const size_t floor_idx = size_t(floor - po->layers().begin());
                                auto cached = actual_support.find(floor_idx);
                                if (cached == actual_support.end()) {
                                  ExPolygons footprint = MultiDiameter::execution_layer_footprint(**floor);
                                  Polygons support_paths;
                                  for (const SupportLayer *support_layer : po->support_layers())
                                    if (std::abs(support_layer->print_z - floor_z) <= EPSILON)
                                      MultiDiameter::append_execution_footprint(support_layer->support_fills, support_paths);
                                  append(footprint, union_ex(support_paths));
                                  cached = actual_support.emplace(floor_idx, std::make_unique<PerimeterDistancer>(
                                      to_unscaled_linesf(union_ex(footprint)))).first;
                                }
                                support = cached->second.get();
                                previous_floor_z = floor_z;
                                previous_floor = support;
                              }
                            }
                          }
                          if (support != nullptr) {
                            const auto _dist = support->distance_from_lines<true>(point.cast<double>());
                            perimeter_point.overhang = _dist
                                                       + 0.65f * perimeter_point.perimeter.flow_width
                                                       - tan(SeamPlacer::overhang_angle_threshold)
                                                             * actual_height;
                            perimeter_point.overhang =
                                perimeter_point.overhang < 0.0f ? 0.0f : perimeter_point.overhang;
                            perimeter_point.unsupported_dist = _dist + 0.4f * perimeter_point.perimeter.flow_width;
                          }

                          if (should_compute_layer_embedding) { // search for embedded perimeter points (points hidden inside the print ,e.g. multimaterial join, best position for seam)
                            perimeter_point.embedded_distance = candidate_current->distance_from_lines<true>(point.cast<double>())
                                                                + 0.65f * perimeter_point.perimeter.flow_width;
                          }
                        }

                        prev_layer_distancer.swap(current_layer_distancer);
                      }
                    }
  );
}

// Estimates, if there is good seam point in the layer_idx which is close to last_point_pos
// uses comparator.is_first_not_much_worse method to compare current seam with the closest point
// (if current seam is too far away )
// If the current chosen stream is close enough, it is stored in seam_string. returns true and updates last_point_pos
// If the closest point is good enough to replace current chosen seam, it is stored in potential_string_seams, returns true and updates last_point_pos
// Otherwise does nothing, returns false
// Used by align_seam_points().
std::optional<std::pair<size_t, size_t>> SeamPlacer::find_next_seam_in_layer(
    const std::vector<PrintObjectSeamData::LayerSeams> &layers,
    const Vec3f &projected_position,
    const size_t layer_idx, const float max_distance,
    const std::optional<ExtrusionLoopRole> &expected_loop_role,
    const std::optional<size_t> &expected_v2_track_id,
    const SeamPlacerImpl::SeamComparator &comparator) const {
  using namespace SeamPlacerImpl;
  std::vector<size_t> nearby_points_indices = find_nearby_points(*layers[layer_idx].points_tree, projected_position,
                                                                 max_distance);

  if (nearby_points_indices.empty()) {
    return {};
  }

  size_t best_nearby_point_index = std::numeric_limits<size_t>::max();
  size_t nearest_point_index = std::numeric_limits<size_t>::max();

  // Select only unfinished candidates from the same topological contour class.
  for (const size_t &nearby_point_index : nearby_points_indices) {
    const SeamCandidate &point = layers[layer_idx].points[nearby_point_index];
    if (point.perimeter.finalized ||
        !loop_roles_are_compatible(expected_loop_role, point.perimeter.loop_role) ||
        ((expected_v2_track_id.has_value() || point.perimeter.v2_track_id.has_value()) &&
         expected_v2_track_id != point.perimeter.v2_track_id)) {
      continue;
    }
    if (best_nearby_point_index == std::numeric_limits<size_t>::max() ||
        comparator.is_first_better(point, layers[layer_idx].points[best_nearby_point_index],
                                   projected_position.head<2>())) {
      best_nearby_point_index = nearby_point_index;
    }
    if (nearest_point_index == std::numeric_limits<size_t>::max() ||
        (point.position - projected_position).squaredNorm()
            < (layers[layer_idx].points[nearest_point_index].position - projected_position).squaredNorm()) {
      nearest_point_index = nearby_point_index;
    }
  }

  if (nearest_point_index == std::numeric_limits<size_t>::max()) {
    return {};
  }

  const SeamCandidate &best_nearby_point = layers[layer_idx].points[best_nearby_point_index];
  const SeamCandidate &nearest_point = layers[layer_idx].points[nearest_point_index];

  if (nearest_point.perimeter.finalized) {
    //all points are from already finalized perimeter, skip
    return {};
  }

  //from the nearest_point, deduce index of seam in the next layer
  const SeamCandidate &next_layer_seam = layers[layer_idx].points[nearest_point.perimeter.seam_index];

  // First try to pick central enforcer if any present
  if (next_layer_seam.central_enforcer
      && (next_layer_seam.position - projected_position).squaredNorm()
             < sqr(3 * max_distance)) {
    return {std::pair<size_t, size_t> {layer_idx, nearest_point.perimeter.seam_index}};
  }

  // First try to align the nearest, then try the best nearby
  if (comparator.is_first_not_much_worse(nearest_point, next_layer_seam)) {
    return {std::pair<size_t, size_t> {layer_idx, nearest_point_index}};
  }
  // If nearest point is not good enough, try it with the best nearby point.
  if (comparator.is_first_not_much_worse(best_nearby_point, next_layer_seam)) {
    return {std::pair<size_t, size_t> {layer_idx, best_nearby_point_index}};
  }

  return {};
}

std::vector<std::pair<size_t, size_t>> SeamPlacer::find_seam_string(const PrintObject *po,
                                                                    std::pair<size_t, size_t> start_seam, const SeamPlacerImpl::SeamComparator &comparator) const {
  const std::vector<PrintObjectSeamData::LayerSeams> &layers = m_seam_per_object.find(po)->second.layers;
  int layer_idx = start_seam.first;

  //initialize searching for seam string - cluster of nearby seams on previous and next layers
  int next_layer = layer_idx + 1;
  int step = 1;
  std::pair<size_t, size_t> prev_point_index = start_seam;
  std::vector<std::pair<size_t, size_t>> seam_string { start_seam };
  // An unknown seed is a wildcard only until the string reaches a loop with known topology.
  std::optional<ExtrusionLoopRole> expected_loop_role =
      layers[start_seam.first].points[start_seam.second].perimeter.loop_role;

  auto reverse_lookup_direction = [&]() {
    step = -1;
    prev_point_index = start_seam;
    next_layer = layer_idx - 1;
  };

  while (next_layer >= 0) {
    if (next_layer >= int(layers.size())) {
      reverse_lookup_direction();
      if (next_layer < 0) {
        break;
      }
    }
    float max_distance = SeamPlacer::seam_align_tolerable_dist_factor *
                         layers[start_seam.first].points[start_seam.second].perimeter.flow_width;
    Vec3f prev_position = layers[prev_point_index.first].points[prev_point_index.second].position;
    Vec3f projected_position = prev_position;
    projected_position.z() = float(po->get_layer(next_layer)->slice_z);

    std::optional<std::pair<size_t, size_t>> maybe_next_seam = find_next_seam_in_layer(
        layers, projected_position, next_layer, max_distance, expected_loop_role,
        layers[start_seam.first].points[start_seam.second].perimeter.v2_track_id, comparator);

    if (maybe_next_seam.has_value()) {
      // For old macOS (pre 10.14), std::optional does not have .value() method, so the code is using operator*() instead.
      seam_string.push_back(maybe_next_seam.operator*());
      prev_point_index = seam_string.back();
      if (!expected_loop_role.has_value()) {
        expected_loop_role = layers[prev_point_index.first].points[prev_point_index.second].perimeter.loop_role;
      }
      //String added, prev_point_index updated
    } else {
      if (step == 1) {
        reverse_lookup_direction();
        if (next_layer < 0) {
          break;
        }
        // Cancel the loop-tail step so reverse lookup starts at the adjacent lower layer.
        next_layer -= step;
      } else {
        break;
      }
    }
    next_layer += step;
  }
  return seam_string;
}

// clusters already chosen seam points into strings across multiple layers, and then
// aligns the strings via polynomial fit
// Does not change the positions of the SeamCandidates themselves, instead stores
// the new aligned position into the shared Perimeter structure of each perimeter
// Note that this position does not necesarilly lay on the perimeter.
void SeamPlacer::align_seam_points(const PrintObject *po, const SeamPlacerImpl::SeamComparator &comparator) {
  using namespace SeamPlacerImpl;

  // Prepares Debug files for writing.
#ifdef DEBUG_FILES
  Slic3r::CNumericLocalesSetter locales_setter;
  auto clusters_f = debug_out_path("seam_clusters.obj");
  FILE *clusters = boost::nowide::fopen(clusters_f.c_str(), "w");
  if (clusters == nullptr) {
    BOOST_LOG_TRIVIAL(error)
        << "stl_write_obj: Couldn't open " << clusters_f << " for writing";
    return;
  }
  auto aligned_f = debug_out_path("aligned_clusters.obj");
  FILE *aligns = boost::nowide::fopen(aligned_f.c_str(), "w");
  if (aligns == nullptr) {
    BOOST_LOG_TRIVIAL(error)
        << "stl_write_obj: Couldn't open " << clusters_f << " for writing";
    return;
  }
#endif
  SeamPosition configured_seam_preference = po->config().seam_position.value;

  //gather vector of all seams on the print_object - pair of layer_index and seam__index within that layer
  std::vector<PrintObjectSeamData::LayerSeams> &layers = m_seam_per_object[po].layers;
  std::vector<std::pair<size_t, size_t>> seams;
  for (size_t layer_idx = 0; layer_idx < layers.size(); ++layer_idx) {
    const std::vector<SeamCandidate> &layer_perimeter_points = layers[layer_idx].points;
    size_t current_point_index = 0;
    while (current_point_index < layer_perimeter_points.size()) {
      seams.emplace_back(layer_idx, layer_perimeter_points[current_point_index].perimeter.seam_index);
      current_point_index = layer_perimeter_points[current_point_index].perimeter.end_index;
    }
  }

  //sort them before alignment. Alignment is sensitive to initializaion, this gives it better chance to choose something nice
  std::stable_sort(seams.begin(), seams.end(),
                   [&comparator, &layers](const std::pair<size_t, size_t> &left,
                                          const std::pair<size_t, size_t> &right) {
                     return comparator.is_first_better(layers[left.first].points[left.second],
                                                       layers[right.first].points[right.second]);
                   }
  );

  //align the seam points - start with the best, and check if they are aligned, if yes, skip, else start alignment
  // Keeping the vectors outside, so with a bit of luck they will not get reallocated after couple of for loop iterations.
  std::vector<std::pair<size_t, size_t>> seam_string;
  std::vector<std::pair<size_t, size_t>> alternative_seam_string;
  std::vector<Vec2f> observations;
  std::vector<float> observation_points;
  std::vector<float> weights;

  int global_index = 0;
  while (global_index < int(seams.size())) {
    size_t layer_idx = seams[global_index].first;
    size_t seam_index = seams[global_index].second;
    global_index++;
    const std::vector<SeamCandidate> &layer_perimeter_points = layers[layer_idx].points;
    if (layer_perimeter_points[seam_index].perimeter.finalized) {
      // This perimeter is already aligned, skip seam
      continue;
    } else {
      seam_string = this->find_seam_string(po, { layer_idx, seam_index }, comparator);
      size_t step_size = 1 + seam_string.size() / 20;
      // skip alternative = 0 because it has been calculate just now.
      for (size_t alternative_start = step_size; alternative_start < seam_string.size(); alternative_start += step_size) {
        size_t start_layer_idx = seam_string[alternative_start].first;
        size_t seam_idx =
            layers[start_layer_idx].points[seam_string[alternative_start].second].perimeter.seam_index;
        alternative_seam_string = this->find_seam_string(po,
                                                         std::pair<size_t, size_t>(start_layer_idx, seam_idx), comparator);
        if (alternative_seam_string.size() > seam_string.size()) {
          seam_string = std::move(alternative_seam_string);
        }
      }
      if (seam_string.size() < seam_align_minimum_string_seams) {
        //string NOT long enough to be worth aligning, skip
        continue;
      }

      // String is long enough, all string seams and potential string seams gathered, now do the alignment
      //sort by layer index
      std::sort(seam_string.begin(), seam_string.end(),
                [](const std::pair<size_t, size_t> &left, const std::pair<size_t, size_t> &right) {
                  return left.first < right.first;
                });

      //repeat the alignment for the current seam, since it could be skipped due to alternative path being aligned.
      global_index--;

      // gather all positions of seams and their weights
      observations.resize(seam_string.size());
      observation_points.resize(seam_string.size());
      weights.resize(seam_string.size());

      auto angle_3d = [](const Vec3f& a, const Vec3f& b){
        return std::abs(acosf(a.normalized().dot(b.normalized())));
      };

      auto angle_weight = [](float angle){
        return 1.0f / (0.1f + compute_angle_penalty(angle));
      };

      //gather points positions and weights
      float total_length = 0.0f;
      Vec3f last_point_pos = layers[seam_string[0].first].points[seam_string[0].second].position;
      for (size_t index = 0; index < seam_string.size(); ++index) {
        const SeamCandidate &current = layers[seam_string[index].first].points[seam_string[index].second];
        float layer_angle = 0.0f;
        if (index > 0 && index < seam_string.size() - 1) {
          layer_angle = angle_3d(
              current.position
                  - layers[seam_string[index - 1].first].points[seam_string[index - 1].second].position,
              layers[seam_string[index + 1].first].points[seam_string[index + 1].second].position
                  - current.position
          );
        }
        observations[index] = current.position.head<2>();
        observation_points[index] = current.position.z();
        weights[index] = angle_weight(current.local_ccw_angle);
        float curling_influence = layer_angle > 2.0 * std::abs(current.local_ccw_angle) ? -0.8f : 1.0f;
        if (current.type == EnforcedBlockedSeamPoint::Enforced) {
          curling_influence = 1.0f;
          weights[index] += 3.0f;
        }
        total_length += curling_influence * (last_point_pos - current.position).norm();
        last_point_pos = current.position;
      }

      if (comparator.setup == spRear) {
        total_length *= 0.3f;
      }

      // Curve Fitting
      size_t number_of_segments = std::max(size_t(1),
                                           size_t(std::max(0.0f,total_length) / SeamPlacer::seam_align_mm_per_segment));
      auto curve = Geometry::fit_cubic_bspline(observations, observation_points, weights, number_of_segments);

      // Do alignment - compute fitted point for each point in the string from its Z coord, and store the position into
      // Perimeter structure of the point; also set flag aligned to true
      for (size_t index = 0; index < seam_string.size(); ++index) {
        const auto &pair = seam_string[index];
        float t = std::min(1.0f, std::pow(std::abs(layers[pair.first].points[pair.second].local_ccw_angle)
                                              / SeamPlacer::sharp_angle_snapping_threshold, 3.0f));
        if (layers[pair.first].points[pair.second].type == EnforcedBlockedSeamPoint::Enforced){
          t = std::max(0.4f, t);
        }

        Vec3f current_pos = layers[pair.first].points[pair.second].position;
        Vec2f fitted_pos = curve.get_fitted_value(current_pos.z());

        //interpolate between current and fitted position, prefer current pos for large weights.
        Vec3f final_position = t * current_pos + (1.0f - t) * to_3d(fitted_pos, current_pos.z());

        Perimeter &perimeter = layers[pair.first].points[pair.second].perimeter;
        perimeter.seam_index = pair.second;
        perimeter.final_seam_position = final_position;
        perimeter.finalized = true;

        if (configured_seam_preference == spAssemble_zgap)
        {
            std::vector<size_t> nearby_points_indices = find_nearby_points(*layers[pair.first].points_tree, final_position, 2.0f);
            for (auto& pid : nearby_points_indices) {
                layers[pair.first].points[pid].type = EnforcedBlockedSeamPoint ::Blocked;
            }
        }

      }

     if (configured_seam_preference == spAssemble_zgap) {

          auto getNextCandSeamidx = [&](SeamPlacerImpl::Perimeter& cur_perimeter, int next_cand_idx) {
              return cur_perimeter.candidate_seam_indexs[next_cand_idx];
          };

          std::for_each(seams.begin(), seams.end(), [&](std::pair<size_t, size_t>& x) {
              if (!layers[x.first].points[x.second].perimeter.finalized) {
                  if (layers[x.first].points[x.second].type == EnforcedBlockedSeamPoint::Blocked) {
                      SeamPlacerImpl::Perimeter& perimeterx = layers[x.first].points[x.second].perimeter;
                      int                        seamidx    = perimeterx.seam_index;
                      int                        loops      = 0;
                      do {
                          seamidx = getNextCandSeamidx(perimeterx, loops);
                          loops++;
                          if (loops == perimeterx.end_index - perimeterx.start_index - 1) {
                              break;
                          }

                      } while (layers[x.first].points[seamidx].type == EnforcedBlockedSeamPoint::Blocked);
                      if (layers[x.first].points[seamidx].type != EnforcedBlockedSeamPoint::Blocked) {
                          perimeterx.seam_index = seamidx;
                          x.second              = seamidx;
                      } else {
                          int x = 0;
                          x++;
                      }
                  }
              }
          });
      }

#ifdef DEBUG_FILES
      auto randf = []() {
        return float(rand()) / float(RAND_MAX);
      };
      Vec3f color { randf(), randf(), randf() };
      for (size_t i = 0; i < seam_string.size(); ++i) {
        auto orig_seam = layers[seam_string[i].first].points[seam_string[i].second];
        fprintf(clusters, "v %f %f %f %f %f %f \n", orig_seam.position[0],
                orig_seam.position[1],
                orig_seam.position[2], color[0], color[1],
                color[2]);
      }

      color = Vec3f { randf(), randf(), randf() };
      for (size_t i = 0; i < seam_string.size(); ++i) {
        const Perimeter &perimeter = layers[seam_string[i].first].points[seam_string[i].second].perimeter;
        fprintf(aligns, "v %f %f %f %f %f %f \n", perimeter.final_seam_position[0],
                perimeter.final_seam_position[1],
                perimeter.final_seam_position[2], color[0], color[1],
                color[2]);
      }
#endif
    }
  }

#ifdef DEBUG_FILES
  fclose(clusters);
  fclose(aligns);
#endif

}

void SeamPlacer::init(const Print &print, std::function<void(void)> throw_if_canceled_func) {
  const std::vector<const PrintObject *> objects(print.objects().begin(), print.objects().end());
  init(objects, std::move(throw_if_canceled_func));
}

void SeamPlacer::init(const std::vector<const PrintObject *> &objects, std::function<void(void)> throw_if_canceled_func) {
  using namespace SeamPlacerImpl;
  m_seam_per_object.clear();

  for (const PrintObject *po : objects) {
    throw_if_canceled_func();
    SeamPosition configured_seam_preference = po->config().seam_position.value;
    SeamComparator comparator { configured_seam_preference };

    {
      GlobalModelInfo global_model_info { };
      gather_enforcers_blockers(global_model_info, po);
      throw_if_canceled_func();
      if (configured_seam_preference == spAligned || configured_seam_preference == spNearest ||
          configured_seam_preference == spAlignedBack ||
          configured_seam_preference == spAssemble_zgap) {
        compute_global_occlusion(global_model_info, po, throw_if_canceled_func, configured_seam_preference);
      }
      throw_if_canceled_func();
      BOOST_LOG_TRIVIAL(debug)
          << "SeamPlacer: gather_seam_candidates: start";
      gather_seam_candidates(po, global_model_info);
      BOOST_LOG_TRIVIAL(debug)
          << "SeamPlacer: gather_seam_candidates: end";
      throw_if_canceled_func();
      if (configured_seam_preference == spAligned || configured_seam_preference == spNearest ||
          configured_seam_preference == spAlignedBack ||
          configured_seam_preference == spAssemble_zgap) {
        BOOST_LOG_TRIVIAL(debug)
            << "SeamPlacer: calculate_candidates_visibility : start";
        calculate_candidates_visibility(po, global_model_info);
        BOOST_LOG_TRIVIAL(debug)
            << "SeamPlacer: calculate_candidates_visibility : end";
      }
    } // destruction of global_model_info (large structure, no longer needed)
    throw_if_canceled_func();
    BOOST_LOG_TRIVIAL(debug)
        << "SeamPlacer: calculate_overhangs and layer embdedding : start";
    calculate_overhangs_and_layer_embedding(po);
    BOOST_LOG_TRIVIAL(debug)
        << "SeamPlacer: calculate_overhangs and layer embdedding: end";
    throw_if_canceled_func();
#if defined(SLIC3R_DIAGNOSTICS_FINGERPRINT_ENABLED)
    Diagnostics::SeamEvidence::capture(*po, m_seam_per_object[po], false);
#endif
    if (configured_seam_preference != spNearest) { // For spNearest, the seam is picked in the place_seam method with actual nozzle position information
      BOOST_LOG_TRIVIAL(debug)
          << "SeamPlacer: pick_seam_point : start";
      //pick seam point
      std::vector<PrintObjectSeamData::LayerSeams> &layers = m_seam_per_object[po].layers;
      tbb::parallel_for(tbb::blocked_range<size_t>(0, layers.size()),
                        [&layers, configured_seam_preference, comparator](tbb::blocked_range<size_t> r) {
                          for (size_t layer_idx = r.begin(); layer_idx < r.end(); ++layer_idx) {
                            std::vector<SeamCandidate> &layer_perimeter_points = layers[layer_idx].points;
                            for (size_t current = 0; current < layer_perimeter_points.size();
                                 current = layer_perimeter_points[current].perimeter.end_index)
                              if (configured_seam_preference == spRandom)
                                pick_random_seam_point(layer_perimeter_points, current);
                              else
                                pick_seam_point(layer_perimeter_points, current, comparator);
                          }
                        });
      BOOST_LOG_TRIVIAL(debug)
          << "SeamPlacer: pick_seam_point : end";
    }
    throw_if_canceled_func();
    if (configured_seam_preference == spAligned || configured_seam_preference == spRear 
        || configured_seam_preference == spAlignedBack
        || configured_seam_preference == spAssemble_zgap) {
      BOOST_LOG_TRIVIAL(debug)
          << "SeamPlacer: align_seam_points : start";
      align_seam_points(po, comparator);
      BOOST_LOG_TRIVIAL(debug)
          << "SeamPlacer: align_seam_points : end";
    }

#if defined(SLIC3R_DIAGNOSTICS_FINGERPRINT_ENABLED)
    Diagnostics::SeamEvidence::capture(*po, m_seam_per_object[po], true);
#endif
#ifdef DEBUG_FILES
    debug_export_points(m_seam_per_object[po].layers, po->bounding_box(), comparator);
#endif
  }
}

void SeamPlacer::place_seam(const Layer *layer, ExtrusionLoop &loop, bool external_first,
                            const Point &last_pos, float& overhang) const {
  using namespace SeamPlacerImpl;
  const PrintObject *po = layer->object();
  // Must not be called with supprot layer.
  assert(dynamic_cast<const SupportLayer*>(layer) == nullptr);
  // Object layer IDs are incremented by the number of raft layers.
  assert(layer->id() >= po->slicing_parameters().raft_layers());
  const size_t layer_index = layer->id() - po->slicing_parameters().raft_layers();
  const double unscaled_z = layer->slice_z;
#if defined(SLIC3R_DIAGNOSTICS_FINGERPRINT_ENABLED)
  Diagnostics::SeamEvidence::Loop seam_evidence(*po, layer_index, loop, last_pos, external_first);
#endif

  auto get_next_loop_point = [&loop](ExtrusionLoop::ClosestPathPoint current) {
    current.segment_idx += 1;
    if (current.segment_idx >= loop.paths[current.path_idx].polyline.points.size()) {
      current.path_idx = next_idx_modulo(current.path_idx, loop.paths.size());
      current.segment_idx = 0;
    }
    current.foot_pt = loop.paths[current.path_idx].polyline.points[current.segment_idx];
    return current;
  };

  const PrintObjectSeamData::LayerSeams &layer_perimeters =
      m_seam_per_object.find(layer->object())->second.layers[layer_index];

  // Find the closest perimeter in the SeamPlacer to this loop.
  // Repeat search until two consecutive points of the loop are found, that result in the same closest_perimeter
  // This is beacuse with arachne, T-Junctions may exist and sometimes the wrong perimeter was chosen
  size_t closest_perimeter_point_index = 0;
  const Perimeter *matched_reference = nullptr;
  const bool is_v2_layer = std::any_of(layer->regions().begin(), layer->regions().end(), [](const LayerRegion *region) {
    return region != nullptr && region->perimeter_path_modulation_v2_applied;
  });
  const bool has_reference = is_v2_layer && std::any_of(layer_perimeters.perimeters.begin(),
      layer_perimeters.perimeters.end(), [](const Perimeter &perimeter) { return perimeter.v2_reference.has_value(); });
  size_t reference_matches = 0;
  const bool is_external = has_reference && (loop.external_perimeter_reference_width.has_value() ||
      std::any_of(loop.paths.begin(), loop.paths.end(), [](const ExtrusionPath &path) {
        return path.role() == ExtrusionRole::erExternalPerimeter;
      }));
  bool is_v2_fallback_loop = false;
  if (is_external) {
    const Vec3f first_point = to_3d(unscaled<float>(loop.paths.front().polyline.points.front()), float(unscaled_z));
    const size_t nearest = find_closest_point(*layer_perimeters.points_tree, first_point,
        [&layer_perimeters, &loop](size_t index) {
          const Perimeter &candidate = layer_perimeters.points[index].perimeter;
          return !candidate.v2_reference.has_value() && loop_roles_are_compatible(loop.loop_role(), candidate.loop_role);
        });
    if (nearest != PrintObjectSeamData::SeamCandidatesTree::npos) {
      const SeamCandidate &candidate = layer_perimeters.points[nearest];
      is_v2_fallback_loop = candidate.perimeter.v2_track_id.has_value() &&
          (candidate.position - first_point).squaredNorm() <= sqr(0.0015f);
    }
  }
  if (has_reference) {
    Polygon actual_loop;
    loop.collect_points(actual_loop.points);
    remove_same_neighbor(actual_loop);
    actual_loop.make_counter_clockwise();
    for (const Perimeter &perimeter : layer_perimeters.perimeters) {
      if (!perimeter.v2_reference.has_value()) {
        if (!is_external || !perimeter.v2_track_id.has_value() ||
            !loop_roles_are_compatible(loop.loop_role(), perimeter.loop_role))
          continue;
        // Fallback candidates were made from this exact actual ring. Their
        // float/oversampled representation needs a small, bounded tolerance.
        Polygon fallback;
        for (size_t index = perimeter.start_index; index < perimeter.end_index; ++index) {
          const Vec3f &point = layer_perimeters.points[index].position;
          fallback.points.push_back(Point::new_scale(double(point.x()), double(point.y())));
        }
        remove_same_neighbor(fallback);
        fallback.make_counter_clockwise();
        if (!fallback.is_valid() || !actual_loop.is_valid())
          continue;
        const BoundingBox real_box = get_extents(actual_loop);
        const BoundingBox fallback_box = get_extents(fallback);
        const double tolerance = scaled<double>(0.0015);
        if ((real_box.min - fallback_box.min).cast<double>().cwiseAbs().maxCoeff() > tolerance ||
            (real_box.max - fallback_box.max).cast<double>().cwiseAbs().maxCoeff() > tolerance)
          continue;
        const double area_error = tolerance * std::max(actual_loop.length(), fallback.length());
        const double maximum_area = std::max(actual_loop.area(), fallback.area());
        double common_area = 0.0;
        for (const ExPolygon &common : intersection_ex(Polygons{actual_loop}, Polygons{fallback}))
          common_area += common.area();
        if (maximum_area > 0.0 && common_area >= maximum_area - area_error) {
          matched_reference = &perimeter;
          ++reference_matches;
        }
        continue;
      }
      if (!loop_roles_are_compatible(loop.loop_role(), perimeter.loop_role))
        continue;
      const V2ReferenceRing &ring = *perimeter.v2_reference;
      bool matches = false;
      if (is_external) {
        // The real loop is a reordered/reversed copy of this stored extrusion
        // ring. Use whole-ring identity, not its nearest sampled vertex.
        Polygon reference_actual = ring.actual;
        remove_same_neighbor(reference_actual);
        reference_actual.make_counter_clockwise();
        const double maximum_area = std::max(actual_loop.area(), reference_actual.area());
        if (maximum_area > 0.0 && v2_reference_overlap_matches(actual_loop, reference_actual)) {
          double common_area = 0.0;
          for (const ExPolygon &common : intersection_ex(Polygons{actual_loop}, Polygons{reference_actual}))
            common_area += common.area();
          matches = common_area >= (1.0 - 1e-6) * maximum_area;
        }
      } else {
        // Inner walls inherit only their own material island and same-role outer
        // ring. Including parent holes excludes islands nested inside a frame.
        matches = v2_reference_overlap_matches(actual_loop, ring.actual) &&
            std::all_of(actual_loop.points.begin(), actual_loop.points.end(), [&ring](const Point &point) {
              return ring.parent->contains(point);
            });
      }
      if (matches) {
        matched_reference = &perimeter;
        ++reference_matches;
      }
    }
  }
  if (reference_matches > 1 || (is_v2_fallback_loop && matched_reference == nullptr)) {
    // No unique ownership: retain this real loop's existing start instead of
    // borrowing a neighbouring ring's finalized seam.
    overhang = 0.0f;
    return;
  }
  if (matched_reference != nullptr) {
    closest_perimeter_point_index = matched_reference->start_index;
  } else
  { // local space for the closest_perimeter_point_index
    Perimeter *closest_perimeter = nullptr;
    ExtrusionLoop::ClosestPathPoint closest_point{0,0,loop.paths[0].polyline.points[0]};
    size_t points_count = std::accumulate(loop.paths.begin(), loop.paths.end(), 0, [](size_t acc,const ExtrusionPath& p) {
      return acc + p.polyline.points.size();
    });
    for (size_t i = 0; i < points_count; ++i) {
      Vec2f unscaled_p = unscaled<float>(closest_point.foot_pt);
      const std::optional<ExtrusionLoopRole> loop_role = loop.loop_role();
      // Preserve the alignment topology constraint when mapping the real loop back to its perimeter.
      closest_perimeter_point_index = find_closest_point(
          *layer_perimeters.points_tree, to_3d(unscaled_p, float(unscaled_z)),
          [&layer_perimeters, &loop_role, has_reference](size_t point_index) {
            const Perimeter &candidate = layer_perimeters.points[point_index].perimeter;
            return (!has_reference || !candidate.v2_reference.has_value()) &&
                loop_roles_are_compatible(loop_role, candidate.loop_role);
          });
      if (closest_perimeter_point_index == PrintObjectSeamData::SeamCandidatesTree::npos) {
        if (has_reference) {
          overhang = 0.0f;
          return;
        }
        closest_perimeter_point_index = find_closest_point(
            *layer_perimeters.points_tree, to_3d(unscaled_p, float(unscaled_z)));
      }
      if (has_reference && layer_perimeters.points[closest_perimeter_point_index].perimeter.v2_track_id.has_value() &&
          !layer_perimeters.points[closest_perimeter_point_index].perimeter.v2_reference.has_value()) {
        overhang = 0.0f;
        return;
      }
      if (closest_perimeter != &layer_perimeters.points[closest_perimeter_point_index].perimeter) {
        closest_perimeter = &layer_perimeters.points[closest_perimeter_point_index].perimeter;
        closest_point = get_next_loop_point(closest_point);
      } else {
        break;
      }
    }
  }

  Vec3f seam_position;
  size_t seam_index;
  if (const Perimeter &perimeter = layer_perimeters.points[closest_perimeter_point_index].perimeter;
      perimeter.finalized) {
    seam_position = perimeter.final_seam_position;
    seam_index = perimeter.seam_index;
  } else {
    seam_index =
        po->config().seam_position == spNearest ?
                                                pick_nearest_seam_point_index(layer_perimeters.points, perimeter.start_index,
                                                                              unscaled<float>(last_pos)) :
                                                perimeter.seam_index;
    seam_position = layer_perimeters.points[seam_index].position;
  }

  Point seam_point = Point::new_scale(seam_position.x(), seam_position.y());
#if defined(SLIC3R_DIAGNOSTICS_FINGERPRINT_ENABLED)
  seam_evidence.choice(closest_perimeter_point_index, seam_index, seam_position);
#endif
  overhang = layer_perimeters.points[seam_index].unsupported_dist;

  if (loop.role() == ExtrusionRole::erPerimeter) { //Hopefully inner perimeter
    const SeamCandidate &perimeter_point = layer_perimeters.points[seam_index];
    ExtrusionLoop::ClosestPathPoint projected_point = loop.get_closest_path_and_point(seam_point, false);
    // determine depth of the seam point.
    float depth = (float) unscale(Point(seam_point - projected_point.foot_pt)).norm();
    float beta_angle = cos(perimeter_point.local_ccw_angle / 2.0f);
    size_t index_of_prev =
        seam_index == perimeter_point.perimeter.start_index ?
                                                            perimeter_point.perimeter.end_index - 1 :
                                                            seam_index - 1;
    size_t index_of_next =
        seam_index == perimeter_point.perimeter.end_index - 1 ?
                                                              perimeter_point.perimeter.start_index :
                                                              seam_index + 1;

    if ((seam_position - perimeter_point.position).squaredNorm() < depth && // seam is on perimeter point
        perimeter_point.local_ccw_angle < -EPSILON // In concave angles
    ) { // In this case, we are at internal perimeter, where the external perimeter has seam in concave angle. We want to align
                                                                            // the internal seam into the concave corner, and not on the perpendicular projection on the closest edge (which is what the split_at function does)
      Vec2f dir_to_middle =
          ((perimeter_point.position - layer_perimeters.points[index_of_prev].position).head<2>().normalized()
           + (perimeter_point.position - layer_perimeters.points[index_of_next].position).head<2>().normalized())
          * 0.5;
      depth = 1.4142 * depth / beta_angle;

      // There are some nice geometric identities in determination of the correct depth of new seam point.
      //overshoot the target depth, in concave angles it will correctly snap to the corner; TODO: find out why such big overshoot is needed.
      Vec2f final_pos = perimeter_point.position.head<2>() + depth * dir_to_middle;
      projected_point = loop.get_closest_path_and_point(Point::new_scale(final_pos.x(), final_pos.y()), false);
    } else { // not concave angle, in that case the nearest point is the good candidate
      // but for staggering, we also need to recompute depth of the inner perimter, because in convex corners, the distance is larger than layer width
      // we want the perpendicular depth, not distance to nearest point
      depth = depth * beta_angle / 1.4142;
    }

    seam_point = projected_point.foot_pt;

    //lastly, for internal perimeters, do the staggering if requested
    if (po->config().staggered_inner_seams && loop.length() > 0.0) {
      //fix depth, it is sometimes strongly underestimated
      depth = std::max(loop.paths[projected_point.path_idx].width, depth);
      
      double dDepth(depth);
      while (dDepth > 0.0f) {
        auto next_point = get_next_loop_point(projected_point);
        Vec2f a = unscale(projected_point.foot_pt).cast<float>();
        Vec2f b = unscale(next_point.foot_pt).cast<float>();
        double dist = (a - b).norm();
        if (dist > dDepth) {
            Vec2f final_pos    = a + (b - a) * dDepth / dist;
          next_point.foot_pt = Point::new_scale(final_pos.x(), final_pos.y());
        }
        dDepth -= dist;
        projected_point = next_point;
      }
      seam_point = projected_point.foot_pt;
    }
  }


  // Because the G-code export has 1um resolution, don't generate segments shorter than 1.5 microns,
  // thus empty path segments will not be produced by G-code export.
#if defined(SLIC3R_DIAGNOSTICS_FINGERPRINT_ENABLED)
  seam_evidence.projected(seam_point);
#endif
  if (!loop.split_at_vertex(seam_point, scaled<double>(0.0015))) {
    // The point is not in the original loop.
    // Insert it.
    loop.split_at(seam_point, true);
  }

}

} // namespace Slic3r
