#include "parameter_recommendation/Geometry.hpp"
#include <algorithm>
#include <deque>
#include <map>
#include <limits>
#include <numeric>
#include <set>

namespace Creality {
namespace ParameterRecommendation {
namespace {
constexpr double Pi = 3.14159265358979323846;
struct Segment
{
  Vec3 a, b;
  uint32_t u, v;
  bool fixed = false;
};
using Interval = std::pair<double, double>;
std::vector<Segment>
edges(const Mesh& mesh,
      const Region& region,
      const Json& cfg,
      bool boundary_only,
      const Interrupt& stop)
{
  auto members = region.faces;
  std::sort(members.begin(), members.end());
  std::vector<Segment> result;
  for (auto id : mesh.region_edges(region.faces, boundary_only, stop)) {
    const auto& e = mesh.edges[id];
    size_t count = 0;
    uint32_t local = 0, other = 0;
    for (auto f : e.faces) {
      if (std::binary_search(members.begin(), members.end(), f)) {
        ++count;
        local = f;
      } else
        other = f;
    }
    if (!count || boundary_only && count != 1)
      continue;
    Segment value{ mesh.vertices[e.a], mesh.vertices[e.b], e.a, e.b, false };
    if (count == 1 && e.faces.size() == 2) {
      const auto& face = mesh.faces[other];
      const double z = std::min({ mesh.vertices[face[0]].z(),
                                  mesh.vertices[face[1]].z(),
                                  mesh.vertices[face[2]].z() });
      const double angle =
        std::acos(
          std::clamp(mesh.normals[local].dot(mesh.normals[other]), -1., 1.)) *
        180 / Pi;
      value.fixed =
        mesh.normals[local].dot(mesh.centers[other] - mesh.centers[local]) >
          1e-9 &&
        angle >= cfg.value("bridge_min_concave_dihedral_deg", 30.) &&
        z < (value.a.z() + value.b.z()) * .5 -
              cfg.value("bridge_same_height_tolerance_mm", .05);
    }
    result.push_back(value);
  }
  return result;
}
Paths
rotate(const Paths& paths, double angle)
{
  Paths out = paths;
  const double c = std::cos(angle), s = std::sin(angle);
  for (auto& path : out)
    for (auto& p : path) {
      const double x = p.x, y = p.y;
      p.x = c * x + s * y;
      p.y = -s * x + c * y;
    }
  return out;
}
std::vector<Interval>
scan(const Paths& paths, double y)
{
  std::vector<double> hits;
  for (const auto& path : paths)
    for (size_t i = 0; i < path.size(); ++i) {
      const auto& a = path[i];
      const auto& b = path[(i + 1) % path.size()];
      if ((a.y <= y && b.y > y) || (b.y <= y && a.y > y))
        hits.push_back(a.x + (y - a.y) * (b.x - a.x) / (b.y - a.y));
    }
  std::sort(hits.begin(), hits.end());
  if (hits.size() % 2)
    throw std::runtime_error("Invalid bridge scan parity");
  std::vector<Interval> out;
  for (size_t i = 0; i < hits.size(); i += 2)
    if (hits[i + 1] - hits[i] > 1e-9)
      out.emplace_back(hits[i], hits[i + 1]);
  return out;
}
void
unique_levels(std::vector<double>& values)
{
  std::sort(values.begin(), values.end());
  values.erase(
    std::unique(values.begin(),
                values.end(),
                [](double a, double b) { return std::abs(a - b) < 1e-9; }),
    values.end());
}
struct Cover
{
  Paths region, core;
  Json evidence = Json::object();
  bool verified = true;
};
Cover
local_cover(const Mesh& mesh,
            const Region& region,
            const Json& cfg,
            LayerSections& sections,
            const Interrupt& stop)
{
  Cover out;
  out.evidence = { { "method", "original_edge_multidirection_bridge_cover" },
                   { "is_bridge", false } };
  if (region.faces.empty() || region.faces.size() > 2048)
    return out;
  auto boundary = edges(mesh, region, cfg, true, stop);
  if (boundary.size() < 3 || boundary.size() > 2048)
    return out;
  std::map<uint32_t, std::vector<size_t>> incident;
  for (size_t i = 0; i < boundary.size(); ++i) {
    incident[boundary[i].u].push_back(i);
    incident[boundary[i].v].push_back(i);
  }
  for (const auto& row : incident)
    if (row.second.size() != 2)
      return out;
  // Each original connected attachment chain must have finite length.
  const double minimum = cfg.value("bridge_min_fixed_end_length_mm", .8);
  std::set<size_t> unseen;
  for (size_t i = 0; i < boundary.size(); ++i)
    if (boundary[i].fixed)
      unseen.insert(i);
  while (!unseen.empty()) {
    std::vector<size_t> chain;
    std::deque<size_t> queue{ *unseen.begin() };
    unseen.erase(queue.front());
    double length = 0;
    while (!queue.empty()) {
      auto i = queue.front();
      queue.pop_front();
      chain.push_back(i);
      length += (boundary[i].b - boundary[i].a).head<2>().norm();
      for (auto v : { boundary[i].u, boundary[i].v })
        for (auto n : incident[v])
          if (unseen.erase(n))
            queue.push_back(n);
    }
    if (length < minimum)
      for (auto i : chain)
        boundary[i].fixed = false;
  }
  if (std::count_if(boundary.begin(), boundary.end(), [](const auto& e) {
        return e.fixed;
      }) < 2)
    return out;
  out.region = sections.projection(region.faces);
  if (out.region.empty())
    return out;
  // Free inner rims may never be filled by a union of directional proofs.
  for (const auto& path : out.region)
    if (Clipper2Lib::Area(path) < 0)
      for (const auto& e : boundary)
        if (!e.fixed) {
          const Vec2 p = (e.a + e.b).head<2>() * .5;
          for (size_t i = 0; i < path.size(); ++i) {
            const Vec2 a(path[i].x, path[i].y),
              b(path[(i + 1) % path.size()].x, path[(i + 1) % path.size()].y),
              d = b - a;
            const double t = std::clamp(
              (p - a).dot(d) / std::max(d.squaredNorm(), 1e-30), 0., 1.);
            if ((p - a - t * d).norm() < 1e-7)
              return out;
          }
        }
  double low = 1e300, high = -low;
  for (auto f : region.faces)
    for (int k = 0; k < 3; ++k) {
      low = std::min(low, mesh.vertices[mesh.faces[f][k]].z());
      high = std::max(high, mesh.vertices[mesh.faces[f][k]].z());
    }
  const bool height_check =
    high - low > cfg.value("bridge_same_height_tolerance_mm", .05);
  const auto path_edges =
    height_check ? edges(mesh, region, cfg, false, stop) : boundary;
  if (height_check) {
    long double sum = 0;
    double perimeter = 0;
    size_t vertices = 0;
    for (auto f : region.faces) {
      stop.check();
      const Vec2 a = mesh.vertices[mesh.faces[f][0]].head<2>(),
                 b = mesh.vertices[mesh.faces[f][1]].head<2>(),
                 c = mesh.vertices[mesh.faces[f][2]].head<2>();
      const Vec2 ab = b - a, ac = c - a;
      sum += std::abs(static_cast<long double>(ab.x()) * ac.y() -
                      static_cast<long double>(ab.y()) * ac.x()) * .5L;
      perimeter += ab.norm() + (c - b).norm() + ac.norm();
      vertices += 3;
    }
    for (const auto& path : out.region) {
      stop.check();
      perimeter += Clipper2Lib::Length(path, true);
      vertices += path.size();
    }
    // Clipper quantizes both source projections and resulting contours on
    // the existing 1e-7 mm grid. A fixed area epsilon has the wrong scale:
    // bound the swept area by vertex displacement times contour length.
    constexpr double displacement = 0.7071067811865475244e-7;
    const double rounding_bound =
      displacement * perimeter + vertices * displacement * displacement +
      64 * std::numeric_limits<double>::epsilon() *
        std::max(1., static_cast<double>(sum));
    const double overlap = static_cast<double>(sum) - LayerSections::area(out.region);
    out.evidence["projected_overlap_mm2"] = overlap;
    out.evidence["projection_rounding_bound_mm2"] = rounding_bound;
    if (overlap > rounding_bound) {
      out.evidence["reason"] = "projected_overlap_exceeds_grid_rounding_bound";
      return out;
    }
  }
  std::vector<double> directions;
  const int count = cfg.value("bridge_direction_count", 12);
  for (int i = 0; i < count; ++i)
    directions.push_back(Pi * i / count);
  for (const auto& e : boundary)
    if (!e.fixed) {
      auto d = (e.b - e.a).head<2>();
      if (d.norm() > 1e-9) {
        double a = std::fmod(std::atan2(d.y(), d.x()) + Pi, Pi);
        directions.push_back(a);
      }
    }
  unique_levels(directions);
  if (directions.size() > 76)
    directions.resize(76);
  size_t work = 0;
  double maximum = 0;
  for (double angle : directions) {
    stop.check();
    const Vec2 d(std::cos(angle), std::sin(angle)), n(-d.y(), d.x());
    std::vector<double> levels;
    for (const auto& e : path_edges) {
      levels.push_back(e.a.head<2>().dot(n));
      levels.push_back(e.b.head<2>().dot(n));
    }
    unique_levels(levels);
    Paths chunks;
    for (size_t band = 1; band < levels.size(); ++band) {
      stop.check();
      const double lo = levels[band - 1], hi = levels[band],
                   mid = (lo + hi) * .5;
      if (hi - lo < 1e-9)
        continue;
      struct Hit
      {
        size_t edge;
        double mid, lower, upper;
      };
      std::vector<Hit> hits;
      for (size_t i = 0; i < boundary.size(); ++i) {
        const auto& e = boundary[i];
        const double a = e.a.head<2>().dot(n), b = e.b.head<2>().dot(n);
        if (std::min(a, b) >= mid || std::max(a, b) <= mid)
          continue;
        auto x = [&](double y) {
          return e.a.head<2>().dot(d) +
                 (y - a) / (b - a) * (e.b - e.a).head<2>().dot(d);
        };
        hits.push_back({ i, x(mid), x(lo), x(hi) });
      }
      std::sort(hits.begin(), hits.end(), [](const auto& a, const auto& b) {
        return a.mid < b.mid;
      });
      if (hits.size() % 2)
        continue;
      for (size_t i = 0; i < hits.size(); i += 2) {
        const auto& l = hits[i];
        const auto& r = hits[i + 1];
        const double span = std::max(r.lower - l.lower, r.upper - l.upper);
        if (!boundary[l.edge].fixed || !boundary[r.edge].fixed ||
            span <= 1e-9 || span > cfg.value("bridge_max_span_mm", 20.) + 1e-8)
          continue;
        bool valid = true;
        // Every source-mesh interior crossing on both limiting rays
        // participates in the height proof. Endpoints alone miss ridges.
        if (height_check)
          for (int side = 0; side < 2; ++side) {
            double minz = 1e300, maxz = -minz;
            size_t countz = 0;
            const double y = side ? hi : lo, left = side ? l.upper : l.lower,
                         right = side ? r.upper : r.lower;
            for (const auto& e : path_edges) {
              if ((++work & 255) == 0)
                stop.check();
              const double a = e.a.head<2>().dot(n), b = e.b.head<2>().dot(n);
              if (std::min(a, b) >= mid || std::max(a, b) <= mid)
                continue;
              const double t = (y - a) / (b - a);
              const Vec3 p = e.a + t * (e.b - e.a);
              const double x = p.head<2>().dot(d);
              if (x >= left - 1e-8 && x <= right + 1e-8) {
                minz = std::min(minz, p.z());
                maxz = std::max(maxz, p.z());
                ++countz;
              }
            }
            if (countz < 2 ||
                maxz - minz >
                  cfg.value("bridge_same_height_tolerance_mm", .05) + 1e-8)
              valid = false;
          }
        if (!valid)
          continue;
        Clipper2Lib::PathD polygon;
        for (const auto& p : { Vec2(d * l.lower + n * lo),
                               Vec2(d * r.lower + n * lo),
                               Vec2(d * r.upper + n * hi),
                               Vec2(d * l.upper + n * hi) })
          polygon.emplace_back(p.x(), p.y());
        if (std::abs(Clipper2Lib::Area(polygon)) > 1e-12) {
          if (Clipper2Lib::Area(polygon) < 0)
            std::reverse(polygon.begin(), polygon.end());
          chunks.push_back(std::move(polygon));
          maximum = std::max(maximum, span);
        }
      }
    }
    if (!chunks.empty()) {
      auto core = LayerSections::intersect(
        Clipper2Lib::Union(chunks, Clipper2Lib::FillRule::NonZero, 7),
        out.region);
      out.core.insert(out.core.end(), core.begin(), core.end());
      out.core =
        Clipper2Lib::Union(out.core, Clipper2Lib::FillRule::NonZero, 7);
    }
    if (!out.core.empty() && LayerSections::area(LayerSections::subtract(
                               out.region, out.core)) <= 1e-7)
      break;
    if (!out.verified)
      break;
  }
  out.evidence.update(
    { { "is_bridge",
        !out.core.empty() && LayerSections::area(LayerSections::subtract(
                               out.region, out.core)) <= 1e-7 },
      { "span_mm", maximum },
      { "path_height_checked", height_check },
      { "minimum_anchor_length_mm", minimum },
      { "anchor_source", "original_descending_concave_shared_edges" },
      { "core_area_mm2", LayerSections::area(out.core) },
      { "residual_area_mm2",
        LayerSections::area(LayerSections::subtract(out.region, out.core)) } });
  return out;
}
}
FilterResult
bridge_cover_filter(const Mesh& mesh,
                    const Region& region,
                    const Json& cfg,
                    LayerSections& sections,
                    const Interrupt& stop)
{
  FilterResult out;
  if (!cfg.value("bridge_local_span_enabled", true))
    return out;
  const auto cover = local_cover(mesh, region, cfg, sections, stop);
  out.evidence = cover.evidence;
  // A budgeted proof cannot certify a complete negative. Completed cores are
  // still usable later by the exact planar residual partition.
  out.verified = cover.verified;
  if (cover.evidence.value("is_bridge", false))
    out.safe_faces = region.faces;
  return out;
}
Json
bridge_partial_partition(const Mesh& mesh,
                         const Region& region,
                         const Json& cfg,
                         LayerSections& sections,
                         const Interrupt& stop)
{
  if (region.kind != "near_horizontal" || region.suspended_start ||
      !cfg.value("bridge_local_span_enabled", true))
    return Json();
  double low = 1e300, high = -low;
  for (auto f : region.faces) {
    if (mesh.normals[f].z() > -1 + 1e-8)
      return Json();
    for (int k = 0; k < 3; ++k) {
      low = std::min(low, mesh.vertices[mesh.faces[f][k]].z());
      high = std::max(high, mesh.vertices[mesh.faces[f][k]].z());
    }
  }
  if (high - low > 1e-8)
    return Json();
  const auto cover = local_cover(mesh, region, cfg, sections, stop);
  if (!cover.verified)
    throw std::runtime_error("Planar bridge partition could not be verified");
  if (cover.core.empty())
    return Json();
  const auto residual = LayerSections::subtract(cover.region, cover.core);
  double retained = 0, micro = 0;
  Json pieces = Json::array();
  // Clipper output has positive exterior loops and negative holes. Attach
  // each hole to its containing exterior before applying the area floor.
  for (const auto& outer : residual)
    if (Clipper2Lib::Area(outer) > 0) {
      const auto component = LayerSections::intersect(residual, Paths{ outer });
      const double area = LayerSections::area(component);
      const bool small = area < cfg.value("minimum_region_area_mm2", .5);
      (small ? micro : retained) += area;
      pieces.push_back({ { "area_mm2", area }, { "micro_filtered", small } });
    }
  return { { "source_area_mm2", region.area },
           { "core_area_mm2", LayerSections::area(cover.core) },
           { "raw_residual_area_mm2", LayerSections::area(residual) },
           { "micro_filtered_area_mm2", micro },
           { "retained_area_mm2", retained },
           { "residuals", pieces },
           { "proof", cover.evidence } };
}
FilterResult
thin_band_filter(const Mesh& mesh,
                 const Region& region,
                 const Json& cfg,
                 const Json& context,
                 LayerSections& sections,
                 const Interrupt& stop)
{
  FilterResult out;
  out.evidence = { { "method", "thin_band_lower_slice_two_sided" },
                   { "is_bridge", false } };
  if (!cfg.value("bridge_thin_band_enabled", true) || !mesh.watertight ||
      !mesh.orientation_positive ||
      region.faces.size() >
        size_t(cfg.value("bridge_thin_band_face_budget", 2048)))
    return out;
  double lo = 1e300, hi = -lo;
  for (auto f : region.faces)
    for (int k = 0; k < 3; ++k) {
      lo = std::min(lo, mesh.vertices[mesh.faces[f][k]].z());
      hi = std::max(hi, mesh.vertices[mesh.faces[f][k]].z());
    }
  const double layer = context.value("layer_height_mm", .2), plane = lo - layer;
  if (hi - lo > cfg.value("bridge_thin_band_max_layers", 2) * layer + 1e-8 ||
      plane <= mesh.lower.z())
    return out;
  try {
    sections.set_roi(region.faces,cfg.value("bridge_max_span_mm",20.)+cfg.value("bridge_thin_band_anchor_depth_mm",.1)+1.);
    const auto target = sections.projection(region.faces),
               support = sections.at(plane);
    if (target.empty() || support.empty())
      return out;
    const double maximum = cfg.value("bridge_max_span_mm", 20.),
                 anchor = cfg.value("bridge_thin_band_anchor_depth_mm", .1);
    const int directions = cfg.value("bridge_direction_count", 12);
    for (int dir = 0; dir < directions; ++dir) {
      stop.check();
      const double angle = Pi * dir / directions;
      const auto r = rotate(target, angle), s = rotate(support, angle);
      std::vector<double> levels;
      double miny = 1e300, maxy = -miny;
      for (const auto& p : r)
        for (const auto& v : p) {
          levels.push_back(v.y);
          miny = std::min(miny, v.y);
          maxy = std::max(maxy, v.y);
        }
      for (const auto& p : s)
        for (const auto& v : p)
          if (v.y >= miny && v.y <= maxy)
            levels.push_back(v.y);
      unique_levels(levels);
      bool valid = true, bridged = false;
      double longest = 0;
      for (size_t band = 1; band < levels.size() && valid; ++band)
        for (double fraction : { 1e-7, .5, 1. - 1e-7 }) {
          stop.check();
          const double y =
            levels[band - 1] + fraction * (levels[band] - levels[band - 1]);
          const auto spans = scan(s, y), regions = scan(r, y);
          auto coverage = spans;
          for (size_t j = 1; j < spans.size(); ++j) {
            const double a = spans[j - 1].second, b = spans[j].first;
            size_t intersections = 0;
            for (const auto& p : regions)
              intersections +=
                std::min(b, p.second) - std::max(a, p.first) > 1e-8;
            if (intersections == 1 && b - a <= maximum + 1e-8 &&
                std::min(spans[j - 1].second - spans[j - 1].first,
                         spans[j].second - spans[j].first) >= anchor) {
              coverage.emplace_back(a, b);
              for (const auto& p : regions)
                if (std::min(b, p.second) - std::max(a, p.first) > 1e-8) {
                  bridged = true;
                  longest = std::max(longest, b - a);
                }
            }
          }
          std::sort(coverage.begin(), coverage.end());
          for (const auto& p : regions) {
            double cursor = p.first;
            for (const auto& c : coverage) {
              if (c.second < cursor)
                continue;
              if (c.first > cursor + 1e-7)
                break;
              cursor = std::max(cursor, c.second);
            }
            if (cursor < p.second - 1e-7) {
              valid = false;
              break;
            }
          }
          if (!valid)
            break;
        }
      if (valid && bridged) {
        out.safe_faces = region.faces;
        out.evidence.update({ { "is_bridge", true },
                              { "span_mm", longest },
                              { "direction_deg", angle * 180 / Pi },
                              { "lower_slice_z_mm", plane } });
        return out;
      }
    }
  } catch (const Interrupted&) {
    throw;
  } catch (const std::exception& e) {
    out.verified = false;
    out.evidence["reason"] = e.what();
  }
  return out;
}
}
}
