#include "parameter_recommendation/Geometry.hpp"
#include <boost/next_prior.hpp> // Used by CGAL 5.4 intersection headers.
#include <CGAL/AABB_traits.h>
#include <CGAL/AABB_tree.h>
#include <CGAL/AABB_triangle_primitive.h>
#include <CGAL/Exact_predicates_inexact_constructions_kernel.h>
#include <algorithm>
#include <boost/geometry.hpp>
#include <boost/geometry/index/rtree.hpp>
#include <iterator>
#include <numeric>

namespace Creality {
namespace ParameterRecommendation {
namespace bg = boost::geometry;
namespace bgi = boost::geometry::index;
struct SpatialQueries::Impl
{
  using Kernel = CGAL::Exact_predicates_inexact_constructions_kernel;
  using Triangle = Kernel::Triangle_3;
  using Point = Kernel::Point_3;
  using Iterator = std::vector<Triangle>::const_iterator;
  using Primitive = CGAL::AABB_triangle_primitive<Kernel, Iterator>;
  using Traits = CGAL::AABB_traits<Kernel, Primitive>;
  using Tree = CGAL::AABB_tree<Traits>;
  using XY = bg::model::point<double, 2, bg::cs::cartesian>;
  using Item = std::pair<XY, uint32_t>;
  const Mesh& mesh;
  std::vector<Triangle> triangles;
  std::vector<uint32_t> triangle_faces;
  Tree tree;
  bgi::rtree<Item, bgi::quadratic<16>> points;
  explicit Impl(const Mesh& value)
    : mesh(value)
  {
  }
};
SpatialQueries::SpatialQueries(const Mesh& mesh, const Interrupt& stop)
  : m_impl(new Impl(mesh))
{
  auto& p = *m_impl;
  p.triangles.reserve(mesh.faces.size());
  p.triangle_faces.reserve(mesh.faces.size());
  for (size_t i = 0; i < mesh.faces.size(); ++i) {
    if ((i & 2047) == 0)
      stop.check();
    if (mesh.areas[i] <= 1e-16)
      continue;
    const auto& f = mesh.faces[i];
    auto point = [](const Vec3& v) { return Impl::Point(v.x(), v.y(), v.z()); };
    p.triangles.emplace_back(point(mesh.vertices[f[0]]),
                             point(mesh.vertices[f[1]]),
                             point(mesh.vertices[f[2]]));
    p.triangle_faces.push_back(uint32_t(i));
  }
  stop.check();
  p.tree.insert(p.triangles.cbegin(), p.triangles.cend());
  p.tree.build();
  stop.check();
  std::vector<Impl::Item> items;
  items.reserve(mesh.vertices.size() + mesh.centers.size());
  for (size_t i = 0; i < mesh.vertices.size(); ++i) {
    if ((i & 4095) == 0)
      stop.check();
    const auto& v = mesh.vertices[i];
    items.emplace_back(Impl::XY(v.x(), v.y()), uint32_t(i));
  }
  for (size_t i = 0; i < mesh.centers.size(); ++i) {
    if ((i & 4095) == 0)
      stop.check();
    const auto& v = mesh.centers[i];
    items.emplace_back(Impl::XY(v.x(), v.y()),
                       uint32_t(mesh.vertices.size() + i));
  }
  p.points = decltype(p.points)(items.begin(), items.end());
  stop.check();
}
SpatialQueries::~SpatialQueries() = default;
std::vector<std::pair<double, uint32_t>>
SpatialQueries::ray_hits(const Vec3& origin, const Vec3& direction) const
{
  const auto& p = *m_impl;
  std::vector<Impl::Iterator> candidates;
  const Impl::Kernel::Ray_3 ray(
    Impl::Point(origin.x(), origin.y(), origin.z()),
    Impl::Kernel::Vector_3(direction.x(), direction.y(), direction.z()));
  p.tree.all_intersected_primitives(ray, std::back_inserter(candidates));
  std::vector<std::pair<double, uint32_t>> hits;
  hits.reserve(candidates.size());
  for (auto it : candidates) {
    const auto index = size_t(std::distance(p.triangles.cbegin(), it));
    const auto f = p.triangle_faces[index];
    const auto& face = p.mesh.faces[f];
    const Vec3 a = p.mesh.vertices[face[0]], e1 = p.mesh.vertices[face[1]] - a,
               e2 = p.mesh.vertices[face[2]] - a;
    const Vec3 h = direction.cross(e2);
    const double det = e1.dot(h);
    if (std::abs(det) < 1e-14)
      continue;
    const Vec3 s = origin - a;
    const double u = s.dot(h) / det;
    if (u < -1e-10 || u > 1. + 1e-10)
      continue;
    const Vec3 q = s.cross(e1);
    const double v = direction.dot(q) / det;
    if (v < -1e-10 || u + v > 1. + 1e-10)
      continue;
    const double t = e2.dot(q) / det;
    if (t > 1e-8)
      hits.emplace_back(t, f);
  }
  std::sort(hits.begin(), hits.end());
  return hits;
}
bool
SpatialQueries::inside(const Vec3& point) const
{
  if (!m_impl->mesh.watertight)
    return false;
  const auto hits =
    ray_hits(point, Vec3(1., .1732050807568877, .0710678118654752));
  const Vec3 direction(1., .1732050807568877, .0710678118654752);
  int winding = 0;
  for (size_t i = 0; i < hits.size();) {
    const double distance = hits[i].first;
    bool entering = false, leaving = false;
    do {
      const double dot = m_impl->mesh.normals[hits[i].second].dot(direction);
      entering |= dot < -1e-8;
      leaving |= dot > 1e-8;
      ++i;
    } while (i < hits.size() && hits[i].first - distance < 1e-7);
    if (entering && leaving)
      return false;
    if (leaving)
      ++winding;
    if (entering)
      --winding;
  }
  return winding > 0;
}
bool
SpatialQueries::blocked_to_bed(const Vec3& point,
                               double bed,
                               double epsilon) const
{
  for (const auto& hit : ray_hits(point - Vec3(0, 0, epsilon), Vec3(0, 0, -1)))
    if (point.z() - epsilon - hit.first > bed + epsilon)
      return true;
  return false;
}
double
SpatialQueries::unsupported_share(const std::vector<uint32_t>& region,
                                  double depth,
                                  double xy_per_z,
                                  size_t count,
                                  const Interrupt& stop) const
{
  if (region.empty())
    return 0;
  const auto& p = *m_impl;
  const auto& mesh = p.mesh;
  std::vector<double> cumulative;
  double total = 0;
  for (const auto id : region) {
    total += mesh.areas[id];
    cumulative.push_back(total);
  }
  if (total <= 0)
    return 0;
  count = std::min(count, region.size());
  size_t unsupported = 0;
  const double radius = depth * xy_per_z;
  for (size_t sample = 0; sample < count; ++sample) {
    stop.check();
    const double target = (sample + .5) * total / count;
    const auto it =
      std::lower_bound(cumulative.begin(), cumulative.end(), target);
    const auto& point = mesh.centers[region[std::min(
      size_t(it - cumulative.begin()), region.size() - 1)]];
    const bg::model::box<Impl::XY> box(
      Impl::XY(point.x() - radius, point.y() - radius),
      Impl::XY(point.x() + radius, point.y() + radius));
    std::vector<Impl::Item> candidates;
    p.points.query(bgi::intersects(box), std::back_inserter(candidates));
    bool supported = false;
    for (const auto& item : candidates) {
      const auto index = item.second;
      const auto& lower = index < mesh.vertices.size()
                            ? mesh.vertices[index]
                            : mesh.centers[index - mesh.vertices.size()];
      const double dz = point.z() - lower.z();
      if (dz < .4 || dz > depth)
        continue;
      if ((lower.head<2>() - point.head<2>()).norm() <= xy_per_z * dz) {
        supported = true;
        break;
      }
    }
    if (!supported)
      ++unsupported;
  }
  return double(unsupported) / count;
}
}
}
