#include "parameter_recommendation/Geometry.hpp"
#include <algorithm>
#include <deque>
#include <map>
#include <numeric>
#include <set>

namespace Creality {
namespace ParameterRecommendation {
void
prepare_tip_regions(std::vector<Region>& regions,
                    const Mesh& mesh,
                    const Json& cfg,
                    const Json&,
                    const Interrupt& stop)
{
  std::vector<Region> tips, other;
  for (auto& r : regions)
    (r.kind == "tip" ? tips : other).push_back(std::move(r));
  std::stable_sort(tips.begin(), tips.end(), [](const auto& a, const auto& b) {
    return a.area > b.area;
  });
  const size_t budget = cfg.value("max_tip_fragments_for_merge", 100);
  std::vector<Region> deferred;
  if (tips.size() > budget) {
    deferred.assign(tips.begin() + budget, tips.end());
    tips.resize(budget);
    for (auto& r : deferred)
      r.checks["tip_morphology_deferred"] = true;
  }
  std::vector<Vec3> lows(tips.size(), Vec3::Constant(1e300)),
    highs(tips.size(), Vec3::Constant(-1e300));
  std::vector<size_t> parent(tips.size());
  std::iota(parent.begin(), parent.end(), 0);
  auto find = [&](size_t i) {
    while (parent[i] != i) {
      parent[i] = parent[parent[i]];
      i = parent[i];
    }
    return i;
  };
  for (size_t i = 0; i < tips.size(); ++i)
    for (auto f : tips[i].faces)
      for (int k = 0; k < 3; ++k) {
        const auto& v = mesh.vertices[mesh.faces[f][k]];
        lows[i] = lows[i].cwiseMin(v);
        highs[i] = highs[i].cwiseMax(v);
      }
  for (size_t i = 0; i < tips.size(); ++i)
    for (size_t j = i + 1; j < tips.size(); ++j) {
      stop.check();
      if ((lows[i] - highs[j])
            .cwiseMax(lows[j] - highs[i])
            .cwiseMax(0)
            .norm() <= cfg.value("tip_component_merge_distance_mm", 1.))
        parent[find(j)] = find(i);
    }
  std::map<size_t, Region> merged;
  for (size_t i = 0; i < tips.size(); ++i) {
    auto& r = merged[find(i)];
    r.kind = "tip";
    r.faces.insert(r.faces.end(), tips[i].faces.begin(), tips[i].faces.end());
  }
  for (auto& entry : merged) {
    auto& r = entry.second;
    update_shape(r, mesh);
    Vec3 low = Vec3::Constant(1e300), high = -low;
    for (auto f : r.faces)
      for (int k = 0; k < 3; ++k) {
        const auto& v = mesh.vertices[mesh.faces[f][k]];
        low = low.cwiseMin(v);
        high = high.cwiseMax(v);
      }
    if (r.area <= cfg.value("maximum_tip_area_mm2", 80.) &&
        (high - low).head<2>().norm() <=
          cfg.value("maximum_tip_xy_span_mm", 12.)) {
      other.push_back(std::move(r));
      continue;
    }
    // Large connected tooth strips are split at actual concave valleys.
    std::set<uint32_t> unseen(r.faces.begin(), r.faces.end());
    while (!unseen.empty()) {
      Region part;
      part.kind = "tip";
      std::deque<uint32_t> queue{ *unseen.begin() };
      unseen.erase(queue.front());
      while (!queue.empty()) {
        const auto f = queue.front();
        queue.pop_front();
        part.faces.push_back(f);
        for (auto n : mesh.adjacent[f])
          if (unseen.count(n)) {
            const double angle =
              std::acos(
                std::clamp(mesh.normals[f].dot(mesh.normals[n]), -1., 1.)) *
              180 / 3.141592653589793;
            const bool convex =
              mesh.normals[f].dot(mesh.centers[n] - mesh.centers[f]) <= 1e-9;
            if (convex || angle < 10.) {
              unseen.erase(n);
              queue.push_back(n);
            }
          }
      }
      update_shape(part, mesh);
      other.push_back(std::move(part));
    }
  }
  other.insert(other.end(), deferred.begin(), deferred.end());
  regions = std::move(other);
}
void
add_ridge_regions(std::vector<Region>& regions,
                  const Mesh& mesh,
                  const Json& cfg,
                  const Json& context,
                  const SpatialQueries& spatial,
                  const Interrupt& stop)
{
  std::set<uint32_t> claimed;
  for (const auto& r : regions)
    if (r.kind != "tip" || r.pending > 0 || r.retained > 0)
      claimed.insert(r.faces.begin(), r.faces.end());
  const double h = context.value("layer_height_mm", .2),
               tolerance = cfg.value("bridge_same_height_tolerance_mm", .05),
               minimum_down =
                 std::cos(cfg.value("tip_normal_angle_max_deg", 55.) *
                          3.141592653589793 / 180.),
               alignment = std::cos(3.141592653589793 / 180.);
  for (const auto& edge : mesh.edges) {
    stop.check();
    if (edge.faces.size() != 2)
      continue;
    const auto a = edge.faces[0], b = edge.faces[1];
    const auto& p = mesh.vertices[edge.a];
    const auto& q = mesh.vertices[edge.b];
    if (mesh.normals[a].dot(mesh.centers[b] - mesh.centers[a]) > 1e-9 ||
        std::abs(p.z() - q.z()) > tolerance ||
        std::min(p.z(), q.z()) <=
          mesh.lower.z() + cfg.value("bed_contact_clearance_mm", .8) ||
        (q - p).norm() < .8 || mesh.normals[a].z() > 1e-7 ||
        mesh.normals[b].z() > 1e-7 ||
        std::min(mesh.normals[a].z(), mesh.normals[b].z()) >= -1e-7)
      continue;
    double rise = 1e300;
    for (auto f : { a, b })
      for (int k = 0; k < 3; ++k)
        if (mesh.faces[f][k] != edge.a && mesh.faces[f][k] != edge.b)
          rise = std::min(
            rise, mesh.vertices[mesh.faces[f][k]].z() - std::max(p.z(), q.z()));
    if (rise < cfg.value("minimum_tip_prominence_layers", 2.) * h)
      continue;
    bool close = false;
    for (double t : { .1, .3, .5, .7, .9 }) {
      const Vec3 sample = (1 - t) * p + t * q;
      for (const auto& hit :
           spatial.ray_hits(sample - Vec3(0, 0, 1e-7), Vec3(0, 0, -1)))
        if (hit.first <= cfg.value("close_surface_support_max_gap_mm", .3) &&
            mesh.normals[hit.second].z() > .2) {
          close = true;
          break;
        }
      if (close)
        break;
    }
    if (close)
      continue;
    Region r;
    r.kind = "tip";
    std::set<uint32_t> output;
    for (auto seed : { a, b }) {
      if (claimed.count(seed) || mesh.normals[seed].z() > -minimum_down)
        continue;
      std::set<uint32_t> seen{ seed };
      std::deque<uint32_t> queue{ seed };
      while (!queue.empty()) {
        auto f = queue.front();
        queue.pop_front();
        if (claimed.count(f) || mesh.normals[f].z() > -minimum_down ||
            mesh.normals[f].dot(mesh.normals[seed]) < alignment)
          continue;
        const auto& tri = mesh.faces[f];
        if (std::min({ mesh.vertices[tri[0]].z(),
                       mesh.vertices[tri[1]].z(),
                       mesh.vertices[tri[2]].z() }) <
            std::min(p.z(), q.z()) - tolerance)
          continue;
        output.insert(f);
        for (auto n : mesh.adjacent[f])
          if (seen.insert(n).second &&
              mesh.normals[f].dot(mesh.normals[n]) >= alignment)
            queue.push_back(n);
      }
    }
    r.faces.assign(output.begin(), output.end());
    if (r.faces.empty())
      continue;
    update_shape(r, mesh);
    if (r.area < cfg.value("minimum_tip_area_mm2", .2))
      continue;
    r.checks["ridge_evidence"] = {
      { "tip_detection_kind", "downward_ridge" },
      { "tip_prominence_mm", rise },
      { "ridge_edge_length_mm", (q - p).norm() },
      { "evidence", "convex_low_edge_both_faces_rise_no_close_support" }
    };
    r.required_by_morphology = true;
    r.retained = r.area;
    r.pending = 0;
    r.evidence_stage = 3;
    r.stage = "ridge_morphology_retained";
    claimed.insert(output.begin(), output.end());
    regions.push_back(std::move(r));
  }
}
}
}
