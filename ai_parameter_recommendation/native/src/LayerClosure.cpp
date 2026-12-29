#include "parameter_recommendation/Geometry.hpp"
#include <Eigen/Eigenvalues>
#include <algorithm>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <tuple>

namespace Creality {
namespace ParameterRecommendation {
namespace {
using Interval = std::pair<double, double>;
constexpr double Pi = 3.14159265358979323846;
std::vector<Interval>
scan(const Paths& polygons, double y)
{
  std::vector<double> hits;
  for (const auto& path : polygons)
    for (size_t i = 0; i < path.size(); ++i) {
      const auto& a = path[i];
      const auto& b = path[(i + 1) % path.size()];
      if ((a.y <= y && b.y > y) || (b.y <= y && a.y > y))
        hits.push_back(a.x + (y - a.y) * (b.x - a.x) / (b.y - a.y));
    }
  std::sort(hits.begin(), hits.end());
  if (hits.size() % 2)
    throw std::runtime_error("Invalid polygon scanline parity");
  std::vector<Interval> result;
  for (size_t i = 0; i < hits.size(); i += 2)
    if (hits[i + 1] - hits[i] > 1e-9)
      result.emplace_back(hits[i], hits[i + 1]);
  return result;
}
class ScanlineIndex
{
  struct Edge { double ax, ay, bx, by, low, high; };
  static constexpr size_t BlockSize = 64;
  const Paths& m_paths;
  const Interrupt& m_stop;
  std::vector<Edge> m_edges;
  std::vector<double> m_block_high;
public:
  ScanlineIndex(const Paths& paths, const Interrupt& stop) : m_paths(paths), m_stop(stop)
  {
    size_t work = 0;
    for (const auto& path : paths)
      for (size_t i = 0; i < path.size(); ++i) {
        if ((work++ & 1023) == 0) stop.check();
        const auto& a = path[i]; const auto& b = path[(i + 1) % path.size()];
        if (a.y != b.y)
          m_edges.push_back({a.x,a.y,b.x,b.y,std::min(a.y,b.y),std::max(a.y,b.y)});
      }
    if (m_edges.size() <= BlockSize) return;
    std::sort(m_edges.begin(),m_edges.end(),[](const auto& a,const auto& b){return a.low < b.low;});
    for (size_t begin=0;begin<m_edges.size();begin+=BlockSize) {
      stop.check();double high=-std::numeric_limits<double>::infinity();
      for(size_t i=begin;i<std::min(begin+BlockSize,m_edges.size());++i)high=std::max(high,m_edges[i].high);
      m_block_high.push_back(high);
    }
  }
  std::vector<Interval> at(double y) const
  {
    m_stop.check();
    if(m_edges.size()<=BlockSize)return scan(m_paths,y);
    const auto end=std::upper_bound(m_edges.begin(),m_edges.end(),y,[](double value,const auto& edge){return value<edge.low;});
    std::vector<double> hits;
    for(auto it=m_edges.begin();it!=end;) {
      const size_t index=size_t(it-m_edges.begin());
      if(index%BlockSize==0) {
        m_stop.check();
        if(m_block_high[index/BlockSize]<=y){it=m_edges.begin()+std::min(index+BlockSize,size_t(end-m_edges.begin()));continue;}
      }
      const auto& e=*(it++);
      // Same crossing convention and arithmetic as the original full scan.
      if((e.ay<=y && e.by>y)||(e.by<=y && e.ay>y))
        hits.push_back(e.ax+(y-e.ay)*(e.bx-e.ax)/(e.by-e.ay));
    }
    std::sort(hits.begin(),hits.end());
    if(hits.size()%2)throw std::runtime_error("Invalid polygon scanline parity");
    std::vector<Interval> result;
    for(size_t i=0;i<hits.size();i+=2)
      if(hits[i+1]-hits[i]>1e-9)result.emplace_back(hits[i],hits[i+1]);
    return result;
  }
};
Paths
rotate(const Paths& paths, double angle)
{
  const double c = std::cos(angle), s = std::sin(angle);
  Paths result = paths;
  for (auto& p : result)
    for (auto& v : p) {
      const double x = v.x, y = v.y;
      v.x = c * x + s * y;
      v.y = -s * x + c * y;
    }
  return result;
}
std::vector<Interval>
events(const std::vector<Paths>& sources, size_t budget, bool& within_budget)
{
  std::vector<double> levels;
  for (const auto& paths : sources)
    for (const auto& p : paths)
      for (const auto& v : p)
        levels.push_back(v.y);
  std::sort(levels.begin(), levels.end());
  levels.erase(
    std::unique(levels.begin(),
                levels.end(),
                [](double a, double b) { return std::abs(a - b) < 1e-9; }),
    levels.end());
  std::vector<Interval> result;
  for (size_t i = 1; i < levels.size(); ++i)
    if (levels[i] - levels[i - 1] > 1e-8)
      result.emplace_back(levels[i - 1], levels[i]);
  within_budget = result.size() <= budget;
  std::stable_sort(
    result.begin(), result.end(), [](const auto& a, const auto& b) {
      return a.second - a.first > b.second - b.first;
    });
  return result;
}
bool
overlaps(double a, double b, const Interval& interval, double epsilon = 1e-7)
{
  return std::min(b, interval.second) - std::max(a, interval.first) > epsilon;
}
std::optional<Interval>
containing(const std::vector<Interval>& values, double x)
{
  for (const auto& p : values)
    if (p.first <= x && x <= p.second)
      return p;
  return {};
}
struct Step
{
  bool passed = false, verified = true;
  std::string reason = "no_bilateral_growth";
  size_t closures = 0, growth = 0;
  double reach = 0, bridge = 0;
};
bool
planar_support(const Paths& previous,
               const Paths& current,
               const Paths& target,
               double reach)
{
  if (previous.empty() || current.empty() || target.empty())
    return false;
  const auto added = LayerSections::intersect(
    LayerSections::subtract(current, previous), target);
  if (LayerSections::area(added) <= 1e-10)
    return true;
  for (const auto& path : current) {
    if (Clipper2Lib::Area(path) <= 0)
      continue;
    const auto component = LayerSections::intersect(current, Paths{ path });
    if (LayerSections::area(LayerSections::intersect(component, added)) >
          1e-10 &&
        LayerSections::area(LayerSections::intersect(component, previous)) <=
          1e-10)
      return false;
  }
  return LayerSections::area(LayerSections::subtract(
           added, LayerSections::expand(previous, reach))) <= 1e-10;
}
Step
compare_step(const Paths& previous,
             const Paths& current,
             const Paths& target,
             double reach,
             const Json& cfg,
             const Interrupt& stop)
{
  Step result;
  if (previous.empty() || current.empty() || target.empty()) {
    result.reason = "invalid_or_empty_section";
    return result;
  }
  const auto added = LayerSections::intersect(
    LayerSections::subtract(current, previous), target);
  bool in_budget = false;
  const auto bands =
    events({ previous, current, target, added },
           std::numeric_limits<size_t>::max(),
           in_budget);
  const double relative = cfg.value("closure_threshold_relative_tolerance", 0.),
               gap_tolerance = cfg.value("closure_gap_tolerance_mm", 0.);
  const ScanlineIndex target_scan(target,stop),previous_scan(previous,stop),
                      current_scan(current,stop),added_scan(added,stop);
  for (const auto& band : bands) {
    stop.check();
    for (double fraction : { 1e-6, .5, 1. - 1e-6 }) {
      const double y = band.first + (band.second - band.first) * fraction;
      const auto targets = target_scan.at(y);
      if (targets.empty())
        continue;
      const auto old = previous_scan.at(y), now = current_scan.at(y),
                 additions = added_scan.at(y);
      std::vector<std::pair<Interval, Interval>> gaps;
      for (size_t i = 1; i < old.size(); ++i)
        if (old[i].first - old[i - 1].second > 1e-8)
          gaps.emplace_back(old[i - 1], old[i]);
      for (const auto& a : additions) {
        bool bounded = false;
        for (const auto& gap : gaps)
          if (gap.first.second - 1e-7 <= a.first &&
              a.second <= gap.second.first + 1e-7)
            bounded = true;
        if (!bounded) {
          result.reason = "one_sided_or_unanchored_growth";
          return result;
        }
      }
      for (const auto& gap : gaps) {
        const auto& left = gap.first;
        const auto& right = gap.second;
        const double l = left.second, r = right.first;
        if (!std::any_of(targets.begin(),
                         targets.end(),
                         [&](const auto& t) { return overlaps(l, r, t); }) ||
            !std::any_of(additions.begin(),
                         additions.end(),
                         [&](const auto& t) { return overlaps(l, r, t); }))
          continue;
        const auto nl = containing(now, l - 1e-7),
                   nr = containing(now, r + 1e-7);
        if (!nl || !nr) {
          result.reason = "side_disappears";
          return result;
        }
        if (std::min(std::min(left.second, nl->second) -
                       std::max(left.first, nl->first),
                     std::min(right.second, nr->second) -
                       std::max(right.first, nr->first)) <
            .1 * (1. - relative)) {
          result.reason = "insufficient_anchor";
          return result;
        }
        if (*nl == *nr || nr->first - nl->second >= 0 &&
                            nr->first - nl->second <= gap_tolerance) {
          result.bridge = std::max(result.bridge, r - l);
          if (r - l >
              cfg.value("bridge_max_span_mm", 20.) * (1. + relative) + 1e-7) {
            result.reason = "bridge_span_exceeded";
            return result;
          }
          ++result.closures;
          ++result.growth;
          continue;
        }
        if (nl->second < l - 1e-7 || nr->first > r + 1e-7) {
          result.reason = "gap_reopens";
          return result;
        }
        for (const auto& interval : now)
          if (interval.first > nl->second + 1e-7 &&
              interval.second < nr->first - 1e-7) {
            result.reason = "unattached_island";
            return result;
          }
        double extension = 0;
        for (const auto& interval : additions) {
          if (!overlaps(l, r, interval))
            continue;
          const double a = std::max(interval.first, l),
                       b = std::min(interval.second, r);
          if (b <= nl->second + 1e-7)
            extension = std::max(extension, b - l);
          else if (a >= nr->first - 1e-7)
            extension = std::max(extension, r - a);
          else {
            result.reason = "unattached_island";
            return result;
          }
        }
        result.reach = std::max(result.reach, extension);
        if (extension > 1e-7)
          ++result.growth;
        if (extension > reach * (1. + relative) + 1e-7) {
          result.reason = "layer_reach_exceeded";
          return result;
        }
      }
    }
  }
  result.passed = true;
  result.reason = "passed";
  return result;
}
}
FilterResult
slope_layer_filter(const Mesh& mesh,
                   const Region& region,
                   const Json& cfg,
                   const Json& context,
                   LayerSections& sections,
                   const Interrupt& stop)
{
  FilterResult out;
  out.evidence = { { "local_slope_passed", false },
                   { "method", "actual_solid_layer_support" } };
  if (!cfg.value("local_slope_filter_enabled", true) ||
      !cfg.value("local_slope_layer_fallback_enabled", true) ||
      !mesh.watertight || !mesh.orientation_positive)
    return out;
  const double h = context.value("layer_height_mm", .2);
  double reach = cfg.value("local_slope_max_layer_reach_mm", .65);
  if (region.area >= cfg.value("local_slope_large_area_mm2", 6.) &&
      cfg.value("local_slope_large_guard_enabled", true))
    reach =
      std::min(reach, h * cfg.value("local_slope_large_reach_per_layer", 2.));
  double lo = 1e300, hi = -lo;
  for (auto f : region.faces) {
    const auto& normal = mesh.normals[f];
    const double lateral = normal.head<2>().norm();
    if (normal.z() >= 0 || lateral < 1e-9 ||
        h * (-normal.z()) / lateral > reach + 1e-8)
      return out;
    for (int k = 0; k < 3; ++k) {
      lo = std::min(lo, mesh.vertices[mesh.faces[f][k]].z());
      hi = std::max(hi, mesh.vertices[mesh.faces[f][k]].z());
    }
  }
  try {
    sections.set_roi(region.faces,std::max(reach,cfg.value("bridge_max_span_mm",20.))+1.);
    const auto target = sections.projection(region.faces);
    if (target.empty())
      return out;
    size_t checked = 0, growth = 0, bridges = 0;
    double longest = 0;
    std::set<int64_t> needed;
    std::vector<std::vector<double>> phases;
    for (double phase : { .25, .5, .75 }) {
      const double start =
        mesh.lower.z() +
        (std::floor((lo - mesh.lower.z()) / h - phase) + phase) * h;
      if (start <= mesh.lower.z())
        return out;
      std::vector<double> levels;
      for (double z = start; z < hi + h - 1e-10; z += h) {
        levels.push_back(z);
        needed.insert(int64_t(std::llround(z * 1e9)));
      }
      phases.push_back(levels);
    }
    auto start_bridge = [&](const Paths& previous,
                            const Paths& current) -> bool {
      const auto added = LayerSections::intersect(
        LayerSections::subtract(current, previous), target);
      if (added.empty())
        return false;
      std::vector<double> directions = { 0, Pi * .5 };
      for (const auto& p : target)
        for (size_t i = 0; i < p.size(); ++i) {
          const auto& a = p[i];
          const auto& b = p[(i + 1) % p.size()];
          if (std::hypot(b.x - a.x, b.y - a.y) > 1e-7)
            directions.push_back(std::atan2(b.y - a.y, b.x - a.x));
        }
      if (directions.size() > 64)
        directions.resize(64);
      for (double angle : directions) {
        const auto old = rotate(previous, angle), now = rotate(current, angle),
                   area = rotate(added, angle);
        bool budget = false;
        const auto bands = events({ old, now, area }, std::numeric_limits<size_t>::max(), budget);
        const ScanlineIndex old_scan(old,stop),now_scan(now,stop),area_scan(area,stop);
        bool valid = true;
        size_t witnesses = 0;
        double maximum = 0;
        for (const auto& band : bands) {
          stop.check();
          for (double fraction : { 1e-6, .5, 1. - 1e-6 }) {
            const double y = band.first + fraction * (band.second - band.first);
            const auto before = old_scan.at(y), after = now_scan.at(y),
                       additions = area_scan.at(y);
            for (const auto& a : additions) {
              std::optional<Interval> current_interval;
              for (const auto& p : after)
                if (p.first <= a.first + 1e-7 && p.second >= a.second - 1e-7) {
                  current_interval = p;
                  break;
                }
              if (!current_interval) {
                valid = false;
                break;
              }
              double left = -1e300, right = 1e300;
              for (const auto& p : before) {
                const double l = std::max(current_interval->first, p.first),
                             r = std::min(current_interval->second, p.second);
                if (r - l < .095)
                  continue;
                if (r <= a.first + 1e-7)
                  left = std::max(left, r);
                if (l >= a.second - 1e-7)
                  right = std::min(right, l);
              }
              if (left < -1e200 || right > 1e200 ||
                  right - left > cfg.value("bridge_max_span_mm", 20.) + 1e-7) {
                valid = false;
                break;
              }
              maximum = std::max(maximum, right - left);
              ++witnesses;
            }
            if (!valid)
              break;
          }
          if (!valid)
            break;
        }
        if (valid && witnesses) {
          longest = std::max(longest, maximum);
          return true;
        }
      }
      return false;
    };
    for (const auto& levels : phases) {
      auto previous = sections.at(levels.front());
      for (size_t i = 1; i < levels.size(); ++i) {
        stop.check();
        auto current = sections.at(levels[i]);
        if (!planar_support(previous, current, target, reach)) {
          if (!start_bridge(previous, current)) {
            out.evidence["reason"] = "actual_layer_and_bridge_unsupported";
            return out;
          }
          ++bridges;
        }
        growth +=
          LayerSections::area(LayerSections::intersect(
            LayerSections::subtract(current, previous), target)) > 1e-10;
        ++checked;
        previous = std::move(current);
      }
    }
    if (!growth)
      return out;
    out.safe_faces = region.faces;
    out.evidence.update(
      { { "local_slope_passed", true },
        { "local_slope_phase_count", 3 },
        { "local_slope_checked_layer_pairs", checked },
        { "local_slope_bridge_steps", bridges },
        { "local_slope_bridge_max_span_mm", longest },
        { "local_slope_reach_limit_mm", reach },
        { "attachment_source", "original_solid_layer_overlap" } });
  } catch (const Interrupted&) {
    throw;
  } catch (const std::exception& error) {
    out.verified = false;
    out.evidence["reason"] = error.what();
  }
  return out;
}
FilterResult
layer_closure_filter(const Mesh& mesh,
                     const Region& region,
                     const Json& cfg,
                     const Json& context,
                     LayerSections& sections,
                     const Interrupt& stop)
{
  FilterResult out;
  out.evidence = { { "progressive_closure_passed", false },
                   { "closure_method", "candidate_directed_sections" } };
  if (!cfg.value("progressive_closure_enabled", true) || region.faces.empty())
    return out;
  if (!mesh.watertight || !mesh.orientation_positive) {
    out.evidence["closure_reason"] = "invalid_closed_solid";
    return out;
  }
  const double layer = context.value("layer_height_mm", .2),
               reach =
                 cfg.value("circular_extension_max_single_layer_reach_mm", 1.);
  double planar_limit =
    std::min(reach, cfg.value("local_slope_max_layer_reach_mm", .65));
  if (cfg.value("local_slope_large_guard_enabled", true) &&
      region.area >= cfg.value("local_slope_large_area_mm2", 6.))
    planar_limit = std::min(
      planar_limit, layer * cfg.value("local_slope_large_reach_per_layer", 2.));
  double low = std::numeric_limits<double>::infinity(), high = -low;
  Vec2 mean = Vec2::Zero();
  size_t count = 0;
  for (auto face : region.faces)
    for (int k = 0; k < 3; ++k) {
      const auto& v = mesh.vertices[mesh.faces[face][k]];
      low = std::min(low, v.z());
      high = std::max(high, v.z());
      mean += v.head<2>();
      ++count;
    }
  mean /= double(count);
  Eigen::Matrix2d covariance = Eigen::Matrix2d::Zero();
  for (auto face : region.faces)
    for (int k = 0; k < 3; ++k) {
      const Vec2 q = mesh.vertices[mesh.faces[face][k]].head<2>() - mean;
      covariance += q * q.transpose();
    }
  Eigen::SelfAdjointEigenSolver<Eigen::Matrix2d> eigen(covariance);
  const Vec2 axis = eigen.eigenvectors().col(1);
  std::vector<double> directions = { std::atan2(axis.y(), axis.x()),
                                     std::atan2(axis.y(), axis.x()) + Pi * .5 };
  sections.set_roi(region.faces,reach*2+1.);
  const auto target = sections.projection(region.faces);
  if (target.empty())
    return out;
  const size_t maximum =
    std::min(cfg.value("roof_fallback_max_layers", 16),
             cfg.value("progressive_closure_max_layers", 128)) +
    2;
  // Work quotas used to leave an unresolved region permanently abandoned.
  // Keep refining at layer/event checkpoints until the caller stops this
  // task (or its overall runtime deadline), without weakening any proof.
  bool unresolved = false;
  std::string last_reason = "no_observed_bilateral_closure";
  size_t best_checked = 0;
  // Directions revisit the same layer pairs, and the tall-region precheck
  // revisits the first four pairs again. Cache identical geometric checks,
  // not their final classification or an approximation of a different layer.
  std::map<std::pair<double, size_t>, bool> planar_checks;
  std::map<double, bool> top_checks;
  std::map<std::tuple<double, size_t, double>, Step> growth_checks;
  std::map<double, Paths> rotated_targets;
  auto supported = [&](const Paths& previous, const Paths& current,
                       double phase, size_t index) {
    stop.check();
    const auto key = std::make_pair(phase, index);
    const auto found = planar_checks.find(key);
    if (found != planar_checks.end()) return found->second;
    const bool result = planar_support(previous, current, target, planar_limit);
    if (planar_checks.size() < 4096) planar_checks.emplace(key, result);
    return result;
  };
  auto growth = [&](const Paths& previous, const Paths& current,
                    double phase, size_t index, double angle) {
    stop.check();
    const auto key = std::make_tuple(phase, index, angle);
    const auto found = growth_checks.find(key);
    if (found != growth_checks.end()) return found->second;
    auto rotated = rotated_targets.find(angle);
    if (rotated == rotated_targets.end())
      rotated = rotated_targets.emplace(angle, rotate(target, angle)).first;
    auto result = compare_step(rotate(previous, angle), rotate(current, angle),
                               rotated->second, reach, cfg, stop);
    if (growth_checks.size() < 4096) growth_checks.emplace(key, result);
    return result;
  };
  try {
    for (const double angle : directions) {
      bool valid = true;
      size_t checked = 0, closures = 0, planar_steps = 0;
      double max_reach = 0, max_bridge = 0;
      for (const double phase : { .25, .5, .75 }) {
        stop.check();
        const double start =
          mesh.lower.z() +
          (std::floor((low - mesh.lower.z()) / layer - phase) + phase) * layer;
        const size_t layers = size_t(std::ceil((high + layer - start) / layer));
        if (start <= mesh.lower.z() || layers < 2) {
          valid = false;
          last_reason = "no_lower_layer";
          break;
        }
        // First reject a physically unsupported first growth. A tall
        // convex pendant is not an unresolved roof merely because its
        // complete height exceeds the optional closure layer budget.
        if (layers - 1 > maximum) {
          auto previous = sections.at(start);
          bool unsupported = false;
          const size_t inspect = std::min<size_t>(layers - 1, 4);
          for (size_t i = 1; i <= inspect; ++i) {
            auto current = sections.at(start + i * layer);
            if (!supported(previous, current, phase, i)) {
              auto step = growth(previous, current, phase, i, angle);
              if (!step.passed && step.verified) {
                unsupported = true;
                last_reason = step.reason;
                break;
              }
            }
            previous = std::move(current);
          }
          if (unsupported) {
            valid = false;
            break;
          }
        }
        auto top_check = top_checks.find(phase);
        if (top_check == top_checks.end()) {
          const auto top = sections.at(start + (layers - 1) * layer);
          top_check = top_checks.emplace(phase, LayerSections::area(LayerSections::subtract(
              target, LayerSections::expand(top, .001))) <= 1e-7).first;
        }
        if (!top_check->second) {
          valid = false;
          last_reason = "not_closed_at_top";
          break;
        }
        auto previous = sections.at(start);
        size_t phase_growth = 0, phase_closures = 0, phase_planar = 0;
        for (size_t i = 1; i < layers; ++i) {
          stop.check();
          auto current = sections.at(start + i * layer);
          ++checked;
          if (cfg.value("closure_planar_support_enabled", true) &&
              supported(previous, current, phase, i)) {
            ++planar_steps;
            ++phase_planar;
            max_reach = std::max(max_reach, planar_limit);
            previous = std::move(current);
            continue;
          }
          auto step = growth(previous, current, phase, i, angle);
          if (!step.passed &&
              cfg.value("closure_planar_support_enabled", true)) {
            auto alternative = growth(previous, current, phase, i, angle + Pi * .5);
            if (alternative.passed)
              step = alternative;
            else if (!step.verified || !alternative.verified)
              step.verified = false;
          }
          max_reach = std::max(max_reach, step.reach);
          max_bridge = std::max(max_bridge, step.bridge);
          phase_closures += step.closures;
          phase_growth += step.growth;
          if (!step.passed) {
            valid = false;
            unresolved |= !step.verified;
            last_reason = step.reason;
            break;
          }
          previous = std::move(current);
        }
        closures += phase_closures;
        if (!valid)
          break;
        if (!phase_planar && (!phase_closures || !phase_growth)) {
          valid = false;
          last_reason = "no_observed_bilateral_closure";
          break;
        }
      }
      best_checked = std::max(best_checked, checked);
      if (valid) {
        out.safe_faces = region.faces;
        out.evidence = { { "progressive_closure_passed", true },
                         { "closure_method", "candidate_directed_sections" },
                         { "closure_reason", "passed" },
                         { "closure_checked_layers", checked },
                         { "closure_events", closures },
                         { "closure_planar_supported_steps", planar_steps },
                         { "closure_max_reach_mm", max_reach },
                         { "closure_max_bridge_span_mm", max_bridge },
                         { "closure_direction_deg", angle * 180. / Pi },
                         { "closure_phase_count", 3 } };
        return out;
      }
    }
  } catch (const Interrupted&) {
    throw;
  } catch (const std::exception& error) {
    last_reason = error.what();
    unresolved = true;
  }
  out.verified = !unresolved;
  out.evidence["closure_reason"] = last_reason;
  out.evidence["closure_checked_layers"] = best_checked;
  out.evidence["closure_unresolved"] = unresolved;
  return out;
}
}
}
