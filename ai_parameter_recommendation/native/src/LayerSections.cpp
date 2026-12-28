#include "parameter_recommendation/Geometry.hpp"
#include <algorithm>
#include <map>
#include <set>
#include <tuple>

namespace Creality {
namespace ParameterRecommendation {
LayerSections::LayerSections(const Mesh& mesh,
                             const Interrupt& stop,
                             const SpatialQueries* spatial,
                             const std::vector<uint32_t>* face_subset,
                             std::shared_ptr<const LayerSectionIndex> index)
  : m_mesh(mesh)
  , m_interrupt(stop)
  , m_spatial(spatial)
{
  m_index = index ? std::move(index) : build_index(mesh, stop, face_subset);
}
std::shared_ptr<const LayerSectionIndex>
LayerSections::build_index(const Mesh& mesh, const Interrupt& stop,
                           const std::vector<uint32_t>* face_subset)
{
  auto index = std::make_shared<LayerSectionIndex>();
  index->full_sections = std::make_shared<LayerSectionCache>();
  index->high_z.resize(mesh.faces.size());
  index->low_z.reserve(face_subset?face_subset->size():mesh.faces.size());
  const size_t count=face_subset?face_subset->size():mesh.faces.size();
  if (count == mesh.faces.size()) {
    index->vertex_z.reserve(mesh.vertices.size());
    for (size_t i = 0; i < mesh.vertices.size(); ++i) {
      if ((i & 4095) == 0) stop.check();
      index->vertex_z.push_back(mesh.vertices[i].z());
    }
    std::sort(index->vertex_z.begin(), index->vertex_z.end());
    index->vertex_z.erase(std::unique(index->vertex_z.begin(), index->vertex_z.end()), index->vertex_z.end());
  }
  for (size_t at = 0; at < count; ++at) {
    const auto i=face_subset?(*face_subset)[at]:uint32_t(at);
    if ((i & 4095) == 0)
      stop.check();
    const auto& f = mesh.faces[i];
    index->low_z.emplace_back(std::min({ mesh.vertices[f[0]].z(),
                                    mesh.vertices[f[1]].z(),
                                    mesh.vertices[f[2]].z() }),
                         i);
    index->high_z[i] = std::max({ mesh.vertices[f[0]].z(),
                             mesh.vertices[f[1]].z(),
                             mesh.vertices[f[2]].z() });
  }
  std::sort(index->low_z.begin(), index->low_z.end());
  for (size_t begin = 0; begin < index->low_z.size(); begin += LayerSectionIndex::BlockSize) {
    stop.check();
    double high = -std::numeric_limits<double>::infinity();
    const size_t end = std::min(begin + LayerSectionIndex::BlockSize, index->low_z.size());
    for (size_t at = begin; at < end; ++at)
      high = std::max(high, index->high_z[index->low_z[at].second]);
    index->block_high_z.push_back(high);
  }
  stop.check();
  return index;
}
Paths
LayerSections::at(double z)
{
  const auto cache_key = int64_t(std::llround(z * 1e9));
  const auto old = m_cache.find(cache_key);
  if (old != m_cache.end())
    return old->second;
  const auto failed = m_failed.find(cache_key);
  if (failed != m_failed.end())
    throw std::runtime_error(failed->second);
  m_interrupt.check();
  // A complete, consistently oriented solid already has the same contour
  // construction used by the non-ROI path below. Share its uncropped section
  // between region jobs, then clip to each job's own ROI. Never reuse a cropped
  // section across different regions or bypass repair for a partial component.
  const auto vertex = std::lower_bound(m_index->vertex_z.begin(), m_index->vertex_z.end(), z - 1e-7);
  const bool through_vertex = vertex != m_index->vertex_z.end() && *vertex <= z + 1e-7;
  if (m_has_roi && !through_vertex && m_mesh.watertight && m_mesh.orientation_positive &&
      m_mesh.component_faces.size() == 1 &&
      m_index->low_z.size() == m_mesh.faces.size() && m_index->full_sections) {
    try {
      auto& cache = *m_index->full_sections;
      std::shared_ptr<const Paths> full;
      {
        std::lock_guard<std::mutex> lock(cache.mutex);
        const auto found = cache.sections.find(z);
        if (found != cache.sections.end()) full = found->second;
      }
      if (!full) {
        LayerSections uncropped(m_mesh, m_interrupt, m_spatial, nullptr, m_index);
        full = std::make_shared<const Paths>(uncropped.at(z));
        size_t points = 0;
        for (const auto& path : *full) points += path.size();
        // Bounded, per-mesh cache. Concurrent misses may calculate the same
        // section, but never hold this lock during geometry or wait on a job.
        if (points <= 131072) {
          std::lock_guard<std::mutex> lock(cache.mutex);
          if (!cache.sections.count(z)) {
            while (!cache.sections.empty() &&
                   (cache.sections.size() >= 32 || cache.points + points > 131072)) {
              const auto old = cache.sections.begin();
              for (const auto& path : *old->second) cache.points -= path.size();
              cache.sections.erase(old);
            }
            cache.sections.emplace(z, full);
            cache.points += points;
          }
        }
      }
      m_interrupt.check();
      const Paths bounds{{{m_roi[0], m_roi[1]}, {m_roi[2], m_roi[1]},
                          {m_roi[2], m_roi[3]}, {m_roi[0], m_roi[3]}}};
      auto result = intersect(*full, bounds);
      m_cache.emplace(cache_key, result);
      return result;
    } catch (const Interrupted&) {
      throw;
    } catch (const std::exception&) {
      // A local ROI can still be usable when a remote contour needs repair.
      // Preserve the original ROI arrangement and solid-cell classification.
    }
  }
  // Undirected segment graph, quantized at the same 1e-7 mm scale used by
  // the reference section polygonization. Odd/open contours are rejected.
  using Key = std::pair<int64_t, int64_t>;
  std::map<Key, Vec2> points;
  std::map<Key, std::vector<Key>> graph;
  auto key = [](const Vec2& p) {
    return Key{ int64_t(std::llround(p.x() * 1e7)),
                int64_t(std::llround(p.y() * 1e7)) };
  };
  std::set<std::pair<Key, Key>> segments;
  const auto end = std::upper_bound(
    m_index->low_z.begin(), m_index->low_z.end(), std::make_pair(z, UINT32_MAX));
  size_t work = 0;
  for (auto it = m_index->low_z.begin(); it != end;) {
    const size_t offset = size_t(it - m_index->low_z.begin());
    const size_t block = offset / LayerSectionIndex::BlockSize;
    if (offset % LayerSectionIndex::BlockSize == 0 &&
        block < m_index->block_high_z.size() && m_index->block_high_z[block] <= z) {
      m_interrupt.check();
      it = m_index->low_z.begin() + std::min(offset + LayerSectionIndex::BlockSize,
                                            size_t(end - m_index->low_z.begin()));
      continue;
    }
    const auto i = (it++)->second;
    if (m_index->high_z[i] <= z)
      continue;
    if ((work++ & 2047) == 0)
      m_interrupt.check();
    const auto& f = m_mesh.faces[i];
    std::vector<Vec2> hits;
    for (int k = 0; k < 3; ++k) {
      const auto& a = m_mesh.vertices[f[k]];
      const auto& b = m_mesh.vertices[f[(k + 1) % 3]];
      if ((a.z() <= z && b.z() > z) || (b.z() <= z && a.z() > z)) {
        const double t = (z - a.z()) / (b.z() - a.z());
        hits.push_back((a + t * (b - a)).head<2>());
      }
    }
    if (hits.size() != 2 || (hits[0] - hits[1]).norm() < 1e-8)
      continue;
    auto a = key(hits[0]), b = key(hits[1]);
    if(m_has_roi) {
      Vec2 start=hits[0],delta=hits[1]-hits[0];double first=0,last=1;bool valid=true;
      auto bound=[&](double p,double q){if(std::abs(p)<1e-20){if(q<0)valid=false;return;}const double t=q/p;if(p<0)first=std::max(first,t);else last=std::min(last,t);};
      bound(-delta.x(),start.x()-m_roi[0]);bound(delta.x(),m_roi[2]-start.x());bound(-delta.y(),start.y()-m_roi[1]);bound(delta.y(),m_roi[3]-start.y());
      if(!valid || first>last || last<0 || first>1)continue;hits[0]=start+first*delta;hits[1]=start+last*delta;a=key(hits[0]);b=key(hits[1]);
    }
    if (a == b)
      continue;
    // Outward normals orient each contour with material on its left.
    // NonZero union then preserves voids and unions overlapping shells;
    // EvenOdd across all shells would incorrectly erase their overlap.
    const Vec2 tangent(-m_mesh.normals[i].y(), m_mesh.normals[i].x());
    if ((hits[1] - hits[0]).dot(tangent) < 0) {
      std::swap(hits[0], hits[1]);
      std::swap(a, b);
    }
    points[a] = hits[0];
    points[b] = hits[1];
    segments.emplace(a, b);
  }
  if(m_has_roi) {
    std::vector<std::pair<Vec2,Vec2>> lines;lines.reserve(segments.size()+4);for(const auto& e:segments)lines.emplace_back(Vec2(double(e.first.first)/1e7,double(e.first.second)/1e7),Vec2(double(e.second.first)/1e7,double(e.second.second)/1e7));
    const std::array<Vec2,4> corners={Vec2(m_roi[0],m_roi[1]),Vec2(m_roi[2],m_roi[1]),Vec2(m_roi[2],m_roi[3]),Vec2(m_roi[0],m_roi[3])};for(size_t i=0;i<4;++i)lines.emplace_back(corners[i],corners[(i+1)%4]);
    try {if(!m_spatial){m_owned_spatial=std::make_unique<SpatialQueries>(m_mesh,m_interrupt);m_spatial=m_owned_spatial.get();}auto result=repair_layer_section(lines,z,*m_spatial,m_interrupt);m_cache.emplace(cache_key,result);return result;}
    catch(const Interrupted&){throw;}catch(const std::exception& e){m_failed.emplace(cache_key,e.what());throw;}
  }
  for (const auto& edge : segments)
    graph[edge.first].push_back(edge.second);
  auto repair = [&]() {
    try {
      if (!m_spatial) {
        m_owned_spatial = std::make_unique<SpatialQueries>(m_mesh, m_interrupt);
        m_spatial = m_owned_spatial.get();
      }
      std::vector<std::pair<Vec2, Vec2>> lines;
      lines.reserve(segments.size());
      for (const auto& e : segments)
        lines.emplace_back(
          Vec2(double(e.first.first) / 1e7, double(e.first.second) / 1e7),
          Vec2(double(e.second.first) / 1e7, double(e.second.second) / 1e7));
      auto result = repair_layer_section(lines, z, *m_spatial, m_interrupt);
      m_cache.emplace(cache_key, result);
      return result;
    } catch (const Interrupted&) {
      throw;
    } catch (const std::exception& error) {
      m_failed.emplace(cache_key, error.what());
      throw;
    }
  };
  std::map<Key, size_t> incoming;
  for (const auto& edge : segments)
    ++incoming[edge.second];
  for (const auto& p : graph)
    if (p.second.size() != incoming[p.first])
      return repair();
  std::set<std::pair<Key, Key>> visited;
  Paths paths;
  for (const auto& start : segments) {
    if (visited.count(start))
      continue;
    Clipper2Lib::PathD path;
    Key previous = start.first, current = start.second;
    visited.insert(start);
    path.emplace_back(points.at(previous).x(), points.at(previous).y());
    while (current != start.first) {
      m_interrupt.check();
      if (path.size() > segments.size() + 1)
        return repair();
      const auto v = points.at(current);
      path.emplace_back(v.x(), v.y());
      const auto& neighbors = graph.at(current);
      // Planar half-edge traversal keeps the filled cell on the left.
      // A degree-four point contact is not an open boundary.
      const Vec2 reverse = points.at(previous) - v;
      const double back = std::atan2(reverse.y(), reverse.x());
      double best = 1e300;
      Key next;
      bool found = false;
      for (const auto& candidate : neighbors) {
        if (visited.count({ current, candidate }))
          continue;
        const Vec2 d = points.at(candidate) - v;
        double turn =
          std::fmod(back - std::atan2(d.y(), d.x()) + 2 * 3.141592653589793,
                    2 * 3.141592653589793);
        if (turn < best) {
          best = turn;
          next = candidate;
          found = true;
        }
      }
      if (!found)
        return repair();
      visited.insert({ current, next });
      previous = current;
      current = next;
    }
    if (path.size() >= 3)
      paths.push_back(std::move(path));
  }
  Paths result = Clipper2Lib::Union(paths, Clipper2Lib::FillRule::NonZero, 7);
  m_cache.emplace(cache_key, result);
  return result;
}
void LayerSections::set_roi(const std::vector<uint32_t>& faces,double margin) {
  std::array<double,4> bounds={1e300,1e300,-1e300,-1e300};
  for(auto f:faces)for(int k=0;k<3;++k){const auto& v=m_mesh.vertices[m_mesh.faces[f][k]];bounds[0]=std::min(bounds[0],v.x());bounds[1]=std::min(bounds[1],v.y());bounds[2]=std::max(bounds[2],v.x());bounds[3]=std::max(bounds[3],v.y());}
  bounds[0]-=margin;bounds[1]-=margin;bounds[2]+=margin;bounds[3]+=margin;
  for(auto& value:bounds)value=std::round(value*1e7)/1e7;
  if(!m_has_roi || bounds!=m_roi){m_cache.clear();m_failed.clear();m_roi=bounds;m_has_roi=true;}
}
Paths
LayerSections::projection(const std::vector<uint32_t>& faces) const
{
  Paths triangles;
  triangles.reserve(faces.size());
  for (const auto index : faces) {
    const auto& f = m_mesh.faces[index];
    Clipper2Lib::PathD triangle;
    for (int k = 0; k < 3; ++k) {
      const auto& v = m_mesh.vertices[f[k]];
      triangle.emplace_back(v.x(), v.y());
    }
    if (std::abs(Clipper2Lib::Area(triangle)) <= 1e-12)
      continue;
    if (Clipper2Lib::Area(triangle) < 0)
      std::reverse(triangle.begin(), triangle.end());
    triangles.push_back(std::move(triangle));
  }
  m_interrupt.check();
  auto result =
    Clipper2Lib::Union(triangles, Clipper2Lib::FillRule::NonZero, 7);
  m_interrupt.check();
  return result;
}
double
LayerSections::area(const Paths& paths)
{
  return std::abs(Clipper2Lib::Area(paths));
}
Paths
LayerSections::intersect(const Paths& a, const Paths& b)
{
  return Clipper2Lib::Intersect(a, b, Clipper2Lib::FillRule::NonZero, 7);
}
Paths
LayerSections::subtract(const Paths& a, const Paths& b)
{
  return Clipper2Lib::Difference(a, b, Clipper2Lib::FillRule::NonZero, 7);
}
Paths
LayerSections::expand(const Paths& paths, double delta)
{
  return Clipper2Lib::InflatePaths(
    paths,
    delta,
    Clipper2Lib::JoinType::Round,
    Clipper2Lib::EndType::Polygon,
    2.,
    7,
    std::max(1e-9,
             std::abs(delta) * (1. - std::cos(3.141592653589793 / 128.))));
}
}
}
