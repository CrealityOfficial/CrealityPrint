#include "parameter_recommendation/Geometry.hpp"
#include "parameter_recommendation/EvidenceLedger.hpp"
#include <boost/next_prior.hpp> // Used by CGAL 5.4 intersection headers.
#include <CGAL/Exact_predicates_inexact_constructions_kernel.h>
#include <CGAL/Polygon_2.h>
#include <CGAL/convex_hull_2.h>
#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <unordered_set>

namespace Creality {
namespace ParameterRecommendation {
namespace {
constexpr double Pi = 3.14159265358979323846;
double
config(const Json& cfg, const char* key, double fallback)
{
  return cfg.value(key, fallback);
}
bool
gravity(const Mesh& mesh, const Json& cfg)
{
  if (!mesh.watertight || !mesh.orientation_positive ||
      !mesh.volume_center.allFinite())
    return false;
  using K = CGAL::Exact_predicates_inexact_constructions_kernel;
  using Point = K::Point_2;
  std::vector<Point> contact, hull;
  const double band = config(cfg, "bed_contact_band_mm", .3);
  for (const auto& v : mesh.vertices)
    if (v.z() <= mesh.lower.z() + band)
      contact.emplace_back(v.x(), v.y());
  if (contact.empty())
    return false;
  CGAL::convex_hull_2(contact.begin(), contact.end(), std::back_inserter(hull));
  const Vec2 center = mesh.volume_center.head<2>();
  double distance = std::numeric_limits<double>::infinity();
  for (size_t i = 0; i < hull.size(); ++i) {
    const auto& p = hull[i];
    const auto& q = hull[(i + 1) % hull.size()];
    const Vec2 a(CGAL::to_double(p.x()), CGAL::to_double(p.y())),
      b(CGAL::to_double(q.x()), CGAL::to_double(q.y()));
    const Vec2 delta = b - a;
    const double t =
      delta.squaredNorm() > 0
        ? std::clamp((center - a).dot(delta) / delta.squaredNorm(), 0., 1.)
        : 0.;
    distance = std::min(distance, (center - a - t * delta).norm());
  }
  const bool inside =
    hull.size() >= 3 && CGAL::bounded_side_2(hull.begin(),
                                             hull.end(),
                                             Point(center.x(), center.y()),
                                             K()) != CGAL::ON_UNBOUNDED_SIDE;
  return !inside &&
         distance > config(cfg, "volume_center_outside_tolerance_mm", .5);
}

}
FilterResult tip_morphology_filter(const Mesh& mesh,const Region& r,const Json& cfg,const Json& context,const Interrupt& stop)
{
      FilterResult result;
      if (r.kind != "tip")
        return result;
      // The angular candidate mask is not itself a tip classification.
      // A failed/deferred morphology match is inconclusive and must reach
      // the ordinary exclusion proofs. Circular extension has its own stage.
      const auto shape =
        tip_shape(mesh, r, context.value("layer_height_mm", .2), cfg, stop);
      result.evidence = shape;
      Vec3 low = Vec3::Constant(std::numeric_limits<double>::infinity()),
           high = -low;
      for (auto f : r.faces)
        for (int k = 0; k < 3; ++k) {
          const auto& v = mesh.vertices[mesh.faces[f][k]];
          low = low.cwiseMin(v);
          high = high.cwiseMax(v);
        }
      const double xy = (high - low).head<2>().norm(),
                   h = context.value("layer_height_mm", .2),
                   prominence = shape.at("tip_prominence_mm"),
                   linearity = shape.at("tip_bottom_linearity"),
                   minor = shape.at("tip_shoulder_minor_width_mm");
      const bool interior = shape.at("tip_lowest_is_interior").get<bool>();
      const bool ridge =
        interior &&
        prominence >= config(cfg, "minimum_tip_prominence_layers", 2) * h &&
        linearity >= config(cfg, "maximum_tip_bottom_linearity", .9) &&
        minor > 1e-6 &&
        shape.at("tip_bottom_minor_width_mm").get<double>() / minor <=
          config(cfg, "maximum_tip_taper_ratio", .5) &&
        shape.at("tip_top_attachment_share").get<double>() >=
          config(cfg, "minimum_tip_top_attachment_share", .55);
      const bool compact = r.area <= config(cfg, "maximum_tip_area_mm2", 80) &&
                           xy <= config(cfg, "maximum_tip_xy_span_mm", 12);
      const bool local =
        interior && xy <= config(cfg, "narrow_tip_xy_span_mm", 4);
      const bool pointed =
        interior &&
        prominence >= config(cfg, "minimum_tip_prominence_layers", 2) * h &&
        shape.at("tip_taper_ratio").get<double>() <=
          config(cfg, "maximum_tip_taper_ratio", .5) &&
        linearity <= config(cfg, "maximum_tip_bottom_linearity", .9) &&
        shape.at("tip_top_attachment_share").get<double>() >=
          config(cfg, "minimum_tip_top_attachment_share", .55);
      const bool terminal =
        interior &&
        r.area >= config(cfg, "minimum_terminal_overhang_area_mm2", 2) &&
        prominence >=
          config(cfg, "minimum_terminal_overhang_prominence_mm", 2) &&
        xy <= config(cfg, "maximum_terminal_overhang_xy_span_mm", 8);
      const bool candidate =
        (r.spread >= config(cfg, "minimum_tip_normal_spread_deg", 8) ||
         xy <= config(cfg, "narrow_tip_xy_span_mm", 4)) &&
        (compact && (local || pointed || terminal) || ridge);
      result.evidence["morphology_is_tip"] = candidate;
      result.evidence["disposition"] = candidate ? "retain" : "continue_checks";
      result.retain_region = candidate;
      return result;

}

ObjectEvidence
analyze_object(const fs::path& snapshot,
               const std::string& id,
               size_t face_count,
               const Json& context,
               const Json& assets,
               const Interrupt& stop,
               const Publish& publish,
               const Schedule& schedule,
               const std::shared_ptr<EvidenceLedger>& ledger)
{
  ObjectEvidence row;
  row.instance_id = id;
  row.total_faces = face_count;
  const auto& cfg = assets.at("mesh");
  auto update = [&](const char* stage) {
    row.stage = stage;
    recommend_object(row, context, assets);
    if (ledger && !stop.requested()) ledger->replace_object(row);
    publish(row);
  };
  auto gate = [&](const char* stage) {
    update(stage);
    if (schedule) schedule(row, stage);
    stop.check();
  };
  try {
    gate("mesh_loading");
    Mesh mesh = Mesh::load(snapshot, id, face_count, stop);
    row.footprint =
      (mesh.upper.x() - mesh.lower.x()) * (mesh.upper.y() - mesh.lower.y());
    std::vector<uint8_t> ordinary(face_count, 0), tips(face_count, 0);
    const double threshold = std::cos(
                   config(cfg, "downward_normal_angle_deg", 25) * Pi / 180.),
                 tip_threshold = std::cos(
                   config(cfg, "tip_normal_angle_max_deg", 55) * Pi / 180.);
    size_t scanned = 0;
    // Reuse exact face arrays. Yield after each 65,536-face preparation chunk
    // just as the Python worker's light scan did, rather than preparing the
    // whole object before other objects can make visible progress.
    mesh.prepare(stop, [&](size_t prepared) {
      for (size_t i = scanned; i < prepared; ++i) {
        if ((i & 4095) == 0) stop.check();
      if (mesh.centers[i].z() <=
          mesh.lower.z() + config(cfg, "bed_contact_clearance_mm", .8))
        continue;
      const double nz = -mesh.normals[i].z();
      ordinary[i] = nz >= threshold;
      tips[i] = nz >= tip_threshold && nz < threshold;
      if (ordinary[i] || tips[i])
        row.candidate_area += mesh.areas[i];
      }
      scanned = prepared;
      row.scanned_faces = prepared;
      gate("light_scan");
    });
    row.scanned_faces = face_count;
    row.scan_complete = true;
    gate("candidate_adjacency");
    mesh.adjacency(stop);
    row.gravity_triggered = gravity(mesh, cfg);
    gate("gravity_complete");
    row.regions = connected_regions(mesh, ordinary, "near_horizontal", stop);
    auto tip_regions = connected_regions(mesh, tips, "tip", stop);
    row.regions.insert(row.regions.end(),
                       std::make_move_iterator(tip_regions.begin()),
                       std::make_move_iterator(tip_regions.end()));
    // Degenerate/no-area patches cannot certify either a positive or a
    // negative.
    for (auto& r : row.regions)
      if (r.kind != "tip" && r.area <= (r.kind == "tip"
                       ? config(cfg, "minimum_tip_area_mm2", .2)
                       : config(cfg, "minimum_region_area_mm2", .5))) {
        r.pending = 0;
        r.stage = "below_candidate_area";
        r.checks["minimum_candidate_area"] = false;
      }
    gate("candidate_regions_complete");
    gate("spatial_index");
    SpatialQueries spatial(mesh, stop);
    std::stable_sort(
      row.regions.begin(), row.regions.end(), [](const auto& a, const auto& b) {
        return a.area > b.area;
      });
    review_region_jobs(row,mesh,context,assets,spatial,stop,publish,schedule,ledger);
    row.complete = row.supplemental_complete && std::all_of(row.regions.begin(),
                               row.regions.end(),
                               [](const auto& r) { return r.pending <= 1e-9; });
    update(row.complete ? "complete" : "refinement_pending");
  } catch (const Interrupted&) {
    update("interrupted_at_checkpoint");
  } catch (const std::exception& error) {
    row.error = error.what();
    update("geometry_error");
  }
  return row;
}
}
}
