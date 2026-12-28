#include "parameter_recommendation/Geometry.hpp"
#include <Eigen/Eigenvalues>
#include <Eigen/QR>
#include <algorithm>
#include <deque>
#include <limits>
#include <map>
#include <set>

namespace Creality {
namespace ParameterRecommendation {
namespace {
Paths stroke_anchors(const Paths& input,double width,const Interrupt& stop) {
  using Key=std::pair<int64_t,int64_t>;
  std::map<Key,Clipper2Lib::PointD> points;std::map<Key,std::vector<size_t>> incident;std::vector<std::pair<Key,Key>> edges;
  auto key=[](const auto& p){return Key{int64_t(std::llround(p.x*1e7)),int64_t(std::llround(p.y*1e7))};};
  for(const auto& line:input){if(line.size()!=2)continue;const auto a=key(line[0]),b=key(line[1]);if(a==b)continue;const auto index=edges.size();edges.emplace_back(a,b);points[a]=line[0];points[b]=line[1];incident[a].push_back(index);incident[b].push_back(index);}
  std::vector<bool> used(edges.size(),false);Paths open,closed;
  auto walk=[&](Key start,size_t seed){Clipper2Lib::PathD path{points.at(start)};auto current=start;auto edge=seed;bool loop=false;
    for(size_t work=0;work<=edges.size();++work){stop.check();if(used[edge])break;used[edge]=true;const auto next=edges[edge].first==current?edges[edge].second:edges[edge].first;path.push_back(points.at(next));if(next==start){loop=true;break;}if(incident[next].size()!=2)break;size_t following=edges.size();for(auto candidate:incident[next])if(!used[candidate]){following=candidate;break;}if(following==edges.size())break;current=next;edge=following;}
    if(loop){path.pop_back();closed.push_back(std::move(path));}else open.push_back(std::move(path));
  };
  // Joining actual shared endpoints preserves the union of buffered original
  // edges while avoiding a round end cap for every tessellation segment.
  for(const auto& vertex:incident)if(vertex.second.size()!=2)for(auto edge:vertex.second)if(!used[edge])walk(vertex.first,edge);
  for(size_t edge=0;edge<edges.size();++edge)if(!used[edge])walk(edges[edge].first,edge);
  const double tolerance=std::max(1e-9,width*(1-std::cos(3.141592653589793/256.)));
  // A stroke is the union of round-ended subpaths. Bound each offset call
  // instead of passing thousands of self-overlapping edges to one library
  // operation that cannot observe an external stop. Overlapping round caps
  // at split points remain inside that same distance buffer.
  Paths result;
  auto append = [&](const Clipper2Lib::PathD& line, bool loop) {
    if (line.size() < 2)
      return;
    const size_t edges = line.size() - (loop ? 0 : 1);
    for (size_t begin = 0; begin < edges; begin += 16) {
      stop.check();
      Clipper2Lib::PathD part;
      for (size_t i = begin; i <= std::min(begin + 16, edges); ++i)
        part.push_back(line[i % line.size()]);
      auto buffer = Clipper2Lib::InflatePaths(
        Paths{part}, width, Clipper2Lib::JoinType::Round,
        Clipper2Lib::EndType::Round, 2., 7, tolerance);
      stop.check();
      result.insert(result.end(), buffer.begin(), buffer.end());
      result = Clipper2Lib::Union(result, Clipper2Lib::FillRule::NonZero, 7);
      stop.check();
    }
  };
  for (const auto& line : open)
    append(line, false);
  for (const auto& line : closed)
    append(line, true);
  return result;
}
double
num(const Json& cfg, const char* key, double fallback)
{
  return cfg.value(key, fallback);
}
double
min_z(const Mesh& mesh, uint32_t face)
{
  const auto& f = mesh.faces[face];
  return std::min({ mesh.vertices[f[0]].z(),
                    mesh.vertices[f[1]].z(),
                    mesh.vertices[f[2]].z() });
}
std::pair<double, double>
widths(const std::vector<Vec3>& points)
{
  if (points.size() < 2)
    return { 0, 0 };
  Vec2 mean = Vec2::Zero();
  for (const auto& v : points)
    mean += v.head<2>();
  mean /= double(points.size());
  Eigen::Matrix2d covariance = Eigen::Matrix2d::Zero();
  for (const auto& v : points) {
    const Vec2 q = v.head<2>() - mean;
    covariance += q * q.transpose();
  }
  Eigen::SelfAdjointEigenSolver<Eigen::Matrix2d> eigen(covariance);
  const auto basis = eigen.eigenvectors();
  Vec2 low = Vec2::Constant(std::numeric_limits<double>::infinity()),
       high = -low;
  for (const auto& v : points) {
    const Vec2 q = basis.transpose() * (v.head<2>() - mean);
    low = low.cwiseMin(q);
    high = high.cwiseMax(q);
  }
  const auto extent = high - low;
  return { std::max(extent.x(), extent.y()), std::min(extent.x(), extent.y()) };
}
bool
solid_transition(const Mesh& mesh,
                 const SpatialQueries& spatial,
                 uint32_t face,
                 const Vec3& p,
                 double target,
                 double remaining,
                 double& cost)
{
  if (!mesh.watertight || !mesh.orientation_positive || remaining <= 0)
    return false;
  Vec3 inward = mesh.centers[face] - p;
  inward /= std::max(inward.norm(), 1e-20);
  for (double epsilon : { 1e-5, 1e-4 })
    for (int variant = 0; variant < 2; ++variant) {
      const Vec3 tangent = variant ? Vec3(inward * epsilon) : Vec3::Zero();
      const Vec3 q = p + tangent - mesh.normals[face] * epsilon;
      cost = (q - p).head<2>().norm();
      if (cost > remaining || q.z() < target || !spatial.inside(q) ||
          !spatial.inside(Vec3(q.x(), q.y(), target)))
        continue;
      bool crossing = false;
      for (const auto& hit : spatial.ray_hits(q, Vec3(0, 0, -1)))
        if (q.z() - hit.first > target + 1e-9 && hit.first > 1e-9) {
          crossing = true;
          break;
        }
      if (!crossing)
        return true;
    }
  return false;
}
bool
slope_face(const Mesh& mesh,
           uint32_t face,
           double h,
           double limit,
           const SpatialQueries& spatial,
           const Json& cfg,
           const Interrupt& stop,
           size_t& work,
           double& maximum)
{
  const auto& n = mesh.normals[face];
  const double lateral = n.head<2>().norm();
  if (n.z() >= 0 || lateral < 1e-9 || h * (-n.z()) / lateral > limit + 1e-8)
    return false;
  const auto& f = mesh.faces[face];
  std::array<Vec3, 4> samples = {
    mesh.centers[face],
    mesh.vertices[f[0]] * .999 + mesh.centers[face] * .001,
    mesh.vertices[f[1]] * .999 + mesh.centers[face] * .001,
    mesh.vertices[f[2]] * .999 + mesh.centers[face] * .001
  };
  for (const auto& start : samples) {
    Vec3 point = start;
    uint32_t current = face;
    const double target = start.z() - h;
    double travel = 0, rise = 0;
    const Vec2 heading = -n.head<2>() / lateral;
    bool passed = false;
    for (size_t step = 0; step < 128; ++step) {
      stop.check();
      if (++work > 100000)
        return false;
      const auto& normal = mesh.normals[current];
      const double nz = normal.z(), xy = normal.head<2>().norm();
      const bool blocked =
        nz > 1e-7 || xy < 1e-9 ||
        std::abs(nz) >= 1e-9 && -normal.head<2>().dot(heading) / nz >= -1e-10;
      if (blocked) {
        double cost = 0;
        if (solid_transition(
              mesh, spatial, current, point, target, limit - travel, cost)) {
          travel += cost;
          maximum = std::max(maximum, travel);
          passed = true;
          break;
        }
        if (nz >= -1e-9)
          return false;
      }
      Vec3 direction;
      if (!blocked && std::abs(nz) < 1e-9)
        direction = Vec3(0, 0, -1);
      else {
        const double dz = -normal.head<2>().dot(heading) / nz;
        if (!blocked && dz >= -1e-10)
          return false;
        direction = Vec3(heading.x(), heading.y(), dz);
      }
      const auto& triangle = mesh.faces[current];
      const auto& a = mesh.vertices[triangle[0]];
      Eigen::Matrix<double, 3, 2> matrix;
      matrix.col(0) = mesh.vertices[triangle[1]] - a;
      matrix.col(1) = mesh.vertices[triangle[2]] - a;
      const auto solve = matrix.colPivHouseholderQr();
      const Vec2 uv = solve.solve(point - a), delta = solve.solve(direction);
      const Vec3 bary(1 - uv.sum(), uv.x(), uv.y()),
        db(-delta.sum(), delta.x(), delta.y());
      int edge = -1;
      double distance = std::numeric_limits<double>::infinity();
      for (int k = 0; k < 3; ++k)
        if (db[k] < -1e-10) {
          const double t = -bary[k] / db[k];
          if (t >= -1e-7 && t < distance) {
            edge = k;
            distance = std::max(0., t);
          }
        }
      const double needed = direction.z() < -1e-12
                              ? (point.z() - target) / (-direction.z())
                              : std::numeric_limits<double>::infinity();
      if (needed <= distance + 1e-8 && std::isfinite(needed)) {
        travel += needed * direction.head<2>().norm();
        maximum = std::max(maximum, travel);
        passed = travel <= limit + 1e-8;
        break;
      }
      if (edge < 0 || !std::isfinite(distance))
        return false;
      const uint32_t va = triangle[(edge + 1) % 3],
                     vb = triangle[(edge + 2) % 3];
      uint32_t neighbor = uint32_t(-1);
      for (auto other : mesh.adjacent[current]) {
        const auto& tri = mesh.faces[other];
        bool has_a = false, has_b = false;
        for (int k = 0; k < 3; ++k) {
          has_a |= tri[k] == va;
          has_b |= tri[k] == vb;
        }
        if (has_a && has_b) {
          neighbor = other;
          break;
        }
      }
      if (neighbor == uint32_t(-1))
        return false;
      travel += distance * direction.head<2>().norm();
      rise += std::max(0., distance * direction.z());
      if (travel > limit + 1e-8 ||
          rise > num(cfg, "local_slope_transition_max_rise_mm", .001) + 1e-9)
        return false;
      point += distance * direction;
      current = neighbor;
    }
    if (!passed)
      return false;
  }
  return true;
}
}
FilterResult
local_slope_filter(const Mesh& mesh,
                   const Region& region,
                   const Json& cfg,
                   const Json& context,
                   const SpatialQueries& spatial,
                   LayerSections& sections,
                   const Interrupt& stop)
{
  FilterResult out;
  if (!cfg.value("local_slope_filter_enabled", true))
    return out;
  const double layer = context.value("layer_height_mm", .2);
  double limit = num(cfg, "local_slope_max_layer_reach_mm", .65);
  if (cfg.value("local_slope_large_guard_enabled", true) &&
      region.area >= num(cfg, "local_slope_large_area_mm2", 6))
    limit =
      std::min(limit, layer * num(cfg, "local_slope_large_reach_per_layer", 2));
  size_t work = 0;
  double maximum = 0;
  std::vector<uint32_t> slope_candidates;
  slope_candidates.reserve(region.faces.size());
  for (auto f : region.faces)
    if (slope_face(mesh, f, layer, limit, spatial, cfg, stop, work, maximum))
      out.safe_faces.push_back(f);
    else {
      const auto& n=mesh.normals[f];const double lateral=n.head<2>().norm();
      if(n.z()<0 && lateral>1e-9 && layer*(-n.z())/lateral<=limit+1e-8)slope_candidates.push_back(f);
    }
  size_t layer_supported_faces=0;
  if(cfg.value("local_slope_layer_fallback_enabled",true)) {
    auto limited=cfg;limited["local_slope_max_layer_reach_mm"]=limit;
    // Do not let adjoining flat faces veto a slope-only lower-layer proof.
    // Group the rejected eligible faces using ORIGINAL shared-edge topology.
    for(const auto& group:connected_regions_sparse(mesh,std::move(slope_candidates),region.kind,stop)){
      const auto checked=slope_layer_filter(mesh,group,limited,context,sections,stop);
      layer_supported_faces+=checked.safe_faces.size();out.safe_faces.insert(out.safe_faces.end(),checked.safe_faces.begin(),checked.safe_faces.end());
    }
  }
  out.evidence = { { "method", "per_face_continuous_descent" },
                   { "checked_paths", work },
                   { "max_reach_mm", maximum },
                   { "reach_limit_mm", limit },
                   { "safe_faces", out.safe_faces.size() },
                    { "actual_layer_supported_faces", layer_supported_faces },
                   { "attachment_source", "original_mesh_shared_edges" } };
  return out;
}
Json
tip_shape(const Mesh& mesh,
          const Region& region,
          double layer,
          const Json& cfg,
          const Interrupt& stop)
{
  std::set<uint32_t> ids;
  for (auto f : region.faces)
    for (int k = 0; k < 3; ++k)
      ids.insert(mesh.faces[f][k]);
  double low = std::numeric_limits<double>::infinity(), high = -low;
  for (auto id : ids) {
    low = std::min(low, mesh.vertices[id].z());
    high = std::max(high, mesh.vertices[id].z());
  }
  const double prominence = high - low, band = std::max(layer, .2 * prominence);
  std::vector<Vec3> bottom, shoulder;
  for (auto id : ids) {
    const auto& v = mesh.vertices[id];
    if (v.z() <= low + band + 1e-9)
      bottom.push_back(v);
    if (v.z() >= high - band - 1e-9)
      shoulder.push_back(v);
  }
  const auto bw = widths(bottom), sw = widths(shoulder);
  const double bottom_scale = std::hypot(bw.first, bw.second),
               shoulder_scale = std::hypot(sw.first, sw.second);
  const double minimum_drop =
                 num(cfg, "minimum_tip_local_minimum_drop_layers", .5) *
                 std::max(layer, 1e-6),
               maximum_drop =
                 num(cfg, "maximum_tip_missing_side_descent_layers", .5) *
                 std::max(layer, 1e-6),
               tolerance = std::max(1e-6, .05 * std::max(layer, 1e-6));
  std::set<uint32_t> visited, boundary;
  std::deque<uint32_t> queue;
  for (auto id : ids)
    if (mesh.vertices[id].z() <= low + tolerance) {
      visited.insert(id);
      queue.push_back(id);
    }
  const size_t exact = visited.size();
  size_t lower_count = 0;
  bool descended = false;
  double lowest = low;
  while (!queue.empty()) {
    stop.check();
    const auto id = queue.front();
    queue.pop_front();
    for (auto next : mesh.vertex_neighbors[id]) {
      const double z = mesh.vertices[next].z();
      lowest = std::min(lowest, z);
      if (z < low - tolerance)
        ++lower_count;
      if (z < low - maximum_drop - tolerance) {
        descended = true;
        continue;
      }
      if (z <= low + minimum_drop + tolerance) {
        if (visited.insert(next).second)
          queue.push_back(next);
      } else
        boundary.insert(next);
    }
  }
  double boundary_min = low;
  if (!boundary.empty()) {
    boundary_min = std::numeric_limits<double>::infinity();
    for (auto id : boundary)
      boundary_min = std::min(boundary_min, mesh.vertices[id].z());
  }
  const double local_drop = std::max(0., boundary_min - lowest),
               missing = std::max(0., low - lowest);
  bool interior = exact && !descended && missing <= maximum_drop &&
                  !boundary.empty() && local_drop >= minimum_drop;
  if (cfg.value("tip_bed_basin_filter_enabled", true) &&
      lowest <= mesh.lower.z() + num(cfg, "bed_contact_band_mm", .3) + 1e-8)
    interior = false;
  double length = 0, attached = 0;
  for (auto id : mesh.region_edges(region.faces, true, stop)) {
    const auto& edge = mesh.edges[id];
    const double l = (mesh.vertices[edge.a] - mesh.vertices[edge.b]).norm();
    length += l;
    if ((mesh.vertices[edge.a].z() + mesh.vertices[edge.b].z()) * .5 >=
        low + .6 * prominence)
      attached += l;
  }
  return { { "tip_prominence_mm", prominence },
           { "tip_taper_ratio",
             shoulder_scale > 1e-9 ? bottom_scale / shoulder_scale : 1. },
           { "tip_bottom_linearity",
             bw.first <= 1e-9 ? 0. : 1. - bw.second / bw.first },
           { "tip_bottom_minor_width_mm", bw.second },
           { "tip_shoulder_minor_width_mm", sw.second },
           { "tip_top_attachment_share", attached / std::max(length, 1e-12) },
           { "tip_lowest_is_interior", interior },
           { "tip_full_mesh_lowest_z_mm", lowest },
           { "tip_local_minimum_drop_mm", local_drop },
           { "tip_missing_side_descent_mm", missing },
           { "tip_local_basin_vertex_count", visited.size() },
           { "tip_lower_neighbor_count", lower_count } };
}
FilterResult
internal_face_filter(const Mesh& mesh,
                     const Region& region,
                     const Json& cfg,
                     const SpatialQueries& spatial,
                     const Interrupt& stop)
{
  FilterResult out;
  out.evidence = { { "method", "signed_vertical_union" } };
  if (!cfg.value("residual_internal_enabled", true) || !mesh.watertight ||
      !mesh.orientation_positive ||
      region.faces.size() >
        size_t(num(cfg, "residual_internal_max_faces", 256)))
    return out;
  const std::array<Vec3, 4> bary = { Vec3(1. / 3, 1. / 3, 1. / 3),
                                     Vec3(.6, .2, .2),
                                     Vec3(.2, .6, .2),
                                     Vec3(.2, .2, .6) };
  const double epsilon = num(cfg, "residual_internal_z_epsilon_mm", 1e-5);
  for (auto face : region.faces) {
    stop.check();
    bool internal = true;
    const auto& f = mesh.faces[face];
    for (const auto& weights : bary) {
      const Vec3 point = weights[0] * mesh.vertices[f[0]] +
                         weights[1] * mesh.vertices[f[1]] +
                         weights[2] * mesh.vertices[f[2]];
      const Vec3 origin(point.x(), point.y(), mesh.lower.z() - 1.);
      const auto hits = spatial.ray_hits(origin, Vec3(0, 0, 1));
      int winding = 0;
      bool found = false, inside = false;
      for (size_t i = 0; i < hits.size();) {
        const double distance = hits[i].first;
        bool positive = false, negative = false, grazing = false,
             contains = false;
        do {
          const auto fid = hits[i].second;
          const double nz = mesh.normals[fid].z();
          positive |= nz > 0;
          negative |= nz < 0;
          grazing |= std::abs(nz) < 1e-7;
          contains |= fid == face;
          ++i;
        } while (i < hits.size() && hits[i].first - distance <= epsilon);
        if (grazing || positive == negative) {
          internal = false;
          break;
        }
        const int after = winding + (negative ? 1 : -1);
        if (contains) {
          found = true;
          inside = winding > 0 && after > 0;
        }
        if (after < 0) {
          internal = false;
          break;
        }
        winding = after;
      }
      if (!found || !inside || winding != 0) {
        internal = false;
        break;
      }
    }
    if (internal)
      out.safe_faces.push_back(face);
  }
  out.evidence["safe_faces"] = out.safe_faces.size();
  return out;
}
FilterResult
narrow_side_filter(const Mesh& mesh,
                   const Region& region,
                   const Json& cfg,
                   LayerSections& sections,
                   const Interrupt& stop)
{
  FilterResult result;
  result.evidence = { { "thin_supported", false },
                      { "method",
                        "distributed_boundary_single_side_narrow_strip" } };
  if (!cfg.value("narrow_side_overhang_enabled", true) ||
      region.faces.size() > 2048)
    return result;
  const double limit = num(cfg, "narrow_side_overhang_max_width_mm", 1.);
  if (limit <= 0)
    return result;
  const auto original = sections.projection(region.faces);
  if (original.empty() || LayerSections::area(original) <= 1e-10)
    return result;
  auto coverage = [&](const std::vector<uint32_t>& members,
                      double ceiling,
                      bool constrain_ceiling) -> bool {
    stop.check();
    auto sorted_members = members;
    std::sort(sorted_members.begin(), sorted_members.end());
    Paths anchors;
    std::vector<std::pair<Vec2, Vec2>> segments;
    for (auto id : mesh.region_edges(members, true, stop)) {
      const auto& e = mesh.edges[id];
      if (e.faces.size() != 2) continue;
      const auto other = std::binary_search(sorted_members.begin(), sorted_members.end(), e.faces[0]) ? e.faces[1] : e.faces[0];
      const double z = min_z(mesh, other);
      if (z >=
            std::min(mesh.vertices[e.a].z(), mesh.vertices[e.b].z()) - 1e-6 ||
          constrain_ceiling && z >= ceiling - 1e-6)
        continue;
      const Vec2 a = mesh.vertices[e.a].head<2>(),
                 b = mesh.vertices[e.b].head<2>();
      if ((b - a).norm() <= 1e-9)
        continue;
      anchors.push_back({ { a.x(), a.y() }, { b.x(), b.y() } });
      segments.emplace_back(a, b);
    }
    if (anchors.empty())
      return false;
    // Exact necessary-distance rejection before polygon offsets. A vertex
    // farther than the permitted reach from EVERY real attachment cannot be
    // covered by the attachment buffer, irrespective of tessellation.
    const double distance_ceiling=limit+num(cfg,"narrow_side_distance_tolerance_mm",.01);
    std::set<uint32_t> distance_vertices;for(auto f:members)for(int k=0;k<3;++k)distance_vertices.insert(mesh.faces[f][k]);
    size_t distance_work=0;
    for(auto vertex:distance_vertices){stop.check();const Vec2 p=mesh.vertices[vertex].head<2>();double minimum=std::numeric_limits<double>::infinity();
      for(const auto& segment:segments){const Vec2 d=segment.second-segment.first;const double t=std::clamp((p-segment.first).dot(d)/d.squaredNorm(),0.,1.);minimum=std::min(minimum,(p-segment.first-t*d).squaredNorm());if(minimum<=distance_ceiling*distance_ceiling)break;if(++distance_work>2000000)break;}
      if(distance_work>2000000)break;
      if(minimum>std::pow(distance_ceiling+1e-7,2))return false;
    }
    const auto target = sections.projection(members);
    const auto buffered = stroke_anchors(anchors,limit,stop);
    const double missing =
      LayerSections::area(LayerSections::subtract(target, buffered));
    const double allowed = std::max(
      1e-9,
      std::min(num(cfg, "narrow_side_coverage_area_tolerance_mm2", .001),
               LayerSections::area(target) *
                 num(cfg, "narrow_side_coverage_relative_tolerance", .001)));
    if (missing > allowed)
      return false;
    const double tolerance = num(cfg, "narrow_side_distance_tolerance_mm", .01),
                 distance_limit = limit + tolerance;
    const auto expanded = stroke_anchors(anchors,distance_limit,stop);
    if (LayerSections::area(LayerSections::subtract(target, expanded)) > 1e-10)
      return false;
    std::vector<Vec2> samples;
    std::set<uint32_t> vertices;
    for (auto face : members) {
      samples.push_back(mesh.centers[face].head<2>());
      for (int k = 0; k < 3; ++k)
        vertices.insert(mesh.faces[face][k]);
    }
    for (auto v : vertices)
      samples.push_back(mesh.vertices[v].head<2>());
    const auto visible = LayerSections::expand(target, 1e-7);
    for (const auto& sample : samples) {
      stop.check();
      bool found = false;
      for (const auto& segment : segments) {
        const Vec2 delta = segment.second - segment.first;
        const double t = std::clamp(
          (sample - segment.first).dot(delta) / delta.squaredNorm(), 0., 1.);
        const std::array<Vec2, 4> choices = { segment.first + t * delta,
                                              segment.first,
                                              segment.second,
                                              (segment.first + segment.second) *
                                                .5 };
        for (const auto& q : choices) {
          const double length = (q - sample).norm();
          if (length > distance_limit)
            continue;
          if (length <= 1e-8) {
            found = true;
            break;
          }
          Clipper2Lib::ClipperD clipper(7);
          clipper.AddOpenSubject(
            Paths{ { { sample.x(), sample.y() }, { q.x(), q.y() } } });
          clipper.AddClip(visible);
          Paths closed, open;
          clipper.Execute(Clipper2Lib::ClipType::Intersection,
                          Clipper2Lib::FillRule::NonZero,
                          closed,
                          open);
          double covered = 0;
          for (const auto& path : open)
            for (size_t i = 1; i < path.size(); ++i)
              covered += std::hypot(path[i].x - path[i - 1].x,
                                    path[i].y - path[i - 1].y);
          if (covered >= length - 1e-6) {
            found = true;
            break;
          }
        }
        if (found)
          break;
      }
      if (!found)
        return false;
    }
    result.evidence.update(
      { { "thin_supported", true },
        { "uncovered_projection_area_mm2", missing },
        { "coverage_area_tolerance_mm2", allowed },
        { "descending_attachment_edge_count", anchors.size() },
        { "max_width_mm", limit } });
    return true;
  };
  double ceiling = std::numeric_limits<double>::infinity();
  for (auto f : region.faces)
    ceiling = std::min(ceiling, min_z(mesh, f));
  if (coverage(region.faces, ceiling, false)) {
    result.safe_faces = region.faces;
    return result;
  }
  auto members = region.faces;
  std::set<uint32_t> member_set(members.begin(), members.end());
  const auto envelope = LayerSections::expand(original, limit);
  const size_t rings =
                 size_t(num(cfg, "narrow_side_local_connection_rings", 3)),
               budget = size_t(
                 num(cfg, "narrow_side_local_connection_face_limit", 256));
  size_t added = 0;
  for (size_t ring = 0; ring < rings; ++ring) {
    stop.check();
    std::set<uint32_t> candidates;
    for (auto f : members)
      for (auto next : mesh.adjacent[f])
        if (!member_set.count(next))
          candidates.insert(next);
    std::vector<uint32_t> accept;
    for (auto f : candidates) {
      double high = -std::numeric_limits<double>::infinity();
      for (int k = 0; k < 3; ++k)
        high = std::max(high, mesh.vertices[mesh.faces[f][k]].z());
      if (high >
          ceiling + num(cfg, "narrow_side_local_connection_rise_mm", .2) + 1e-6)
        continue;
      const auto triangle = sections.projection({ f });
      if (triangle.empty() || LayerSections::area(LayerSections::subtract(
                                triangle, envelope)) > 1e-10)
        continue;
      accept.push_back(f);
    }
    if (accept.empty() || added + accept.size() > budget ||
        members.size() + accept.size() > 2048)
      return result;
    added += accept.size();
    for (auto f : accept)
      if (member_set.insert(f).second)
        members.push_back(f);
    if (coverage(members, ceiling, true)) {
      result.safe_faces = region.faces;
      result.evidence.update(
        { { "method", "local_connected_single_side_narrow_strip" },
          { "local_connection_added_faces", added },
          { "local_connection_rings", ring + 1 },
          { "coverage_includes_transition_faces", true } });
      return result;
    }
  }
  return result;
}
}
}
