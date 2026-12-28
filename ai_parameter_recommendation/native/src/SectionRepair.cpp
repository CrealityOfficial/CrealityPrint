#include "parameter_recommendation/Geometry.hpp"
#include <boost/next_prior.hpp> // Used by CGAL 5.4 intersection headers.
#include <CGAL/Arr_segment_traits_2.h>
#include <CGAL/Arrangement_2.h>
#include <CGAL/Exact_predicates_exact_constructions_kernel.h>
#include <CGAL/Polygon_2.h>
#include <set>
#include <tuple>

namespace Creality {
namespace ParameterRecommendation {
Paths
repair_layer_section(const std::vector<std::pair<Vec2, Vec2>>& lines,
                     double z,
                     const SpatialQueries& solid,
                     const Interrupt& stop)
{
  // Polygonize a noded planar arrangement, then retain only actual solid
  // cells. This handles point contacts and intersecting shell contours.
  using K = CGAL::Exact_predicates_exact_constructions_kernel;
  using Traits = CGAL::Arr_segment_traits_2<K>;
  using Arrangement = CGAL::Arrangement_2<Traits>;
  using Point = K::Point_2;
  using Polygon = CGAL::Polygon_2<K>;
  std::vector<K::Segment_2> segments;
  segments.reserve(lines.size());
  using Key = std::pair<int64_t, int64_t>;
  std::set<std::pair<Key, Key>> seen;
  const bool existing_sweep = lines.size() <= 512;
  auto key = [](const Vec2& p) {
    return Key{std::llround(p.x() * 1e7), std::llround(p.y() * 1e7)};
  };
  for (const auto& line : lines) {
    stop.check();
    if ((line.second - line.first).norm() <= 1e-8)
      continue;
    auto a = key(line.first), b = key(line.second);
    if (a == b)
      continue;
    const auto canonical = std::minmax(a, b);
    if (existing_sweep || seen.emplace(canonical.first, canonical.second).second)
      // Use the existing 1e-7 mm integer grid as exact coordinates. Feeding
      // decimal binary doubles into exact arrangements creates unnecessarily
      // large rational denominators around coincident/near-parallel edges.
      segments.emplace_back(Point(double(a.first), double(a.second)),
                            Point(double(b.first), double(b.second)));
  }
  Arrangement arrangement;
  // Keep the exact existing path inside its previously supported workload.
  // Only formerly rejected large sections need bounded continuation batches.
  if (existing_sweep) {
    stop.check();
    CGAL::insert(arrangement, segments.begin(), segments.end());
    stop.check();
  }
  // Preserve the existing sweep-line noding and input direction, but split
  // its work into bounded batches. Each batch leaves a valid arrangement
  // and allows external stop/cancel before the next batch; >512 lines no
  // longer abandon the region permanently.
  for (size_t begin = existing_sweep ? segments.size() : 0;
       begin < segments.size(); begin += 64) {
    stop.check();
    CGAL::insert(arrangement, segments.begin() + begin,
      segments.begin() + std::min(begin + 64, segments.size()));
    stop.check();
  }
  stop.check();
  Paths retained;
  auto polygon = [&](Arrangement::Ccb_halfedge_circulator first) {
    Polygon result;
    auto h = first;
    do {
      stop.check();
      result.push_back(h->source()->point());
      ++h;
    } while (h != first);
    return result;
  };
  auto path = [](const Polygon& polygon) {
    Clipper2Lib::PathD out;
    for (const auto& p : polygon)
      out.emplace_back(CGAL::to_double(p.x())/1e7, CGAL::to_double(p.y())/1e7);
    return out;
  };
  for (auto face = arrangement.faces_begin(); face != arrangement.faces_end();
       ++face) {
    stop.check();
    if (face->is_unbounded())
      continue;
    const auto outer = polygon(face->outer_ccb());
    if (outer.size() < 3 || !outer.is_simple())
      continue;
    std::vector<Polygon> holes;
    for (auto h = face->inner_ccbs_begin(); h != face->inner_ccbs_end(); ++h) {
      stop.check();
      holes.push_back(polygon(Arrangement::Ccb_halfedge_circulator(
        Arrangement::Halfedge_iterator(*h))));
    }
    bool sampled = false, filled = false;
    for (auto edge = outer.edges_begin(); edge != outer.edges_end() && !sampled;
         ++edge) {
      stop.check();
      const Vec2 a(CGAL::to_double(edge->source().x()),
                   CGAL::to_double(edge->source().y())),
        b(CGAL::to_double(edge->target().x()),
          CGAL::to_double(edge->target().y())),
        d = b - a;
      if (d.norm() < 1e-9)
        continue;
      const Vec2 normal(-d.y() / d.norm(), d.x() / d.norm());
      for (double epsilon : { 100., 10., 1., .1 }) {
        const Vec2 q = (a + b) * .5 + normal * epsilon;
        const Point p(q.x(), q.y());
        if (outer.bounded_side(p) != CGAL::ON_BOUNDED_SIDE)
          continue;
        bool in_hole = false;
        for (const auto& hole : holes)
          in_hole |= hole.bounded_side(p) != CGAL::ON_UNBOUNDED_SIDE;
        if (in_hole)
          continue;
        sampled = true;
        filled = solid.inside(Vec3(q.x()/1e7, q.y()/1e7, z));
        break;
      }
    }
    if (!sampled && std::abs(CGAL::to_double(outer.area())) > 1e6)
      throw std::runtime_error("Unable to classify section cell reliably");
    if (filled) {
      retained.push_back(path(outer));
      for (const auto& hole : holes)
        retained.push_back(path(hole));
    }
  }
  return Clipper2Lib::Union(retained, Clipper2Lib::FillRule::NonZero, 7);
}
}
}
