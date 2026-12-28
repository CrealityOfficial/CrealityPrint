#include "MultiDiameterFillSurfaceCache.hpp"
#include "MultiDiameterFillGeometry.hpp"
#include "ClipperUtils.hpp"
#include "I18N.hpp"
#include "Geometry/ConvexHull.hpp"
#include "GCode/PrintExecutionInput.hpp"
#include "MultiDiameterDiagnostics.hpp"
#include "ModelInstance.hpp"
#include "Print.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iomanip>
#include <initializer_list>
#include <limits>
#include <locale>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <boost/log/trivial.hpp>
#include <tbb/parallel_for.h>
#include <boost/multiprecision/cpp_int.hpp>
#include <boost/nowide/fstream.hpp>
#include "nlohmann/json.hpp"

namespace Slic3r::MultiDiameter::ModelPlanning {
namespace {

// Integer clipping rounds intersections back onto the coordinate grid. This
// is deliberately smaller than SCALED_EPSILON and independent of nozzle size.
// Round joins avoid extending a miter corner beyond the local probe radius.
constexpr double geometry_probe_arc_tolerance = 0.25;

bool clipped_footprints_overlap(const ExPolygons &a, const ExPolygons &b, bool both_orders);

// A scanline separates positive-height material intervals from coincident edges.
// "Uncovered" means that some interior of the island is in every required
// footprint and outside the excluded geometry, if one was supplied.
enum class IslandCoverage { Empty, Covered, Uncovered };
enum class RequiredWinding { NonZero, Positive, PositiveSources, PositiveCoverage, DepositedWalls };
enum SweepOperand { Island, FirstRequired, SecondRequired, ThirdRequired, Excluded, OperandCount };
using SweepCoordinate = boost::multiprecision::cpp_rational;
struct Crossing { SweepCoordinate y; int delta; SweepOperand operand; size_t owner; };

IslandCoverage scanline_coverage(std::vector<Crossing> &crossings, size_t required_count,
                                RequiredWinding required_winding, std::vector<int64_t> &walls)
{
    std::sort(crossings.begin(), crossings.end(), [](const Crossing &a, const Crossing &b) { return a.y < b.y; });
    int64_t winding[OperandCount] {};
    std::fill(walls.begin(), walls.end(), 0);
    IslandCoverage result = IslandCoverage::Empty;
    for (size_t begin = 0; begin < crossings.size();) {
        size_t end = begin;
        do {
            const Crossing &c = crossings[end++];
            // A clipped hole can extend just outside its parent. It may
            // subtract from that wall, never from a neighbouring wall.
            if (c.operand == Excluded && !walls.empty()) {
                auto &value = walls[c.owner];
                winding[Excluded] -= value > 0;
                value += c.delta;
                winding[Excluded] += value > 0;
            } else
                winding[c.operand] += c.delta;
        } while (end < crossings.size() && crossings[end].y == crossings[begin].y);
        const bool positive_island = required_winding == RequiredWinding::Positive || required_winding == RequiredWinding::PositiveCoverage;
        const bool in_island = positive_island ? winding[Island] > 0 : winding[Island] != 0;
        if (end < crossings.size() && in_island &&
            std::all_of(winding + FirstRequired, winding + required_count, [required_winding](int64_t count) {
                return required_winding == RequiredWinding::NonZero ? count != 0 : count > 0;
            })) {
            if (required_winding == RequiredWinding::PositiveCoverage ? winding[Excluded] <= 0 : winding[Excluded] == 0)
                return IslandCoverage::Uncovered;
            result = IslandCoverage::Covered;
        }
        begin = end;
    }
    return result;
}

IslandCoverage island_coverage(const ExPolygon &island, std::initializer_list<const ExPolygons *> required,
                               const ExPolygons *excluded = nullptr, bool probe_only = false,
                               RequiredWinding required_winding = RequiredWinding::NonZero)
{
    const BoundingBox bounds = get_extents(island);
    struct Edge {
        Point left, right;
        int delta;
        SweepOperand operand;
        size_t owner;
    };
    std::vector<Edge> edges;
    const auto add_edges = [&](const ExPolygon &polygon, SweepOperand operand, size_t owner = 0) {
        for (size_t i = 0; i < polygon.num_contours(); ++i) {
            const Points &ring = polygon.contour_or_hole(i).points;
            if (ring.empty()) continue;
            const Point *previous = &ring.back();
            for (const Point &next : ring) {
                const Point &a = *previous;
                previous = &next;
                if (a.x() == next.x()) continue;
                const bool forward = a.x() < next.x();
                const Point &left = forward ? a : next;
                const Point &right = forward ? next : a;
                if (left.x() < bounds.max.x() && right.x() > bounds.min.x())
                    edges.push_back({left, right, forward ? 1 : -1, operand, owner});
            }
        }
    };
    add_edges(island, Island);
    size_t required_count = 1; // The candidate island is always required.
    for (const ExPolygons *input : required) {
        if (!input) continue;
        assert(required_count < Excluded);
        const size_t before = edges.size();
        for (const ExPolygon &p : *input)
            if (bounds.overlap(get_extents(p))) add_edges(p, SweepOperand(required_count));
        if (edges.size() == before) return IslandCoverage::Empty;
        ++required_count;
    }
    size_t owners = 0;
    if (excluded)
        for (const ExPolygon &p : *excluded)
            if (bounds.overlap(get_extents(p))) add_edges(p, Excluded, owners++);
    std::vector<int64_t> walls(required_winding == RequiredWinding::DepositedWalls ? owners : 0);

    // A non-integral X cannot coincide with a vertical input edge. An open
    // interval on this line therefore proves positive area. Ordinary remainders
    // only need simple X comparisons and the few edges crossing this line.
    int64_t twice_x = int64_t(bounds.min.x()) + bounds.max.x();
    if (twice_x % 2 == 0) ++twice_x;
    std::vector<Crossing> crossings;
    for (const Edge &e : edges) {
        const int64_t left = 2 * int64_t(e.left.x()), right = 2 * int64_t(e.right.x());
        if (left < twice_x && twice_x < right) {
            const SweepCoordinate y = e.left.y() + SweepCoordinate(int64_t(e.right.y()) - e.left.y()) *
                                                    (twice_x - left) / (right - left);
            crossings.push_back({y, e.delta, e.operand, e.owner});
        }
    }
    IslandCoverage result = scanline_coverage(crossings, required_count, required_winding, walls);
    if (result == IslandCoverage::Uncovered || probe_only) return result;

    // Between consecutive vertices or edge intersections, the crossing order
    // stays fixed. Testing one scanline per open strip covers the whole island,
    // including thin pieces with no grid point inside them.
    struct Line {
        coord_t left, right, bottom, top;
        SweepCoordinate slope, intercept;
        int delta;
        SweepOperand operand;
        size_t owner;
    };
    std::vector<Line> lines;
    std::vector<SweepCoordinate> events;
    lines.reserve(edges.size());
    for (const Edge &e : edges) {
        const coord_t left = std::max(bounds.min.x(), e.left.x()), right = std::min(bounds.max.x(), e.right.x());
        const SweepCoordinate slope = SweepCoordinate(int64_t(e.right.y()) - e.left.y()) / (int64_t(e.right.x()) - e.left.x());
        lines.push_back({left, right, std::min(e.left.y(), e.right.y()), std::max(e.left.y(), e.right.y()),
                         slope, e.left.y() - slope * e.left.x(), e.delta, e.operand, e.owner});
        events.emplace_back(left);
        events.emplace_back(right);
    }
    std::sort(lines.begin(), lines.end(), [](const Line &a, const Line &b) { return a.left < b.left; });
    for (size_t i = 0; i < lines.size(); ++i) {
        const Line &a = lines[i];
        for (size_t j = i + 1; j < lines.size() && lines[j].left < a.right; ++j) {
            const Line &b = lines[j];
            if (a.top < b.bottom || b.top < a.bottom || a.slope == b.slope) continue;
            const SweepCoordinate x = (b.intercept - a.intercept) / (a.slope - b.slope);
            if (b.left < x && x < std::min(a.right, b.right)) events.push_back(x);
        }
    }
    sort_remove_duplicates(events);
    for (size_t i = 1; i < events.size(); ++i) {
        const SweepCoordinate x = (events[i - 1] + events[i]) / 2;
        crossings.clear();
        for (const Line &line : lines) {
            if (line.left >= x) break;
            if (x < line.right) crossings.push_back({line.slope * x + line.intercept, line.delta, line.operand, line.owner});
        }
        const IslandCoverage strip = scanline_coverage(crossings, required_count, required_winding, walls);
        if (strip == IslandCoverage::Uncovered) return strip;
        if (strip == IslandCoverage::Covered) result = strip;
    }
    return result;
}

bool fully_owned(const ExPolygon &piece, const ExPolygons &owner)
{
    const BoundingBox box = get_extents(piece);
    const int64_t cx = int64_t(box.min.x()) + box.max.x();
    const int64_t cy = int64_t(box.min.y()) + box.max.y();
    bool boundary_in_box = false;
    int64_t winding = 0;
    for (const ExPolygon &p : owner) {
        if (!box.overlap(get_extents(p))) continue;
        if (expolygons_match(piece, p)) return true;
        if (boundary_in_box) continue;
        for (size_t i = 0; i < p.num_contours() && !boundary_in_box; ++i) {
            const Points &ring = p.contour_or_hole(i).points;
            if (ring.empty()) continue;
            Point a = ring.back();
            for (const Point &b : ring) {
                // A boundary outside the open box cannot split its interior.
                if (std::min(a.x(), b.x()) < box.max.x() && std::max(a.x(), b.x()) > box.min.x() &&
                    std::min(a.y(), b.y()) < box.max.y() && std::max(a.y(), b.y()) > box.min.y()) {
                    boundary_in_box = true;
                    break;
                }
                const int64_t ay = 2 * int64_t(a.y()), by = 2 * int64_t(b.y());
                if ((ay > cy) != (by > cy)) {
                    // Twice the center coordinates allow half-grid samples.
                    using Integer = boost::multiprecision::int128_t;
                    const Integer side = Integer(int64_t(b.x()) - a.x()) * (cy - ay) -
                                         Integer(int64_t(b.y()) - a.y()) * (cx - 2 * int64_t(a.x()));
                    if (by > ay && side > 0) ++winding;
                    if (by < ay && side < 0) --winding;
                }
                a = b;
            }
        }
    }
    if (!boundary_in_box) return winding != 0;
    return island_coverage(piece, {}, &owner) == IslandCoverage::Covered;
}

// Integer union may return a separate island outside every contributing wall.
void discard_unoccupied_islands(ExPolygons &merged, const std::vector<const ExPolygons *> &sources,
                                const ExPolygons *previous = nullptr)
{
    merged.erase(std::remove_if(merged.begin(), merged.end(), [&](const ExPolygon &island) {
        if (previous && std::any_of(previous->begin(), previous->end(),
            [&](const ExPolygon &p) { return expolygons_match(island, p); })) return false;
        // Test an interior scanline against each source before using the full
        // rational sweep. Ordinary merged walls have an immediate witness.
        for (bool probe_only : {true, false})
            for (const ExPolygons *source : sources)
                if (island_coverage(island, {source}, nullptr, probe_only) == IslandCoverage::Uncovered)
                    return false;
        return true;
    }), merged.end());
}

bool collapsed_wall_cut(const ExPolygon &island, const ExPolygons &subject, const ExPolygons &occupied)
{
    const Points &ring = island.contour.points;
    if (!island.holes.empty() || ring.size() < 3 || island.contour.area() != 0.) return false;

    // A self-crossing outline can have zero signed area and two substantial
    // lobes. Bound the width of the entire ring, including both windings.
    const BoundingBox box = get_extents(island);
    const int axis = int64_t(box.max.x()) - box.min.x() >= int64_t(box.max.y()) - box.min.y() ? 0 : 1;
    const auto ends = std::minmax_element(ring.begin(), ring.end(), [axis](const Point &a, const Point &b) {
        return a[axis] < b[axis];
    });
    const Point &origin = *ends.first, &end = *ends.second;
    const int64_t dx = int64_t(end.x()) - origin.x(), dy = int64_t(end.y()) - origin.y();
    using Integer = boost::multiprecision::int128_t;
    const Integer limit = Integer(model_geometry_tolerance) * std::max(std::abs(dx), std::abs(dy));
    Integer low = 0, high = 0, twice_area = 0;
    int64_t last_x = int64_t(ring.back().x()) - origin.x(), last_y = int64_t(ring.back().y()) - origin.y();
    for (const Point &p : ring) {
        const int64_t x = int64_t(p.x()) - origin.x(), y = int64_t(p.y()) - origin.y();
        const Integer side = Integer(dx) * y - Integer(dy) * x;
        low = std::min(low, side);
        high = std::max(high, side);
        if (high - low > limit) return false;
        twice_area += Integer(last_x) * y - Integer(last_y) * x;
        last_x = x;
        last_y = y;
    }
    if (twice_area != 0 || !union_ex(to_polygons(island), ClipperLib::pftPositive).empty()) return false;

    // Only a newly rounded cut between valid inputs may collapse. Preserve
    // malformed input for the existing source and wall footprint diagnostics.
    const auto valid_input_at_cut = [&](const ExPolygons &input) {
        bool touched = false;
        for (const ExPolygon &part : input) {
            if (!box.overlap(get_extents(part))) continue;
            if (!part.is_valid() || part.area() <= 0.) return false;
            touched = true;
        }
        return touched;
    };
    // The positive lobe must have no interior in the original unassigned
    // material. A folded negative lobe is not another outer wall contour.
    return valid_input_at_cut(subject) && valid_input_at_cut(occupied) &&
        island_coverage(island, {&subject}, &occupied, false, RequiredWinding::Positive) != IslandCoverage::Uncovered;
}

bool native_fold_has_no_wall_path(const ExPolygon &piece)
{
    // Both native perimeter generators simplify their merged surfaces. At the
    // smallest available arc-fitting tolerance, Douglas-Peucker must retain at
    // most a triangle. Coarser tolerances can only keep it or remove vertices.
    const double min_native_tolerance = 0.2 * scaled<double>(EPSILON);
    const ExPolygons isolated {piece};
    for (const ExPolygon &surface : merged_wall_coverage({&isolated})) {
        if (!surface.holes.empty() || !surface.simplify_p(0.).empty() ||
            !surface.simplify_p(min_native_tolerance).empty()) return false;
        Polygon contour = surface.contour;
        contour.douglas_peucker(min_native_tolerance);
        if (contour.size() > 3) return false;
    }
    return true;
}

} // namespace

bool covered_native_empty_wall_fold(const ExPolygon &piece, const ExPolygons &owner)
{
    if (!piece.holes.empty() || piece.contour.size() < 4 || piece.area() <= 0.) return false;
    // A genuine fold has both windings. Its entire positive interior must
    // already belong to the same material, even along a self-crossing keeper.
    ExPolygon reversed = piece;
    reversed.contour.reverse();
    return island_coverage(reversed, {}, nullptr, false, RequiredWinding::Positive) == IslandCoverage::Uncovered &&
           island_coverage(piece, {}, &owner, false, RequiredWinding::PositiveCoverage) == IslandCoverage::Covered &&
           native_fold_has_no_wall_path(piece);
}

std::optional<ExPolygon> lattice_wall_fold(const ExPolygon &piece, double diameter)
{
    if (!piece.holes.empty() || piece.contour.size() != 4 || piece.area() != 0. ||
        !std::isfinite(diameter) || diameter <= 0.) return std::nullopt;
    const BoundingBox bounds = get_extents(piece);
    const int64_t span = std::max(int64_t(bounds.max.x()) - bounds.min.x(), int64_t(bounds.max.y()) - bounds.min.y());
    // Bound the work on malformed input and all the products of coordinate differences below.
    if (span > 4096 || unscale_(span) > diameter || !piece.simplify_p(0.).empty() ||
        !native_fold_has_no_wall_path(piece)) return std::nullopt;

    const Points &ring = piece.contour.points;
    const auto side = [](const Point &a, const Point &b, const Point &p) -> int64_t {
        return (int64_t(b.x()) - a.x()) * (int64_t(p.y()) - a.y()) -
               (int64_t(b.y()) - a.y()) * (int64_t(p.x()) - a.x());
    };
    if (side(ring[0], ring[1], ring[2]) + side(ring[0], ring[2], ring[3]) != 0) return std::nullopt;
    size_t first = 4;
    for (size_t i = 0; i < 2; ++i) {
        const Point &a = ring[i], &b = ring[i + 1], &c = ring[(i + 2) % 4], &d = ring[(i + 3) % 4];
        const int64_t abc = side(a, b, c), abd = side(a, b, d), cda = side(c, d, a), cdb = side(c, d, b);
        if (abc * abd < 0 && cda * cdb < 0) {
            first = abc > 0 ? i : i + 2;
            break;
        }
    }
    if (first == 4) return std::nullopt;
    // Each left half-plane of the three consecutive directed edges bounds the positive triangle.
    // Scan the closed triangle on the integer lattice, without rounding its fractional crossing.
    // Only the low/high endpoints of each column can be vertices of its integer convex hull.
    Points points;
    const auto floor_div = [](int64_t a, int64_t b) { return a / b - (a % b < 0); }; // b > 0
    for (int64_t x = bounds.min.x(); x <= bounds.max.x(); ++x) {
        int64_t low = bounds.min.y(), high = bounds.max.y();
        for (size_t j = 0; j < 3; ++j) {
            const Point &a = ring[(first + j) % 4], &b = ring[(first + j + 1) % 4];
            const int64_t dx = int64_t(b.x()) - a.x();
            const int64_t n = (int64_t(b.y()) - a.y()) * (x - a.x());
            if (dx > 0) low = std::max(low, a.y() - floor_div(-n, dx));
            else if (dx < 0) high = std::min(high, a.y() + floor_div(-n, -dx));
            else if (n > 0) { low = high + 1; break; }
        }
        if (low <= high) {
            points.emplace_back(coord_t(x), coord_t(low));
            if (low != high) points.emplace_back(coord_t(x), coord_t(high));
        }
    }
    ExPolygon hull(Geometry::convex_hull(std::move(points)));
    if (!hull.is_valid() || hull.area() <= 0. || !hull.simplify_p(0.).empty() ||
        !native_fold_has_no_wall_path(hull)) return std::nullopt;
    return hull;
}

bool wall_fold_is_owned(const ExPolygon &fold, const ExPolygons &original, const ExPolygons &effective,
                        const ExPolygons &same_walls, const ExPolygons &blocked)
{
    const auto covered = [](const ExPolygon &lobe, const ExPolygons &area) {
        return island_coverage(lobe, {}, &area, false, RequiredWinding::PositiveCoverage) == IslandCoverage::Covered;
    };
    ExPolygon negative = fold;
    negative.contour.reverse();
    return covered(fold, original) && covered(fold, effective) && covered(negative, same_walls) &&
           island_coverage(fold, {&same_walls}, nullptr, false, RequiredWinding::Positive) != IslandCoverage::Uncovered &&
           island_coverage(fold, {&blocked}, nullptr, false, RequiredWinding::PositiveSources) != IslandCoverage::Uncovered;
}

bool covered_native_empty_wall_residual(const ExPolygon &piece, const ExPolygons &walls, const ExPolygons &original,
                                        const ExPolygons &effective, const ExPolygons &projections)
{
    if (!piece.holes.empty() || piece.contour.size() < 4 || piece.area() != 0. || walls.empty() ||
        !piece.simplify_p(0.).empty() || !native_fold_has_no_wall_path(piece)) return false;

    // The two lobes cancel in signed area. Check both against the original
    // wall inputs, including real holes, without rounding their intersection.
    for (const ExPolygons *demand : {&original, &effective, &projections})
        if (!demand->empty() && island_coverage(piece, {demand}) == IslandCoverage::Uncovered) return false;
    ExPolygon reversed = piece;
    reversed.contour.reverse();
    return island_coverage(piece, {}, &walls, false, RequiredWinding::PositiveCoverage) == IslandCoverage::Covered &&
           island_coverage(reversed, {}, &walls, false, RequiredWinding::PositiveCoverage) == IslandCoverage::Covered;
}

ExPolygons merged_wall_coverage(const std::vector<const ExPolygons *> &sources)
{
    ExPolygons pieces;
    for (const ExPolygons *area : sources) append(pieces, *area);
    ExPolygons merged = union_ex(pieces);
    discard_unoccupied_islands(merged, sources);
    return merged;
}

void extend_occupancy(ExPolygons &occupied, std::vector<const ExPolygons *> &sources, const ExPolygons &next)
{
    if (next.empty()) return;
    sources.push_back(&next);
    if (occupied.empty()) {
        occupied = next;
        return;
    }
    Polygons polygons = to_polygons(occupied);
    polygons_append(polygons, to_polygons(next));
    ExPolygons merged = union_ex(polygons);
    // A repeated cut at a shared edge may generate several copies of
    // the same hole. Keep the void once before another wall is added.
    remove_redundant_holes(merged);
    discard_unoccupied_islands(merged, sources, sources.size() > 2 ? &occupied : nullptr);
    occupied = std::move(merged);
}

void remove_redundant_holes(ExPolygons &area)
{
    for (ExPolygon &island : area) {
        Polygons &holes = island.holes;
        if (holes.size() < 2) continue;
        // Two cuts can describe the same void, even with different rings. A hole
        // inside another hole of this shell would count the removed area twice.
        struct HoleBounds { BoundingBox box; size_t index; };
        std::vector<HoleBounds> bounds;
        bounds.reserve(holes.size());
        for (size_t i = 0; i < holes.size(); ++i)
            bounds.push_back({get_extents(holes[i]), i});
        std::stable_sort(bounds.begin(), bounds.end(), [](const HoleBounds &a, const HoleBounds &b) {
            return a.box.min.x() < b.box.min.x();
        });
        const auto covers = [&](const HoleBounds &outer, const HoleBounds &inner) {
            return outer.box.contains(inner.box) &&
                fully_owned(ExPolygon(holes[inner.index]), {ExPolygon(holes[outer.index])});
        };
        std::vector<bool> redundant(holes.size(), false);
        for (size_t i = 0; i < bounds.size(); ++i) {
            const HoleBounds &a = bounds[i];
            if (redundant[a.index]) continue;
            for (size_t j = i + 1; j < bounds.size() && bounds[j].box.min.x() <= a.box.max.x(); ++j) {
                const HoleBounds &b = bounds[j];
                if (redundant[b.index]) continue;
                if (covers(a, b)) {
                    redundant[b.index] = true;
                } else if (covers(b, a)) {
                    redundant[a.index] = true;
                    break;
                }
            }
        }
        size_t kept = 0;
        for (size_t i = 0; i < holes.size(); ++i) {
            if (redundant[i]) continue;
            if (kept != i) holes[kept] = std::move(holes[i]);
            ++kept;
        }
        holes.resize(kept);
    }
}

ExPolygons wall_difference(const ExPolygons &subject, const ExPolygons &occupied)
{
    if (subject.empty() || occupied.empty()) return subject;
    ExPolygons result = diff_ex(subject, occupied);
    remove_redundant_holes(result);
    return result;
}

ExPolygons geometry_difference(const ExPolygons &subject, const ExPolygons &cover)
{
    if (subject.empty()) return {};
    if (cover.empty()) return subject;
    ExPolygons remaining = diff_ex(subject, cover);
    if (remaining.empty()) return remaining;
    const ExPolygons envelope = offset_ex(cover, float(model_geometry_tolerance),
                                         jtRound, geometry_probe_arc_tolerance);
    remaining.erase(std::remove_if(remaining.begin(), remaining.end(), [&](const ExPolygon &piece) {
        return diff_ex(ExPolygons {piece}, envelope).empty();
    }), remaining.end());
    // A real remainder keeps its original contour. Do not return a difference
    // against the envelope, which would alter printable geometry at every cut.
    return remaining;
}


ExPolygons recovery_remainder(const ExPolygons &source, const ExPolygons &removed)
{
    ExPolygons remaining = diff_ex(source, removed);
    remaining.erase(std::remove_if(remaining.begin(), remaining.end(), [&](const ExPolygon &piece) {
        return island_coverage(piece, {&source}, &removed) != IslandCoverage::Uncovered;
    }), remaining.end());
    return remaining;
}

ExPolygons sampled_material_intersection(const ExPolygons &source, const ExPolygons &assigned)
{
    ExPolygons recorded = intersection_ex(source, assigned);
    recorded.erase(std::remove_if(recorded.begin(), recorded.end(), [&](const ExPolygon &piece) {
        return island_coverage(piece, {&source, &assigned}) != IslandCoverage::Uncovered;
    }), recorded.end());
    return recorded;
}

ExPolygons ownership_intersection(const ExPolygons &a, const ExPolygons &b, const ExPolygons *owner)
{
    const std::array<const ExPolygons *, 3> limits = {&a, &b, owner};
    std::array<std::optional<ExPolygons>, 3> inset_limits;
    const auto contained = [&](const ExPolygon &part) {
        return std::all_of(limits.begin(), limits.end(), [&](const ExPolygons *limit) {
            return !limit || fully_owned(part, *limit);
        });
    };
    const auto clip_to_limits = [&](ExPolygon part, bool use_inset) {
        ExPolygons parts {std::move(part)};
        for (size_t i = 0; i < limits.size() && !parts.empty(); ++i) {
            if (!limits[i]) continue;
            ExPolygons next;
            for (ExPolygon &candidate : parts) {
                if (fully_owned(candidate, *limits[i])) {
                    next.emplace_back(std::move(candidate));
                    continue;
                }
                if (use_inset && !inset_limits[i])
                    inset_limits[i] = offset_ex(*limits[i], -1.f, jtRound, geometry_probe_arc_tolerance);
                append(next, intersection_ex(ExPolygons {candidate}, use_inset ? *inset_limits[i] : *limits[i]));
            }
            parts = std::move(next);
        }
        return parts;
    };
    ExPolygons accepted;
    for (ExPolygon &island : intersection_ex(a, b)) {
        if (!island.is_valid() || island.area() <= 0.) continue;
        if (contained(island)) {
            accepted.emplace_back(std::move(island));
            continue;
        }
        if (island_coverage(island, {&a, &b, owner}) != IslandCoverage::Uncovered) continue;
        for (ExPolygon &cut : clip_to_limits(std::move(island), false)) {
            if (!cut.is_valid() || cut.area() <= 0.) continue;
            if (contained(cut)) {
                accepted.emplace_back(std::move(cut));
                continue;
            }
            // A cut may round a fractional intersection back across a limit.
            // Try that limit's one-grid interior only for the offending piece.
            // Each result must still be contained in all the original inputs.
            for (ExPolygon &core : clip_to_limits(std::move(cut), true))
                if (core.is_valid() && core.area() > 0. && contained(core))
                    accepted.emplace_back(std::move(core));
        }
    }
    return accepted;
}

std::optional<ExPolygons> recover_wall_winding(const ExPolygon &island, const ExPolygons &source)
{
    const ExPolygons rebuilt = union_ex(to_polygons(island), ClipperLib::pftPositive);
    if (rebuilt.empty() || !valid_footprint(rebuilt) ||
        !offset_ex(rebuilt, -float(model_geometry_tolerance), jtRound, geometry_probe_arc_tolerance).empty())
        return std::nullopt;
    // Rounding crossings back to integers can change a hole into a second
    // solid. Keep only a positive-winding outline that stays inside its source
    // and matches the boundary within the existing coordinate precision.
    if (std::all_of(rebuilt.begin(), rebuilt.end(), [&](const ExPolygon &part) { return fully_owned(part, source); }) &&
        geometry_is_covered({island}, rebuilt) && geometry_is_covered(rebuilt, {island}))
        return rebuilt;

    // A hole may cross its outer contour at a material boundary. Only the
    // positive winding is material. Restrict the fallback to an entire hull
    // narrower than coordinate precision, with a positive source witness.
    if (source.empty() || island.holes.empty() || island.area() >= 0. ||
        island_coverage(island, {&source}, nullptr, false, RequiredWinding::Positive) != IslandCoverage::Uncovered)
        return std::nullopt;
    const ExPolygons hull {ExPolygon(Geometry::convex_hull(to_points(island)))};
    if (unscale_(get_extents(hull).size().maxCoeff()) > multi_diameter_grid_nozzle_diameter ||
        !shrink_ex(hull, float(model_geometry_tolerance)).empty() ||
        !geometry_is_covered({island}, rebuilt) || !geometry_is_covered(rebuilt, {island})) return std::nullopt;
    const ExPolygons envelope = offset_ex(source, float(model_geometry_tolerance), jtRound, geometry_probe_arc_tolerance);
    for (const ExPolygon &part : rebuilt)
        if (!fully_owned(part, envelope)) return std::nullopt;
    // Recovered demand is clipped to its original source. The residual pass
    // checks actual material and prior occupancy again on each physical layer.
    ExPolygons pending = sampled_material_intersection(rebuilt, source);
    if (pending.empty() || !valid_footprint(pending) || !geometry_is_covered(pending, rebuilt) ||
        !std::all_of(pending.begin(), pending.end(), [&](const ExPolygon &p) {
            return fully_owned(p, envelope) && has_positive_material_intersection(p, rebuilt, source);
        })) return std::nullopt;
    return pending;
}

ExPolygons unassigned_wall_area(const ExPolygons &eligible, const ExPolygons &assigned)
{
    if (assigned.empty()) return eligible;
    ExPolygons pieces = wall_difference(eligible, assigned);
    // Keep the unmerged positive-winding footprints of taller bands. The
    // integer difference alone cannot prove that an island owns any free area.
    pieces.erase(std::remove_if(pieces.begin(), pieces.end(), [&](const ExPolygon &island) {
        return island_coverage(island, {&eligible}, &assigned) != IslandCoverage::Uncovered ||
               collapsed_wall_cut(island, eligible, assigned);
    }), pieces.end());
    return pieces;
}

std::optional<ExPolygon> resolve_released_wall_fold(const ExPolygon &fold, const ExPolygons &source,
    const ExPolygons &released, const ExPolygons &assigned)
{
    if (released.empty() || !valid_footprint(source) || !valid_footprint(released) ||
        island_coverage(fold, {&source}, nullptr, false, RequiredWinding::Positive) == IslandCoverage::Uncovered)
        return std::nullopt;
    ExPolygon reversed = fold;
    reversed.contour.reverse();
    // The positive lobe was rounded out of the source. The material still to
    // claim lies in the reversed lobe and in the original released blocker.
    if (island_coverage(reversed, {&source, &released}, &assigned, false, RequiredWinding::Positive) != IslandCoverage::Uncovered)
        return std::nullopt;

    for (ExPolygon &piece : intersection_ex(source, released)) {
        const ExPolygons rebuilt{piece};
        if (valid_footprint(rebuilt) && !wall_occupancy_conflicts(rebuilt, assigned) &&
            island_coverage(reversed, {&source, &released, &rebuilt}, nullptr, false, RequiredWinding::Positive) == IslandCoverage::Uncovered &&
            geometry_is_covered(rebuilt, {fold}) && mask_cut_is_covered(fold, source, released, rebuilt))
            return std::move(piece);
    }
    return std::nullopt;
}

bool wall_occupancy_conflicts(const ExPolygons &area, const ExPolygons &occupied)
{
    // Quantizing an edge crossing can produce different integer vertices if
    // subject and clip are swapped. Every producer and consumer uses both.
    return clipped_footprints_overlap(area, occupied, true);
}

// A non-depositing remainder and a physical wall share the same bound
// on clipping noise. Only two depositing walls need the additional
// island-by-island check that no complete feature is printed twice.
static std::optional<double> wall_boundary_cost(const ExPolygons &area, const ExPolygons &occupied,
                                                double line_width, double rounding_mm2)
{
    ExPolygons ab = intersection_ex(area, occupied), ba = intersection_ex(occupied, area);
    const double scale2 = SCALING_FACTOR * SCALING_FACTOR;
    double contact_mm2 = std::max({1., Slic3r::area(ab), Slic3r::area(ba)}) * scale2;
    append(ab, std::move(ba));
    const ExPolygons contacts = union_ex(ab);
    contact_mm2 = std::max(contact_mm2, Slic3r::area(contacts) * scale2);
    const double budget = sub_bead_area_budget(std::min(line_width, double(multi_diameter_grid_nozzle_diameter)));
    if (rounding_mm2 + contact_mm2 > budget ||
        !shrink_ex(contacts, float(model_geometry_tolerance)).empty())
        return std::nullopt;
    return contact_mm2;
}

// A union rounded at each new wall can move a shared edge, or invent a
// triangle where two edges merely pass. Only reconsider coordinate-thin
// contacts, and charge all tolerated contacts to one physical-layer budget.
bool wall_occupancy_conflicts(const ExPolygons &area, const ExPolygons &occupied,
    const std::vector<const ExPolygons *> &sources, double line_width, double &rounding_mm2)
{
    if (!wall_occupancy_conflicts(area, occupied)) return false;
    if (sources.empty()) return true;
    const auto contact = wall_boundary_cost(area, occupied, line_width, rounding_mm2);
    if (!contact) return true;

    // Match the clipped witness to the same two original islands. Positive
    // material contact on a different island cannot corroborate this one.
    for (const ExPolygon &incoming : area) {
        const BoundingBox box = get_extents(incoming);
        const ExPolygons item {incoming};
        for (const ExPolygons *source : sources)
            for (const ExPolygon &prior : *source) {
                if (!box.overlap(get_extents(prior))) continue;
                const ExPolygons owner {prior};
                if (!wall_occupancy_conflicts(item, owner) || !fill_domains_share_interior(item, owner))
                    continue;
                if (wall_remainder_already_assigned(incoming, {&owner}) ||
                    wall_remainder_already_assigned(prior, {&item}))
                    return true;
                // The two real walls may share a sub-coordinate strip at a
                // painted boundary. The rounded intersection can jump across
                // that boundary. Test the actual pair against each interior.
                const auto inside = [&](const ExPolygons &wall) {
                    const ExPolygons core = offset_ex(wall, -float(model_geometry_tolerance), jtRound, geometry_probe_arc_tolerance);
                    return !core.empty() && has_positive_material_intersection(incoming, owner, core);
                };
                if (inside(item) || inside(owner)) return true;
            }
        // An entire feature can be covered across the join of multiple owners.
        if (wall_remainder_already_assigned(incoming, sources))
            return true;
    }
    rounding_mm2 += *contact;
    return false;
}

std::optional<ExPolygons> trim_minor_wall_overlap(const ExPolygons &area, const ExPolygons &occupied,
                                                 double line_width_mm)
{
    if (!std::isfinite(line_width_mm) || line_width_mm <= 0. || area.empty() || occupied.empty() ||
        !valid_footprint(area) || !valid_footprint(occupied))
        return std::nullopt;

    // All pieces of this seam share one budget, including the vertices rounded
    // differently by the two integer clipping orders.
    const double budget = sub_bead_area_budget(line_width_mm) / (SCALING_FACTOR * SCALING_FACTOR);
    const ExPolygons owners = union_ex(occupied);
    ExPolygons contacts = intersection_ex(area, owners);
    append(contacts, intersection_ex(owners, area));
    contacts = union_ex(contacts);
    const double contact_area = Slic3r::area(contacts);
    if (!(contact_area > 0. && contact_area <= budget)) return std::nullopt;

    // A fully or mostly embedded island belongs to a separate feature, even
    // when its whole footprint would fit within the area budget.
    const BoundingBox bounds = get_extents(contacts);
    const auto mostly_covered = [&](const ExPolygon &island) {
        return bounds.overlap(get_extents(island)) &&
               Slic3r::area(intersection_ex(ExPolygons{island}, contacts)) >= 0.5 * island.area();
    };
    if (std::any_of(area.begin(), area.end(), mostly_covered) ||
        std::any_of(occupied.begin(), occupied.end(), mostly_covered))
        return std::nullopt;

    // Only recut islands touched by the seam. One integer coordinate of
    // clearance prevents a rounded intersection from recreating the overlap.
    const ExPolygons clip = offset_ex(contacts, 1.f, jtSquare);
    ExPolygons cleared;
    for (const ExPolygon &island : area) {
        const ExPolygons piece{island};
        if (!bounds.overlap(get_extents(island)) || intersection_ex(piece, contacts).empty()) {
            cleared.push_back(island);
            continue;
        }
        ExPolygons remainder = diff_ex(piece, clip);
        if (remainder.size() != 1 || remainder.front().holes.size() != island.holes.size() || !valid_footprint(remainder) ||
            remainder.front().area() < 0.5 * island.area() || !geometry_is_covered(remainder, piece))
            return std::nullopt;
        append(cleared, std::move(remainder));
    }
    const double removed = Slic3r::area(area) - Slic3r::area(cleared);
    if (!(removed > 0. && removed <= budget) || wall_occupancy_conflicts(cleared, owners))
        return std::nullopt;
    return cleared;
}

// Boolean cuts along a painted boundary can leave a detached contour with
// no native wall path. Resolve it here, while we still have the individual
// earlier walls and the original paint. Never relax final occupancy checks.
void WallSeamRepair::trim_collapsed_cuts(const ModelWallPlan &plan, ModelWallPatch &patch,
    const std::vector<std::vector<ModelWallPatch *>> &by_layer, const std::function<void()> &cancel)
{
    if (patch.area.empty() || patch.recovery_index) return;
    const auto &region = plan.regions[patch.region];
    if (region.original.size() != by_layer.size() || region.effective.size() != by_layer.size() ||
        patch.band.bottom_layer > patch.band.top_layer || patch.band.top_layer >= by_layer.size() ||
        trimmed_mm2.size() != by_layer.size()) return;
    const double diameter = region.nozzle.diameter;
    const double budget = sub_bead_area_budget(std::min(diameter, double(multi_diameter_grid_nozzle_diameter)));
    const double unit = SCALING_FACTOR * SCALING_FACTOR;
    // Check generated positive slivers against individual walls before
    // testing the rounded union. Never discard an original island.
    const auto fragment = [&](const ExPolygon &part) {
        if (!part.holes.empty() || part.contour.size() < 3) return false;
        const double net = part.area();
        if (!(net > 0. && net * unit <= budget)) return false;
        const BoundingBox bounds = get_extents(part);
        const double span2 = bounds.size().cast<double>().squaredNorm() * unit;
        const ExPolygon hull(Geometry::convex_hull(part.contour.points));
        const ExPolygons candidate {part};
        double charge = hull.area() * unit;
        if (!(charge > 0. && charge <= budget) ||
            (span2 > budget && !shrink_ex({hull}, float(model_geometry_tolerance)).empty())) {
            // A projected crescent can have a large, mostly empty hull. Bound
            // every lobe without cancellation and require that the entire cut
            // disappears at one percent of the finer nozzle radius.
            charge = sparse_tip_area_bound(part.contour.points, hull.area()) * unit;
            const double finer = std::min(diameter, double(multi_diameter_grid_nozzle_diameter));
            if (!(charge > 0. && charge <= budget) ||
                !shrink_ex(candidate, float(0.005 * finer / SCALING_FACTOR)).empty()) return false;
        }
        bool contact = false;
        for (size_t i = patch.band.bottom_layer; i <= patch.band.top_layer; ++i) {
            if (cancel) cancel();
            if (trimmed_mm2[i] + charge > budget ||
                std::any_of(region.original[i].begin(), region.original[i].end(),
                            [&](const ExPolygon &p) { return expolygons_match(p, part); })) return false;
            if (contact) continue;
            for (const ModelWallPatch *other : by_layer[i]) {
                if (other == &patch) continue;
                // Check individual islands. An aggregate union may erase
                // the same witness that remains in the original pair.
                contact = std::any_of(other->area.begin(), other->area.end(), [&](const ExPolygon &p) {
                    return bounds.overlap(get_extents(p)) && wall_occupancy_conflicts(candidate, {p});
                });
                if (contact) break;
            }
            // A folded cut that disappears even at zero simplification
            // tolerance can straddle more than one projected wall.
            if (!contact && part.simplify_p(0.).empty()) {
                std::vector<const ExPolygons *> earlier;
                for (const ModelWallPatch *prior : by_layer[i]) {
                    if (prior == &patch) break;
                    earlier.push_back(&prior->area);
                }
                contact = wall_remainder_already_assigned(part, earlier);
            }
        }
        if (!contact) return false;
        for (size_t i = patch.band.bottom_layer; i <= patch.band.top_layer; ++i) trimmed_mm2[i] += charge;
        BOOST_LOG_TRIVIAL(info) << "[K3 wall fragment] object=" << plan.evidence.object_id
            << " patch=" << patch.id << " bound_mm2=" << charge;
        return true;
    };
    patch.area.erase(std::remove_if(patch.area.begin(), patch.area.end(), fragment), patch.area.end());
    if (patch.area.size() < 2 || patch.height_policy != ModelHeightPolicy::Normal) return;
    if (std::none_of(patch.area.begin(), patch.area.end(), [&](const ExPolygon &p) {
            return p.area() * unit >= minimum_recovery_area_mm2(diameter);
        })) return;
    const auto redundant = [&](const ExPolygon &part) {
        const double area = part.area();
        if (!part.holes.empty() || area == 0. || std::abs(area) * unit > budget ||
            get_extents(part).size().cast<double>().squaredNorm() * unit >= diameter * diameter ||
            !part.simplify_p(0.).empty()) return false;
        if (cancel) cancel();
        const ExPolygon hull(Geometry::convex_hull(part.contour.points));
        const double charge = hull.area() * unit;
        if (!(charge > 0. && charge <= budget) || !shrink_ex({hull}, float(model_geometry_tolerance)).empty() ||
            !native_fold_has_no_wall_path(part)) return false;
        const bool inverted = area < 0.;
        if (inverted && (hull.area() != -area ||
            island_coverage(part, {}, nullptr, false, RequiredWinding::Positive) != IslandCoverage::Empty)) return false;
        const ExPolygons candidate{inverted ? hull : part};
        const auto unchanged = [&](const ExPolygons &source) {
            return std::any_of(source.begin(), source.end(), [&](const ExPolygon &p) {
                return expolygons_match(p, candidate.front());
            });
        };
        bool contact = false;
        for (size_t i = patch.band.bottom_layer; i <= patch.band.top_layer; ++i) {
            if (cancel) cancel();
            if (trimmed_mm2[i] + charge > budget || unchanged(region.original[i]) || unchanged(region.effective[i]))
                return false;
            if (inverted) {
                if (!wall_remainder_already_assigned(hull, {&region.original[i]}) ||
                    !wall_remainder_already_assigned(hull, {&region.effective[i]})) return false;
                for (const auto &other : plan.regions)
                    if (other.nozzle.filament_id != region.nozzle.filament_id &&
                        fill_domains_share_interior(candidate, other.effective[i])) return false;
            }

            bool covered = false;
            for (const auto *prior : by_layer[i]) {
                if (prior == &patch) break;
                if (inverted) {
                    // A negative outer ring must retrace the same material's
                    // boundary on every layer, within integer clipping precision.
                    if (prior->region != patch.region || !diff_ex(candidate, prior->area).empty()) continue;
                    const auto common = intersection_ex(candidate, prior->area);
                    if (common.size() != 1 || !expolygons_match(common.front(), hull)) continue;
                    const auto envelope = offset_ex(prior->area, float(model_geometry_tolerance));
                    covered = wall_remainder_already_assigned(hull, {&envelope});
                    if (covered) break;
                } else {
                    double rounding = 0.;
                    if (wall_occupancy_conflicts(candidate, prior->area, {&prior->area}, diameter, rounding)) {
                        contact = true;
                        break;
                    }
                }
            }
            if (inverted && !covered) return false;
        }
        if (!inverted && !contact) return false;
        for (size_t i = patch.band.bottom_layer; i <= patch.band.top_layer; ++i) trimmed_mm2[i] += charge;
        BOOST_LOG_TRIVIAL(info) << "[K3 wall seam] object=" << plan.evidence.object_id << " region=" << patch.region
            << " layers=[" << patch.band.bottom_layer << ',' << patch.band.top_layer << "] collapsed_mm2=" << charge;
        return true;
    };
    patch.area.erase(std::remove_if(patch.area.begin(), patch.area.end(), redundant), patch.area.end());
}

bool WallSeamRepair::trim_neighbors(const ModelWallPlan &plan, size_t region, const LayerBand &band, ExPolygons &area,
    const std::vector<const ModelWallPatch *> &neighbors, const std::vector<ExPolygons> &occupied,
    const std::function<void()> &cancel)
{
    const auto wall_width = [&](size_t r, const LayerBand &span) -> double {
        if (!object) return plan.regions[r].nozzle.diameter;
        const bool bed = span.bottom_layer == 0 && std::abs(plan.grid.bottom_z) <= EPSILON;
        return object->printing_region(r).flow(*object, frExternalPerimeter, span.span.height, bed,
            plan.outer_wall_width[span.top_layer]).width();
    };
    double width = wall_width(region, band);
    const auto filament = plan.regions[region].nozzle.filament_id;
    const BoundingBox bounds = get_extents(area);
    ExPolygons blockers;
    for (const auto *prior : neighbors) {
        if (cancel) cancel();
        for (const ExPolygon &part : prior->area) {
            if (!bounds.overlap(get_extents(part))) continue;
            const ExPolygons neighbor{part};
            if (intersection_ex(area, neighbor).empty() && intersection_ex(neighbor, area).empty()) continue;
            if (plan.regions[prior->region].nozzle.filament_id == filament) return false;
            blockers.push_back(part);
            width = std::min(width, wall_width(prior->region, prior->band));
        }
    }
    auto clear = trim_minor_wall_overlap(area, blockers, width);
    if (!clear) return false;
    if (trimmed_mm2.empty()) trimmed_mm2.assign(occupied.size(), 0.);
    const double removed = (Slic3r::area(area) - Slic3r::area(*clear)) * SCALING_FACTOR * SCALING_FACTOR;
    for (size_t i = band.bottom_layer; i <= band.top_layer; ++i)
        if (trimmed_mm2[i] + removed > sub_bead_area_budget(width) || wall_occupancy_conflicts(*clear, occupied[i]))
            return false;
    for (size_t i = band.bottom_layer; i <= band.top_layer; ++i) trimmed_mm2[i] += removed;
    area = std::move(*clear);
    BOOST_LOG_TRIVIAL(debug) << "[K3 wall seam] object=" << plan.evidence.object_id << " region=" << region
        << " layers=[" << band.bottom_layer << ',' << band.top_layer << "] trimmed_mm2=" << removed;
    return true;
}

std::optional<ExPolygons> trim_wall_seam(const ExPolygons &area, const ExPolygons &occupied,
                                         const ExPolygons *source_before_clipping)
{
    const float precision = float(model_geometry_tolerance);
    const ExPolygons occupied_core = offset_ex(occupied, -precision, jtRound, geometry_probe_arc_tolerance);
    bool has_source_exclusion = false;
    ExPolygons excluded_slivers;
    // A cut can coincide with an established wall edge. It must never open an
    // interior slot to accommodate a separate, genuinely thin wall.
    const BoundingBox bounds = get_extents(area);
    for (const ExPolygon &previous : occupied) {
        if (!bounds.overlap(get_extents(previous))) continue;
        const ExPolygons wall {previous};
        if (!wall_occupancy_conflicts(area, wall)) continue;
        const bool enclosed = bounds.contains(get_extents(previous)) && fully_owned(previous, area);
        const bool narrow = offset_ex(wall, -precision, jtRound, geometry_probe_arc_tolerance).empty();
        if (!enclosed && !narrow) continue;
        // A cut at another Z may round an edge into a pre-existing hole.
        // Distinguish it from a real embedded wall using the original
        // footprint, before that cut, with an exact positive-area query.
        if (!source_before_clipping || island_coverage(previous, {source_before_clipping}) == IslandCoverage::Uncovered)
            return std::nullopt;
        has_source_exclusion = true;
        if (narrow) excluded_slivers.push_back(previous);
    }
    const auto preserves_area = [&](const ExPolygons &clear) {
        return !clear.empty() && valid_footprint(clear) && geometry_is_covered(area, clear) &&
               geometry_is_covered(clear, area);
    };
    const auto acceptable = [&](const ExPolygons &clear) {
        return preserves_area(clear) && !wall_occupancy_conflicts(clear, occupied);
    };
    ExPolygons current = area;
    if (has_source_exclusion) {
        if (!geometry_is_covered(area, *source_before_clipping)) return std::nullopt;
        ExPolygons boundary = intersection_ex(area, occupied);
        append(boundary, intersection_ex(occupied, area));
        boundary = union_ex(to_polygons(boundary));
        if (!boundary.empty() && offset_ex(boundary, -precision, jtRound, geometry_probe_arc_tolerance).empty()) {
            ExPolygons clear = wall_difference(area, boundary);
            if (acceptable(clear)) return clear;
        }
        // A sub-grid sliver can be wholly inside the rounded wall even though
        // its anchor excludes that sliver. Give only those prior islands one
        // coordinate of clearance before reconciling the remaining edge seam.
        if (!excluded_slivers.empty()) {
            ExPolygons clear = wall_difference(area, offset_ex(excluded_slivers, 1.f, jtSquare));
            if (preserves_area(clear) && !wall_occupancy_conflicts(clear, excluded_slivers)) {
                if (!wall_occupancy_conflicts(clear, occupied)) return clear;
                current = std::move(clear);
            }
        }
    }
    if (occupied_core.empty()) return std::nullopt;
    // An integer cut can leave a second seam at its new intersection vertices.
    // Recompute that seam locally. Do not erode the complete incoming wall.
    for (unsigned pass = 0; pass < 2; ++pass) {
        const ExPolygons core = offset_ex(current, -precision, jtRound, geometry_probe_arc_tolerance);
        ExPolygons common = intersection_ex(current, occupied);
        append(common, intersection_ex(occupied, current));
        ExPolygons seam;
        for (ExPolygon &p : common) {
            const ExPolygons contact {p};
            if (!intersection_ex(contact, core).empty() || !intersection_ex(contact, occupied_core).empty())
                seam.emplace_back(std::move(p));
        }
        if (seam.empty() ||
            !offset_ex(union_ex(to_polygons(seam)), -precision, jtRound, geometry_probe_arc_tolerance).empty())
            return std::nullopt;

        ExPolygons exact = wall_difference(current, seam);
        if (acceptable(exact)) return exact;
        // Half one integer unit rounds only the ambiguous intersection
        // outwards. Square joins also bound the displacement at acute tips.
        ExPolygons rounded = wall_difference(current, offset_ex(seam, 0.5f, jtSquare));
        if (acceptable(rounded)) return rounded;
        if (exact.empty() || !valid_footprint(exact)) return std::nullopt;
        current = std::move(exact);
    }
    return std::nullopt;
}

bool deposited_walls_cover(const ExPolygon &piece, const ExPolygons &deposited)
{
    return !deposited.empty() && island_coverage(piece, {}, &deposited, false,
        RequiredWinding::DepositedWalls) == IslandCoverage::Covered;
}

static ExPolygons nearby_walls(const ExPolygon &piece, const std::vector<const ExPolygons *> &contributors)
{
    const BoundingBox bounds = get_extents(piece);
    ExPolygons previous;
    for (const ExPolygons *wall : contributors)
        for (const ExPolygon &part : *wall)
            if (bounds.overlap(get_extents(part))) previous.push_back(part);
    return previous;
}

bool wall_remainder_already_assigned(const ExPolygon &piece, const std::vector<const ExPolygons *> &contributors)
{
    const ExPolygons previous = nearby_walls(piece, contributors);
    return island_coverage(piece, {}, &previous) == IslandCoverage::Covered;
}

std::optional<ExPolygons> resolve_wall_seam(const ExPolygon &island, const ExPolygons &slab,
                                            const ExPolygons &material, const std::vector<const ExPolygons *> &contributors)
{
    const ExPolygons piece {island};
    ExPolygons previous;
    const BoundingBox bounds = get_extents(island);
    for (const ExPolygons *wall : contributors) {
        if (wall_occupancy_conflicts(piece, *wall)) return std::nullopt;
        for (const ExPolygon &part : *wall)
            if (bounds.overlap(get_extents(part))) previous.push_back(part);
    }
    // The unmerged positive-winding wall footprints represent their exact union.
    // A thin piece completely covered across an internal seam is still a duplicate.
    if (island_coverage(island, {}, &previous) != IslandCoverage::Uncovered) return std::nullopt;
    if (island_coverage(island, {&slab, &material}, &previous) != IslandCoverage::Uncovered) return ExPolygons{};

    const ExPolygons owned = ownership_intersection(piece, slab, &material);
    const auto exclusive = [&](const ExPolygon &p) {
        return fully_owned(p, owned) && island_coverage(p, {&previous}) != IslandCoverage::Uncovered;
    };
    ExPolygons result;
    std::optional<ExPolygons> guard;
    for (ExPolygon &part : wall_difference(owned, previous)) {
        if (exclusive(part)) {
            result.emplace_back(std::move(part));
        } else {
            // A fractional intersection may round back over a wall boundary.
            // Only this ambiguous cut uses a one-coordinate guard. Accept a
            // representable remainder only after rechecking the original inputs.
            if (!guard) guard = offset_ex(previous, 1.f, jtRound, geometry_probe_arc_tolerance);
            for (ExPolygon &cut : wall_difference({part}, *guard))
                if (exclusive(cut)) result.emplace_back(std::move(cut));
        }
    }
    return result;
}

bool has_positive_material_intersection(const ExPolygon &island, const ExPolygons &a, const ExPolygons &b)
{
    return island_coverage(island, {&a, &b}, nullptr, false, RequiredWinding::Positive) == IslandCoverage::Uncovered;
}

bool fill_domains_share_interior(const ExPolygons &a, const ExPolygons &b)
{
    // The rational scan is only used after integer clipping reports a conflict.
    // Every open area shared by these two original domains is a real duplicate.
    const bool probe_a = Slic3r::area(a) <= Slic3r::area(b);
    const ExPolygons &probe = probe_a ? a : b;
    const ExPolygons &other = probe_a ? b : a;
    return std::any_of(probe.begin(), probe.end(), [&](const ExPolygon &piece) {
        return island_coverage(piece, {&other}, nullptr, false, RequiredWinding::Positive) == IslandCoverage::Uncovered;
    });
}

bool mask_cut_is_covered(const ExPolygon &cut, const ExPolygons &a, const ExPolygons &b, const ExPolygons &restored)
{
    // A folded cut can have either winding. Its source surfaces determine
    // which lobes actually contain material that the mask must retain.
    const auto covered = [&](const ExPolygons &mask) {
        return island_coverage(cut, {&a, &b}, &mask, false, RequiredWinding::PositiveSources) != IslandCoverage::Uncovered;
    };
    if (covered(restored)) return true;
    if (restored.empty()) return false;
    const ExPolygons envelope = offset_ex(restored, float(model_geometry_tolerance), jtRound, geometry_probe_arc_tolerance);
    return !envelope.empty() && covered(envelope);
}

double degenerate_cut_bound(const ExPolygon &part)
{
    Points vertices = part.contour.points;
    for (const Polygon &hole : part.holes) append(vertices, hole.points);
    if (vertices.size() < 3) return std::numeric_limits<double>::infinity();
    const double hull = Geometry::convex_hull(std::move(vertices)).area();
    // Displaced holes and curved needles can enclose mostly empty space
    // in their hull. Sum the ring bounds without winding cancellation.
    double lobes = sparse_tip_area_bound(part.contour.points, hull);
    for (const Polygon &hole : part.holes) lobes += sparse_tip_area_bound(hole.points, hull);
    return std::max(1., std::min(hull, lobes));
}

void trim_degenerate_wall_cuts(const ModelWallPlan &plan, size_t region, const LayerBand &band, ExPolygons &area,
                               std::vector<double> &used_mm2, const std::function<void()> &cancel)
{
    if (region >= plan.regions.size() || band.bottom_layer > band.top_layer ||
        band.top_layer >= used_mm2.size() || band.top_layer >= plan.regions[region].original.size()) return;
    const auto &owner = plan.regions[region];
    const double budget = sub_bead_area_budget(std::min(owner.nozzle.diameter, double(multi_diameter_grid_nozzle_diameter)));
    const double unit = SCALING_FACTOR * SCALING_FACTOR;
    const auto collapsed = [&](const ExPolygon &part) {
        const double net = part.area();
        if ((net > 0. && part.is_valid()) || !std::isfinite(net) || std::abs(net) * unit > budget) return false;
        if (cancel) cancel();
        const double bound = degenerate_cut_bound(part) * unit;
        if (!(bound <= budget)) return false;
        for (size_t i = band.bottom_layer; i <= band.top_layer; ++i) {
            if (used_mm2[i] + bound > budget ||
                std::any_of(owner.original[i].begin(), owner.original[i].end(),
                    [&](const ExPolygon &original) { return expolygons_match(original, part); })) return false;
        }
        for (size_t i = band.bottom_layer; i <= band.top_layer; ++i) used_mm2[i] += bound;
        BOOST_LOG_TRIVIAL(info) << "[K3 degenerate wall cut] object=" << plan.evidence.object_id
            << " region=" << region << " first=" << band.bottom_layer << " last=" << band.top_layer << " bound_mm2=" << bound;
        return true;
    };
    area.erase(std::remove_if(area.begin(), area.end(), collapsed), area.end());
}

double collapsed_ring_bound(const Polygon &ring)
{
    if (ring.points.size() < 3) return std::numeric_limits<double>::infinity();
    const Polygon hull = Geometry::convex_hull(ring.points);
    if (hull.points.size() < 3) return 1.;
    if (!shrink_ex(ExPolygons{ExPolygon(hull)}, float(model_geometry_tolerance)).empty())
        return std::numeric_limits<double>::infinity();
    return std::max(1., hull.area());
}

bool geometry_is_covered(const ExPolygons &subject, const ExPolygons &cover)
{
    return geometry_difference(subject, cover).empty();
}

namespace {
bool clipped_footprints_overlap(const ExPolygons &a, const ExPolygons &b, bool both_orders)
{
    if (a.empty() || b.empty()) return false;
    ExPolygons common = intersection_ex(a, b);
    if (common.empty()) {
        if (!both_orders) return false;
        common = intersection_ex(b, a);
        if (common.empty()) return false;
        both_orders = false;
    }
    const ExPolygons a_interior = offset_ex(a, -float(model_geometry_tolerance),
                                           jtRound, geometry_probe_arc_tolerance);
    if (!intersection_ex(common, a_interior).empty()) return true;
    const ExPolygons b_interior = offset_ex(b, -float(model_geometry_tolerance),
                                           jtRound, geometry_probe_arc_tolerance);
    if (!intersection_ex(common, b_interior).empty()) return true;
    if (both_orders) {
        const ExPolygons reverse = intersection_ex(b, a);
        if (!reverse.empty() && (!intersection_ex(reverse, b_interior).empty() ||
                                 !intersection_ex(reverse, a_interior).empty()))
            return true;
    }
    // The eroded operands and containment below are identical in both orders.
    // A contained/duplicate island remains an overlap even if it is too thin
    // to survive erosion. Clipping may round BOTH intersection and difference
    // of a sub-grid island to empty, so an empty difference alone is not proof
    // of containment. Require intersection evidence from that SAME island;
    // another component's common area must not turn a disjoint sliver into an
    // overlap when separately accepted pieces are later checked as a batch.
    const auto contains_island = [](const ExPolygons &islands, const ExPolygons &other) {
        std::vector<BoundingBox> bounds;
        bounds.reserve(other.size());
        for (const ExPolygon &part : other)
            bounds.push_back(get_extents(part));
        return std::any_of(islands.begin(), islands.end(), [&](const ExPolygon &island) {
            const BoundingBox box = get_extents(island);
            if (std::none_of(bounds.begin(), bounds.end(), [&](const BoundingBox &bound) {
                return box.overlap(bound);
            })) return false;
            // Keep the full clipping operands and original order for contact
            // at integer precision, including folded and sub-coordinate edges.
            const ExPolygons candidate {island};
            return !intersection_ex(candidate, other).empty() && diff_ex(candidate, other).empty() &&
                   island_coverage(island, {}, &other) == IslandCoverage::Covered;
        });
    };
    if (contains_island(a, b) || contains_island(b, a)) return true;
    // Treat only a common sliver along BOTH boundaries as below clipping precision.
    return false;
}

} // namespace

bool geometry_has_overlap(const ExPolygons &a, const ExPolygons &b)
{
    return clipped_footprints_overlap(a, b, false);
}

std::optional<double> fill_boundary_fraction(const ModelFillBand &incoming, const ModelFillBand &owner,
                                             const std::function<void()> &cancel, std::vector<bool> *boundary_islands)
{
    if (boundary_islands) boundary_islands->assign(incoming.area.size(), false);
    const bool same_material = incoming.nozzle.filament_id == owner.nozzle.filament_id;
    const bool sparse = incoming.includes_sparse && !incoming.includes_solid && incoming.solid_required.empty();
    // A recovered solid may share a rounded edge with the solid donor.
    // Preserve all material and region boundaries when checking that pair.
    const bool solid_pair = same_material && incoming.includes_solid && owner.includes_solid;
    if (incoming.region != owner.region || (!sparse && !solid_pair) || (!same_material && !owner.includes_solid))
        return std::nullopt;

    // Test original pairs. A union with a third owner can round a shared edge
    // into the interior. Material and solid boundaries require both cores clear.
    const double width = std::min(incoming.nozzle.diameter, owner.nozzle.diameter) / SCALING_FACTOR;
    if (!(width > 0.) || !std::isfinite(width)) return std::nullopt;
    const double budget = sub_bead_area_budget(width);
    const auto bounds = get_extents(owner.area);
    const auto core = offset_ex(owner.area, -float(model_geometry_tolerance), jtRound, geometry_probe_arc_tolerance);
    if (core.empty()) return std::nullopt;

    const auto boundary_cost = [&](const ExPolygons &part) -> std::optional<double> {
        // A same-material sparse owner may contain sub-grid needles on the
        // boundary. Never extend this exception to a contained solid island.
        if ((owner.includes_solid || !same_material) && clipped_footprints_overlap(part, owner.area, true))
            return std::nullopt;
        const auto inner = offset_ex(part, -float(model_geometry_tolerance), jtRound, geometry_probe_arc_tolerance);
        if (inner.empty()) return std::nullopt;
        const bool reaches_new = fill_domains_share_interior(inner, owner.area);
        const bool reaches_old = fill_domains_share_interior(part, core);
        const ExPolygons forward = intersection_ex(part, owner.area);
        const ExPolygons reverse = intersection_ex(owner.area, part);
        // A folded edge of an earlier sparse cut can project inside a later
        // island even when there is no interior to that edge. Keep this case
        // local to the same sparse material. Reject a two-sided penetration,
        // a surviving core, or a material/solid boundary.
        if (reaches_new || reaches_old) {
            if (!same_material || !sparse || owner.includes_solid || !owner.includes_sparse ||
                (reaches_new && reaches_old) || (forward.empty() && reverse.empty()) ||
                !shrink_ex(forward, float(model_geometry_tolerance)).empty() ||
                !shrink_ex(reverse, float(model_geometry_tolerance)).empty())
                return std::nullopt;
        }

        // Rational crossings may round away in one or both clipping orders.
        // Charge at least one square grid unit even in that case.
        const double cost = std::max({1., Slic3r::area(forward), Slic3r::area(reverse)});
        if (!(cost < 0.5 * part.front().area()) || !(cost <= budget)) return std::nullopt;
        return cost;
    };

    double total = 0.;
    bool intrusion = false;
    for (size_t i = 0; i < incoming.area.size(); ++i) {
        if (cancel) cancel();
        if (!get_extents(incoming.area[i]).overlap(bounds)) continue;
        const ExPolygons part{incoming.area[i]};
        if (!fill_domains_share_interior(part, owner.area)) continue;
        const auto cost = boundary_cost(part);
        if (!cost) {
            if (!boundary_islands) return std::nullopt;
            intrusion = true;
            continue;
        }
        if (boundary_islands) (*boundary_islands)[i] = true;
        total += *cost;
        if (!boundary_islands && total > budget) return std::nullopt;
    }
    if (intrusion || !(total > 0. && total <= budget)) return std::nullopt;
    return total / budget;
}

ExPolygons sparse_fill_outside_solid(const ExPolygons &area, const ExPolygons &solid_required)
{
    return diff_ex(area, solid_required, ApplySafetyOffset::Yes);
}

namespace {

// Final fill groups use the same safety offset as native group_fills(). Only
// their coverage relation accepts that documented boundary treatment. Keep
// ownership and overlap tests at the smaller integer-clipping tolerance.
ExPolygons fill_partition_difference(const ExPolygons &subject, const ExPolygons &cover)
{
    if (subject.empty()) return {};
    if (cover.empty()) return subject;
    ExPolygons missing = diff_ex(subject, cover);
    if (missing.empty()) return missing;
    const ExPolygons envelope = offset_ex(cover, ClipperSafetyOffset);
    missing.erase(std::remove_if(missing.begin(), missing.end(), [&](const ExPolygon &piece) {
        // Native safety clipping and its coverage envelope both round vertices
        // to integer coordinates. Apply the existing clipping precision here
        // too; an exact inverse offset can otherwise reject a one-unit edge.
        return geometry_is_covered(ExPolygons {piece}, envelope);
    }), missing.end());
    return missing;
}

// Measure only the part outside both permitted envelopes. Keep the original
// contours for ownership, extrusion and per-layer area accounting.
ExPolygons fill_partition_uncovered_residual(const ExPolygons &subject, const ExPolygons &cover)
{
    if (subject.empty() || cover.empty()) return subject;
    const ExPolygons safety_envelope = offset_ex(cover, ClipperSafetyOffset);
    const ExPolygons envelope = offset_ex(safety_envelope, float(model_geometry_tolerance),
                                         jtRound, geometry_probe_arc_tolerance);
    return diff_ex(subject, envelope);
}

// A rounded intersection can leave a tiny tip on an otherwise printable
// face. Measure just the tip, require attachment to the domain, and share
// the fine-layer budget with the earlier domain contacts.
std::optional<double> fill_surface_edge_fraction(const ExPolygons &face, const ModelFillBand &domain)
{
    if (!valid_footprint(face)) return std::nullopt;
    const ExPolygons excess = geometry_difference(face, domain.area);
    if (excess.empty()) return 0.;
    const double limit = sub_bead_area_budget(domain.nozzle.diameter / SCALING_FACTOR);
    double cost = 0.;
    for (const auto &part : excess)
        cost += get_extents(part).size().cast<double>().squaredNorm();
    if (!(cost > 0. && cost <= limit && cost < 0.5 * Slic3r::area(face)) ||
        !valid_footprint(excess) || !shrink_ex(excess, float(model_geometry_tolerance)).empty() ||
        !diff_ex(excess, offset_ex(domain.area, ClipperSafetyOffset, jtRound, geometry_probe_arc_tolerance)).empty())
        return std::nullopt;
    return cost / limit;
}

// Clipping against several faces together can cover a complete needle
// even when neither direction intersects any single face at grid precision.
// Keep that face for the independent coverage check.
std::optional<double> joined_face_fraction(const ModelWallPlan &plan, const std::vector<size_t> &indices,
    size_t current, const ExPolygons &area, const std::function<void()> &cancel)
{
    const auto &face = plan.fill_patches[current];
    const auto &piece = face.surface.expolygon;
    const double limit = sub_bead_area_budget(face.nozzle.diameter / SCALING_FACTOR);
    if (!piece.holes.empty() || piece.area() > limit) return std::nullopt;
    const double bound = collapsed_ring_bound(piece.contour);
    if (!(bound <= limit)) return std::nullopt;
    const BoundingBox box = get_extents(piece);
    for (size_t i : indices) {
        if (i == current) break;
        if (cancel) cancel();
        const auto &peer = plan.fill_patches[i].surface;
        if (!box.overlap(get_extents(peer.expolygon))) continue;
        const ExPolygons parent{peer.expolygon};
        if (!intersection_ex(area, parent).empty() || !intersection_ex(parent, area).empty())
            return std::nullopt;
        if (!fill_domains_share_interior(area, parent)) continue;
        // Only a common edge of the same role is ambiguous. A thin island
        // inside a real track, or a solid/sparse conflict, stays an error.
        if (peer.surface_type != face.surface.surface_type || peer.expolygon.area() <= limit ||
            fill_domains_share_interior(area, offset_ex(parent, -float(model_geometry_tolerance),
                                                        jtRound, geometry_probe_arc_tolerance)))
            return std::nullopt;
    }
    return bound / limit;
}

// Offset then difference is not an exact inverse of native safety
// clipping. Bound the protrusions beyond both permitted envelopes.
bool charge_coverage_edge(const ExPolygons &gap, const ExPolygons &printed, double diameter, double &charge)
{
    if (gap.empty()) return true;
    if (printed.empty() || !valid_footprint(gap)) return false;
    const double limit = sub_bead_area_budget(diameter);
    const ExPolygons tips = fill_partition_uncovered_residual(gap, printed);
    for (const ExPolygon &tip : tips) {
        charge += get_extents(tip).size().cast<double>().squaredNorm() * (SCALING_FACTOR * SCALING_FACTOR);
        if (charge > limit) return false;
    }
    if (shrink_ex(tips, float(model_geometry_tolerance)).empty()) return true;
    // At a rounded junction a few coordinates can survive erosion. Require
    // attachment to the native safety edge and proximity within one percent
    // of the smaller nozzle. The per-layer box budget above still applies.
    const ExPolygons rim = offset_ex(printed, ClipperSafetyOffset);
    for (const ExPolygon &part : gap)
        if (intersection_ex(part, rim).empty()) return false;
    const float distance = float(0.01 * diameter / SCALING_FACTOR);
    return diff_ex(tips, offset_ex(printed, distance, jtRound, geometry_probe_arc_tolerance)).empty();
}

bool sparse_tip_fits(const ExPolygons &missing, const ExPolygons &covered, double width)
{
    const auto short_piece = [width](const ExPolygon &piece) {
        return get_extents(piece).size().maxCoeff() * SCALING_FACTOR < width;
    };
    if (std::all_of(missing.begin(), missing.end(), short_piece)) return true;
    // A rounding tip can be attached to a much longer permitted safety edge.
    // Charge the whole strip, but only accept a short excess without a core
    // at clipping precision. A long gap or a detached track still fails.
    const ExPolygons excess = fill_partition_uncovered_residual(missing, covered);
    return valid_footprint(excess) && std::all_of(excess.begin(), excess.end(), short_piece) &&
           shrink_ex(excess, float(model_geometry_tolerance)).empty();
}

ValidationResult height_error(const LayerGrid &grid, const LayerBand &band,
                             const NozzleAssignment &nozzle, ModelHeightPolicy policy,
                             const std::optional<size_t> &recovery_index,
                             const std::vector<ModelRecoveryRecord> &records,
                             PlanId id, size_t region, const ExPolygons &area, bool combined_sparse = false)
{
    auto fail = [id, &band](const char *message) -> ValidationResult {
        PlanError error {PlanErrorCode::InvalidHeight, message};
        error.task_id = id;
        error.print_z = band.span.top_z;
        return error;
    };
    if (band.bottom_layer > band.top_layer || band.top_layer >= grid.print_z.size())
        return fail("Model task has invalid source-grid indices.");
    if (auto failure = validate_z_span(band.span)) return failure;
    const double bottom = band.bottom_layer == 0 ? grid.bottom_z : grid.print_z[band.bottom_layer - 1];
    const double top = grid.print_z[band.top_layer];
    if (std::abs(bottom - band.span.bottom_z) > EPSILON ||
        std::abs(top - band.span.top_z) > EPSILON ||
        std::abs(top - bottom - band.span.height) > EPSILON)
        return fail("Model task thickness differs from the actual grid span.");
    double maximum = nozzle.heights.maximum;
    if (policy == ModelHeightPolicy::ResidualDiameter) {
        if (!recovery_index || *recovery_index >= records.size())
            return fail("Diameter-height task has no local recovery provenance.");
        const auto &record = records[*recovery_index];
        if ((record.kind != ModelRecoveryKind::DiameterUp && record.kind != ModelRecoveryKind::DiameterDown) ||
            record.region != region || record.area.empty() ||
            std::find(record.result_patch_ids.begin(), record.result_patch_ids.end(), id) == record.result_patch_ids.end() ||
            record.source_band.bottom_layer < band.bottom_layer || record.source_band.top_layer > band.top_layer ||
            !geometry_is_covered(area, record.area))
            return fail("Diameter-height task does not match its local residual recovery.");
        maximum = nozzle.diameter;
    } else if (policy == ModelHeightPolicy::DirectGrid) {
        if (recovery_index || !is_direct_grid_layer(nozzle, band))
            return fail("Direct grid deposition must match one unrecovered model layer.");
        maximum = nozzle.diameter;
    } else if (policy == ModelHeightPolicy::CombinedSparse) {
        if (!combined_sparse || recovery_index || band.bottom_layer == 0 || band.bottom_layer == band.top_layer)
            return fail("Combined infill must span multiple non-first sparse layers without a recovery.");
        maximum = nozzle.diameter;
    } else if (policy != ModelHeightPolicy::Normal) {
        return fail("Unknown model task height policy.");
    }
    if (top - bottom < nozzle.heights.minimum - EPSILON || top - bottom > maximum + EPSILON)
        return fail("Model task is outside its normal or explicitly recovered height window.");
    for (const auto &boundary : grid.hard_boundaries)
        if (boundary.print_z > bottom + EPSILON && boundary.print_z < top - EPSILON)
            return fail("Model task crosses a mandatory configuration boundary.");
    return std::nullopt;
}

void join(ExPolygons &into, const ExPolygons &area)
{
    if (area.empty()) return;
    if (into.empty()) { into = area; return; }
    Polygons polygons = to_polygons(into);
    polygons_append(polygons, to_polygons(area));
    into = union_ex(polygons);
}

double diagnostic_area_mm2(const ExPolygons &area)
{
    double result = 0.;
    for (const ExPolygon &polygon : area) result += polygon.area();
    return result * SCALING_FACTOR * SCALING_FACTOR;
}

nlohmann::json diagnostic_points(const Points &points)
{
    nlohmann::json result = nlohmann::json::array();
    for (const Point &point : points) result.push_back({point.x(), point.y()});
    return result;
}

nlohmann::json diagnostic_geometry(const ExPolygons &area)
{
    nlohmann::json polygons = nlohmann::json::array();
    for (const ExPolygon &polygon : area) {
        nlohmann::json holes = nlohmann::json::array();
        for (const Polygon &hole : polygon.holes) holes.push_back(diagnostic_points(hole.points));
        polygons.push_back({{"contour", diagnostic_points(polygon.contour.points)}, {"holes", std::move(holes)}});
    }
    return {{"area_mm2", diagnostic_area_mm2(area)}, {"polygon_count", area.size()},
            {"polygons", std::move(polygons)}};
}

PlanError suppression_overlap_failure(const ModelWallPlan &plan, bool fill, size_t index, size_t region_index,
    size_t layer, const LayerBand &band, const ExPolygons &area, const ExPolygons &used,
    const ExPolygons *other_excluded = nullptr, std::optional<ModelRecoveryKind> reason = std::nullopt)
{
    const auto &region = plan.regions[region_index];
    PlanError result {PlanErrorCode::ObjectGeometryConflict,
        fill ? "Suppressed fill still overlaps a deposited fill domain." :
               "Suppressed geometry still owns a deposited wall task."};
    result.region = region.source;
    result.print_z = plan.grid.print_z[layer];
    // A fill suppression may originate from either role material, so the wall
    // material is reported as region context rather than asserted as its tool.
    if (!fill) result.filament_id = region.nozzle.filament_id;
    try {
        std::ostringstream message;
        message.imbue(std::locale::classic());
        message << std::setprecision(std::numeric_limits<double>::max_digits10)
                << result.message << " mode=" << (fill ? "fill" : "wall") << " index=" << index
                << " object=" << region.source.object_id << " region=" << region_index
                << " region_filament=" << region.nozzle.filament_id + 1
                << " grid_layer=" << layer << " grid_z=" << plan.grid.print_z[layer]
                << " band=[" << band.bottom_layer << "," << band.top_layer << "]"
                << " band_z=[" << band.span.bottom_z << "," << band.span.top_z << "]"
                << " area_mm2=" << diagnostic_area_mm2(area) << " polygons=" << area.size();
        if (reason) message << " reason=" << static_cast<int>(*reason);
        result.message = message.str();
        BOOST_LOG_TRIVIAL(error) << "K3 model suppression overlap: " << result.message;

        const char *fixture = std::getenv("CREALITY_K3_EXECUTION_FIXTURE");
        const char *output = std::getenv("CREALITY_K3_EXECUTION_FIXTURE_OUTPUT");
        if (!fixture || std::string(fixture) != "model" || !output || !*output) return result;
        const auto band_json = [](const LayerBand &span) {
            return nlohmann::json {{"bottom_layer", span.bottom_layer}, {"top_layer", span.top_layer},
                {"bottom_z_mm", span.span.bottom_z}, {"top_z_mm", span.span.top_z}, {"height_mm", span.span.height}};
        };
        nlohmann::json report {
            {"schema_version", 1}, {"stage", "model_suppression_validation"}, {"mode", fill ? "fill" : "wall"},
            {"message", result.message}, {"index", index}, {"object_id", region.source.object_id},
            {"region", region_index}, {"region_filament_1based", region.nozzle.filament_id + 1},
            {"sparse_fill_filament_1based", region.config.sparse_infill_filament.value},
            {"solid_fill_filament_1based", region.config.solid_infill_filament.value},
            {"grid_layer_0based", layer}, {"grid_z_mm", plan.grid.print_z[layer]}, {"band", band_json(band)},
            {"area", diagnostic_geometry(area)}, {"used", diagnostic_geometry(used)},
            {"SCALING_FACTOR", SCALING_FACTOR}, {"model_relation_tolerance_coord", model_geometry_tolerance}
        };
        if (reason) report["reason"] = static_cast<int>(*reason);
        if (other_excluded) report["other_excluded"] = diagnostic_geometry(*other_excluded);
        report["recoveries_at_layer"] = nlohmann::json::array();
        const auto &records = fill ? plan.fill_recoveries : plan.recoveries;
        for (size_t record_index = 0; record_index < records.size(); ++record_index) {
            const auto &record = records[record_index];
            if (record.source_band.bottom_layer <= layer && layer <= record.source_band.top_layer)
                report["recoveries_at_layer"].push_back({{"index", record_index}, {"kind", static_cast<int>(record.kind)},
                    {"region", record.region}, {"band", band_json(record.source_band)},
                    {"area", diagnostic_geometry(record.area)}, {"result_patch_ids", record.result_patch_ids}});
        }
        report["recovery_kind_names"] = {"Independent", "AbsorbUp", "AbsorbDown", "Repartition", "DiameterUp", "DiameterDown",
            "SuppressedFloatingBase", "SuppressedUnresolved", "SuppressedNoPath", "SuppressedPrecision"};
        const std::string path = std::string(output) + ".suppression-overlap.json";
        boost::nowide::ofstream file(path, std::ios::binary | std::ios::trunc);
        if (!file) throw std::runtime_error("Could not open suppression overlap diagnostic file");
        file << report.dump(2) << '\n';
        file.flush();
        if (!file) throw std::runtime_error("Could not write suppression overlap diagnostic file");
        BOOST_LOG_TRIVIAL(error) << "K3 model suppression overlap diagnostic: " << path;
    } catch (const std::exception &error) {
        BOOST_LOG_TRIVIAL(error) << "K3 model suppression overlap diagnostic failed: " << error.what()
                                 << "; original failure: " << result.message;
    } catch (...) {
        BOOST_LOG_TRIVIAL(error) << "K3 model suppression overlap diagnostic failed: unknown exception"
                                 << "; original failure: " << result.message;
    }
    return result;
}


// Failure-only evidence: this observes the same predicates used by validation;
// it never repairs, normalizes or replaces the geometry being diagnosed.
PlanError fill_partition_overlap_failure(const ModelWallPlan &plan, const ModelFillPatch &patch,
    const ModelFillBand &domain, const ExPolygons &used, bool overlaps_previous)
{
    PlanError result {PlanErrorCode::ObjectGeometryConflict,
        overlaps_previous ? "Fill surfaces overlap within a settled fill domain." :
                            "Sparse fill replaces a solid requirement in its settled fill domain."};
    result.region = plan.regions[patch.region].source;
    result.filament_id = patch.nozzle.filament_id;
    result.print_z = patch.band.span.top_z;
    result.task_id = patch.id;
    try {
        const ExPolygons area {patch.surface.expolygon};
        const bool sparse_intrusion = !patch.surface.is_solid() && geometry_has_overlap(area, domain.solid_required);
        std::ostringstream message;
        message.imbue(std::locale::classic());
        message << std::setprecision(std::numeric_limits<double>::max_digits10)
                << result.message << " object=" << plan.evidence.object_id << " region=" << patch.region
                << " domain=" << domain.id << " task=" << patch.id
                << " surface_type=" << static_cast<int>(patch.surface.surface_type)
                << " filament=" << patch.nozzle.filament_id + 1 << " nozzle=" << patch.nozzle.diameter
                << " grid_layer=" << patch.band.top_layer << " print_z=" << patch.band.span.top_z
                << " band_z=[" << patch.band.span.bottom_z << "," << patch.band.span.top_z << "]"
                << " overlaps_previous=" << overlaps_previous << " sparse_intrusion=" << sparse_intrusion;
        result.message = message.str();
        BOOST_LOG_TRIVIAL(error) << "[K3 fill partition conflict] " << result.message;

        const char *fixture = std::getenv("CREALITY_K3_EXECUTION_FIXTURE");
        const char *output = std::getenv("CREALITY_K3_EXECUTION_FIXTURE_OUTPUT");
        if (!fixture || std::string(fixture) != "model" || !output || !*output) return result;
        const auto band_json = [](const LayerBand &band) {
            return nlohmann::json {{"bottom_layer", band.bottom_layer}, {"top_layer", band.top_layer},
                {"bottom_z_mm", band.span.bottom_z}, {"top_z_mm", band.span.top_z}, {"height_mm", band.span.height}};
        };
        const auto patch_json = [&band_json](const ModelFillPatch &item) {
            return nlohmann::json {{"id", item.id}, {"fill_band_id", item.fill_band_id}, {"region", item.region},
                {"wall_patch_id", item.wall_patch_id}, {"band", band_json(item.band)},
                {"surface_type", static_cast<int>(item.surface.surface_type)}, {"is_solid", item.surface.is_solid()},
                {"thickness_mm", item.surface.thickness}, {"thickness_layers", item.surface.thickness_layers},
                {"bridge_angle_rad", item.surface.bridge_angle}, {"filament_1based", item.nozzle.filament_id + 1},
                {"physical_nozzle_0based", item.nozzle.physical_nozzle_id}, {"nozzle_diameter_mm", item.nozzle.diameter},
                {"height_policy", static_cast<int>(item.height_policy)},
                {"area", diagnostic_geometry(ExPolygons {item.surface.expolygon})}};
        };
        nlohmann::json report {
            {"schema_version", 1}, {"stage", "model_fill_partition_validation"}, {"message", result.message},
            {"object_id", plan.evidence.object_id}, {"region", patch.region},
            {"trigger", overlaps_previous ? "surface_overlap" : "sparse_solid_intrusion"},
            {"overlaps_previous", overlaps_previous}, {"sparse_intrusion", sparse_intrusion},
            {"failed_patch", patch_json(patch)},
            {"domain", {{"id", domain.id}, {"region", domain.region}, {"band", band_json(domain.band)},
                {"wall_patch_id", domain.wall_patch_id}, {"includes_sparse", domain.includes_sparse},
                {"includes_solid", domain.includes_solid}, {"area", diagnostic_geometry(domain.area)},
                {"solid_required", diagnostic_geometry(domain.solid_required)}}},
            {"band_covered", diagnostic_geometry(used)},
            {"intersection_with_previous", diagnostic_geometry(intersection_ex(area, used))},
            {"intersection_with_solid_required", diagnostic_geometry(intersection_ex(area, domain.solid_required))},
            {"SCALING_FACTOR", SCALING_FACTOR}, {"model_relation_tolerance_coord", model_geometry_tolerance}
        };
        report["surface_type_names"] = {"Top", "Bottom", "BottomBridge", "Internal", "InternalSolid",
                                         "InternalBridge", "InternalVoid", "Perimeter"};
        report["previous_patches_in_domain"] = nlohmann::json::array();
        size_t domain_order = 0;
        for (size_t index = 0; index < plan.fill_patches.size(); ++index) {
            const ModelFillPatch &previous = plan.fill_patches[index];
            if (&previous == &patch) {
                report["failed_patch"]["global_order_0based"] = index;
                report["failed_patch"]["domain_order_0based"] = domain_order;
                break;
            }
            if (previous.fill_band_id != domain.id) continue;
            nlohmann::json evidence = patch_json(previous);
            evidence["global_order_0based"] = index;
            evidence["domain_order_0based"] = domain_order++;
            const ExPolygons previous_area {previous.surface.expolygon};
            evidence["overlaps_failed_patch"] = geometry_has_overlap(area, previous_area);
            evidence["intersection_with_failed_patch"] = diagnostic_geometry(intersection_ex(area, previous_area));
            report["previous_patches_in_domain"].push_back(std::move(evidence));
        }
        const std::string path = std::string(output) + ".fill-partition-overlap.json";
        boost::nowide::ofstream file(path, std::ios::binary | std::ios::trunc);
        if (!file) throw std::runtime_error("Could not open fill partition diagnostic file");
        file << report.dump(2) << '\n';
        file.flush();
        if (!file) throw std::runtime_error("Could not write fill partition diagnostic file");
        BOOST_LOG_TRIVIAL(error) << "K3 fill partition conflict diagnostic: " << path;
    } catch (const std::exception &error) {
        BOOST_LOG_TRIVIAL(error) << "K3 fill partition conflict diagnostic failed: " << error.what()
                                 << "; original failure: " << result.message;
    } catch (...) {
        BOOST_LOG_TRIVIAL(error) << "K3 fill partition conflict diagnostic failed: unknown exception"
                                 << "; original failure: " << result.message;
    }
    return result;
}

using DiagnosticJson = nlohmann::json;

DiagnosticJson diagnostic_band(const LayerBand &band)
{
    return {{"bottom_layer", band.bottom_layer}, {"top_layer", band.top_layer},
            {"bottom_z_mm", band.span.bottom_z}, {"top_z_mm", band.span.top_z}, {"height_mm", band.span.height}};
}

DiagnosticJson diagnostic_nozzle(const NozzleAssignment &nozzle)
{
    if (nozzle.filament_id == invalid_tool) return nullptr;
    return {{"filament_id_0based", nozzle.filament_id}, {"physical_nozzle_id_0based", nozzle.physical_nozzle_id},
            {"diameter_mm", nozzle.diameter}, {"minimum_height_mm", nozzle.heights.minimum},
            {"maximum_height_mm", nozzle.heights.maximum}};
}

// Matching execution binding order preserves the native leaf identity even for multi-path loops.
template<class Emit>
void diagnostic_paths(const ExtrusionEntityCollection &collection, PlanId carrier_id, const char *path_kind, const Emit &emit)
{
    std::vector<const ExtrusionEntity *> leaves;
    collect_execution_entities(collection, leaves);
    for (size_t i = 0; i < leaves.size(); ++i) {
        size_t part = 0;
        const auto path_record = [&](const ExtrusionPath &path) {
            DiagnosticJson arcs = DiagnosticJson::array();
            for (const auto &fit : path.polyline.fitting_result) {
                if (fit.path_type != EMovePathType::Arc_move_cw && fit.path_type != EMovePathType::Arc_move_ccw) continue;
                const Point &center = fit.arc_data.center;
                arcs.push_back({{"start_point", fit.start_point_index}, {"end_point", fit.end_point_index},
                    {"center", {center.x(), center.y()}}, {"clockwise", fit.path_type == EMovePathType::Arc_move_cw}});
            }
            emit({{"kind", "native_path"}, {"carrier_patch_id", carrier_id}, {"path_kind", path_kind},
                  {"leaf_index", i}, {"part_index", part++}, {"role", ExtrusionEntity::role_to_string(path.role())},
                  {"width_mm", path.width}, {"height_mm", path.height}, {"mm3_per_mm", path.mm3_per_mm},
                  {"no_extrusion", path.is_force_no_extrusion()}, {"xy", diagnostic_points(path.polyline.points)},
                  {"arcs", std::move(arcs)}});
        };
        if (const auto *path = dynamic_cast<const ExtrusionPath *>(leaves[i])) path_record(*path);
        else if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(leaves[i]))
            for (const auto &path : loop->paths) path_record(path);
        else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath *>(leaves[i]))
            for (const auto &path : multi->paths) path_record(path);
        else throw std::runtime_error("Unsupported native entity in K3 model diagnostics");
    }
}

} // namespace

bool solid_fill_is_covered(const ExPolygons &required, const SurfaceCollection &published, const ExPolygons &internal)
{
    ExPolygons cover;
    for (const Surface &surface : published.surfaces)
        if (surface.is_solid()) cover.push_back(surface.expolygon);
    append(cover, internal);
    return fill_partition_difference(required, cover).empty();
}

void write_model_diagnostics(const PrintObject &object, const ModelWallPlan &plan, const char *stage, const PlanError *error)
{
    write_diagnostics("model", [&](std::ostream &out) {
        DiagnosticJson meta {
            {"schema_version", 1}, {"stage", stage}, {"complete", error == nullptr},
            {"object_name", object.model_object()->name}, {"print_object_id", object.id().id},
            {"model_object_id", object.model_object()->id().id}, {"plate_index", object.print()->get_plate_index()},
            {"owner_id", plan.stamp.owner_id}, {"revision", plan.stamp.revision},
            {"slice_timestamp", plan.evidence.slice_timestamp}, {"mm_per_xy_unit", SCALING_FACTOR},
            {"fixed_volume_materials", plan.evidence.fixed_volume_materials},
            {"grid_bottom_z_mm", plan.grid.bottom_z}, {"grid_top_z_mm", plan.grid.print_z}, {"slice_z_mm", plan.slice_z},
            {"instances", DiagnosticJson::array()},
            {"recovery_kinds", {"Independent", "AbsorbUp", "AbsorbDown", "Repartition", "DiameterUp", "DiameterDown",
                "SuppressedFloatingBase", "SuppressedUnresolved", "SuppressedNoPath", "SuppressedPrecision"}},
            {"disposition_kinds", {"BandSampling", "ThinTransfer", "BandProjection", "Suppressed", "JointWallCoverage"}},
            {"surface_types", {"Top", "Bottom", "BottomBridge", "Internal", "InternalSolid", "InternalBridge",
                "InternalVoid", "Perimeter"}}, {"cross_sections", {"Ordinary", "ThinBridge", "RoundBridge"}}
        };
        if (plan.evidence.transform.size() == 18) {
            const auto &transform = plan.evidence.transform;
            meta["model_transform_row_major"] = std::vector<double>(transform.begin(), transform.begin() + 16);
            meta["center_offset_scaled_xy"] = {transform[16], transform[17]};
        }
        for (const PrintInstance &instance : object.instances()) {
            const Point shift = instance.shift_without_plate_offset();
            DiagnosticJson placement = {{"instance_index", meta["instances"].size()}, {"plate_shift_scaled_xy", {shift.x(), shift.y()}}};
            if (instance.model_instance) placement["model_instance_id"] = instance.model_instance->id().id;
            meta["instances"].push_back(std::move(placement));
        }
        if (error) {
            meta["error"] = {{"code", int(error->code)}, {"message", error->message}, {"task_id", error->task_id}};
            if (error->region) meta["error"]["region"] = error->region->region_id;
            if (error->print_z) meta["error"]["print_z_mm"] = *error->print_z;
            if (error->filament_id) meta["error"]["filament_id_0based"] = *error->filament_id;
        }
        // Stream individual features so a full plate never needs a second in-memory copy of the plan.
        out << '{';
        for (const auto &entry : meta.items()) out << DiagnosticJson(entry.key()) << ':' << entry.value() << ',';
        out << "\"records\":[";
        bool first = true;
        const auto emit = [&](const DiagnosticJson &record) {
            if (object.print()->canceled()) throw std::runtime_error("K3 model diagnostic slice was canceled");
            if (!first) out << ',';
            first = false;
            out << '\n' << record;
        };
        for (size_t r = 0; r < plan.regions.size(); ++r) {
            const auto &region = plan.regions[r];
            emit({{"kind", "region"}, {"region", r}, {"source_region", region.source.region_id},
                  {"transfer_group", region.transfer_group}, {"wall_nozzle", diagnostic_nozzle(region.nozzle)},
                  {"sparse_filament_setting", region.config.sparse_infill_filament.value},
                  {"solid_filament_setting", region.config.solid_infill_filament.value}});
            for (size_t layer = 0; layer < region.original.size(); ++layer) {
                const auto &raw = region.original[layer];
                if (!raw.empty()) emit({{"kind", "source"}, {"region", r}, {"layer", layer}, {"area", diagnostic_geometry(raw)}});
                if (layer >= region.effective.size()) continue;
                const auto &effective = region.effective[layer];
                if (effective.empty() && raw.empty()) continue;
                DiagnosticJson record = {{"kind", "effective"}, {"region", r}, {"layer", layer}};
                if (raw == effective) record["same_as_source"] = true;
                else record["area"] = diagnostic_geometry(effective);
                emit(record);
            }
        }
        for (const auto &entry : plan.dispositions) {
            DiagnosticJson transfer = {{"kind", "transfer"}, {"disposition_kind", int(entry.kind)},
                {"source_region", entry.source_region}, {"band", diagnostic_band(entry.band)}, {"area", diagnostic_geometry(entry.area)}};
            if (entry.target_region != invalid_index) transfer["target_region"] = entry.target_region;
            emit(transfer);
        }
        const auto recoveries = [&](const char *kind, const std::vector<ModelRecoveryRecord> &records) {
            for (size_t i = 0; i < records.size(); ++i) {
                const auto &record = records[i];
                emit({{"kind", kind}, {"index", i}, {"recovery_kind", int(record.kind)}, {"region", record.region},
                      {"band", diagnostic_band(record.source_band)}, {"area", diagnostic_geometry(record.area)},
                      {"result_patch_ids", record.result_patch_ids}});
            }
        };
        recoveries("wall_recovery", plan.recoveries);
        for (const auto &patch : plan.wall_patches()) {
            DiagnosticJson record = {{"kind", "wall_patch"}, {"patch_id", patch.id}, {"region", patch.region},
                {"band", diagnostic_band(patch.band)}, {"area", diagnostic_geometry(patch.area)},
                {"diameter_height_recovery", patch.height_policy == ModelHeightPolicy::ResidualDiameter}};
            if (patch.recovery_index) record["recovery_index"] = *patch.recovery_index;
            emit(record);
        }
        for (const auto &wall : plan.walls) {
            emit({{"kind", "wall_output"}, {"patch_id", wall.patch_id}, {"carrier_patch_id", wall.wall_carrier_patch_id},
                  {"has_perimeters", !wall.perimeters.empty()}, {"has_thin_fills", !wall.thin_fills.empty()}});
            diagnostic_paths(wall.perimeters, wall.patch_id, "wall_perimeter", emit);
            diagnostic_paths(wall.thin_fills, wall.patch_id, "wall_thin_fill", emit);
        }
        for (size_t r = 0; r < plan.fine_surfaces.size(); ++r)
            for (size_t layer = 0; layer < plan.fine_surfaces[r].size(); ++layer)
                for (const auto &surface : plan.fine_surfaces[r][layer].surfaces.surfaces)
                    emit({{"kind", "fill_source"}, {"region", r}, {"layer", layer}, {"surface_type", int(surface.surface_type)},
                          {"area", diagnostic_geometry({surface.expolygon})}});
        for (const auto &band : plan.fill_bands) {
            DiagnosticJson record = {{"kind", "fill_band"}, {"band_id", band.id}, {"region", band.region}, {"nozzle", diagnostic_nozzle(band.nozzle)},
                  {"band", diagnostic_band(band.band)}, {"wall_patch_id", band.wall_patch_id},
                  {"includes_sparse", band.includes_sparse}, {"includes_solid", band.includes_solid},
                  {"area", diagnostic_geometry(band.area)}, {"solid_required", diagnostic_geometry(band.solid_required)}};
            if (band.recovery_index) record["recovery_index"] = *band.recovery_index;
            emit(record);
        }
        recoveries("fill_recovery", plan.fill_recoveries);
        for (const auto &patch : plan.fill_patches) {
            DiagnosticJson record = {{"kind", "fill_patch"}, {"patch_id", patch.id}, {"band_id", patch.fill_band_id},
                {"wall_patch_id", patch.wall_patch_id}, {"region", patch.region}, {"band", diagnostic_band(patch.band)},
                {"nozzle", diagnostic_nozzle(patch.nozzle)}, {"surface_type", int(patch.surface.surface_type)},
                {"area", diagnostic_geometry({patch.surface.expolygon})}, {"no_overlap", diagnostic_geometry(patch.no_overlap)},
                {"bridge_policy", patch.bridge_policy_reason}};
            if (patch.recovery_index) record["recovery_index"] = *patch.recovery_index;
            emit(record);
        }
        for (const auto &fill : plan.fills) {
            emit({{"kind", "fill_output"}, {"patch_id", fill.patch_id}, {"carrier_patch_id", fill.fill_carrier_patch_id},
                  {"has_native_paths", !fill.fills.empty()}, {"actual_height_mm", fill.actual_height},
                  {"cross_section", int(fill.cross_section)}});
            diagnostic_paths(fill.fills, fill.patch_id, "fill", emit);
        }
        for (const ModelSolidInfillGap &gap : plan.omitted_solid_infill)
            emit({{"kind", "omitted_solid_infill"}, {"carrier_patch_id", gap.carrier_id}, {"region", gap.region},
                  {"filament_id_0based", gap.filament_id}, {"band", diagnostic_band(gap.band)},
                  {"spacing_mm", gap.spacing_mm}, {"area", diagnostic_geometry(gap.uncovered)}});
        for (const auto &entry : plan.fill_suppressions)
            emit({{"kind", "fill_suppression"}, {"region", entry.region}, {"band", diagnostic_band(entry.band)},
                  {"recovery_kind", int(entry.reason)}, {"area", diagnostic_geometry(entry.area)}});
        for (const auto &contact : plan.support_contacts)
            emit({{"kind", "support_contact"}, {"fill_patch_id", contact.fill_patch_id},
                  {"support_task_ids", contact.support_task_ids}, {"fully_supported", contact.fully_supported}});
        out << "]}\n";
    });
}

ValidationResult validate_patch_height(const ModelWallPlan &plan, const ModelWallPatch &patch)
{
    if (patch.region >= plan.regions.size())
        return PlanError {PlanErrorCode::InvalidReference, "Wall task has no effective region."};
    auto failure = height_error(plan.grid, patch.band, plan.regions[patch.region].nozzle,
        patch.height_policy, patch.recovery_index, plan.recoveries, patch.id, patch.region, patch.area);
    if (failure) {
        failure->region = plan.regions[patch.region].source;
        failure->filament_id = plan.regions[patch.region].nozzle.filament_id;
    }
    return failure;
}

ValidationResult validate_fill_patch_height(const ModelWallPlan &plan, const ModelFillPatch &patch)
{
    if (patch.region >= plan.regions.size())
        return PlanError {PlanErrorCode::InvalidReference, "Fill task has no effective region."};
    const auto &config = plan.regions[patch.region].config;
    const bool combined_sparse = config.infill_combination.value && config.sparse_infill_density.value > 0. &&
        config.sparse_infill_density.value < 100. && patch.surface.surface_type == stInternal &&
        patch.wall_patch_id == 0 && !patch.bed_contact;
    auto failure = height_error(plan.grid, patch.band, patch.nozzle, patch.height_policy,
        patch.recovery_index, plan.fill_recoveries, patch.id, patch.region, ExPolygons {patch.surface.expolygon}, combined_sparse);
    if (failure) {
        failure->region = plan.regions[patch.region].source;
        failure->filament_id = patch.nozzle.filament_id;
    }
    return failure;
}

struct SettledModelGeometry {
    PlanStamp stamp;
    size_t object_id;
    size_t slice_timestamp;
    double bottom_z;
    std::vector<double> print_z;
    ModelLayerGeometry by_region;
};

ValidationResult validate_settled_model_geometry(const ModelWallPlan &plan)
{
    const auto &coverage = plan.m_settled_geometry;
    if (!coverage)
        return PlanError {PlanErrorCode::StalePlan, "The model has no published wall coverage."};
    if (auto error = validate_plan_stamp(coverage->stamp, plan.stamp)) return error;
    if (coverage->object_id != plan.evidence.object_id || coverage->slice_timestamp != plan.evidence.slice_timestamp ||
        coverage->by_region.size() != plan.regions.size() || coverage->bottom_z != plan.grid.bottom_z ||
        coverage->print_z != plan.grid.print_z)
        return PlanError {PlanErrorCode::StalePlan, "The wall coverage belongs to a different model source or layer grid."};
    return std::nullopt;
}

const ModelLayerGeometry &settled_model_geometry(const ModelWallPlan &plan)
{
    if (auto error = validate_settled_model_geometry(plan))
        throw std::logic_error(error->message);
    return plan.m_settled_geometry->by_region;
}

ValidationResult publish_settled_model_geometry(ModelWallPlan &plan, const std::function<void()> &cancel)
{
    if (cancel) cancel();
    if (plan.m_settled_geometry) return validate_settled_model_geometry(plan);
    if (auto error = validate_plan_stamp(plan.stamp, plan.stamp)) return error;
    if (!plan.residuals.empty())
        return PlanError {PlanErrorCode::MissingPath, "Wall coverage cannot be published with unresolved residuals."};
    const size_t layers = plan.grid.print_z.size();
    std::vector<std::vector<std::vector<const ExPolygons *>>> sources(plan.regions.size(),
        std::vector<std::vector<const ExPolygons *>>(layers));
    for (const ModelWallPatch &patch : plan.wall_patches()) {
        if (cancel) cancel();
        if (patch.region >= sources.size() || patch.band.bottom_layer > patch.band.top_layer || patch.band.top_layer >= layers)
            return PlanError {PlanErrorCode::InvalidReference, "Wall coverage refers to a missing region or layer.", {}, {}, {}, patch.id};
        for (size_t i = patch.band.bottom_layer; i <= patch.band.top_layer; ++i)
            sources[patch.region][i].push_back(&patch.area);
    }
    auto coverage = std::make_shared<SettledModelGeometry>();
    coverage->stamp = plan.stamp;
    coverage->object_id = plan.evidence.object_id;
    coverage->slice_timestamp = plan.evidence.slice_timestamp;
    coverage->bottom_z = plan.grid.bottom_z;
    coverage->print_z = plan.grid.print_z;
    coverage->by_region.resize(sources.size());
    size_t unions = 0;
    for (size_t r = 0; r < sources.size(); ++r) {
        auto &row = coverage->by_region[r];
        row.resize(layers);
        for (size_t i = 0; i < layers; ++i) {
            if (cancel) cancel();
            const auto &contributors = sources[r][i];
            if (contributors.empty()) continue;
            if (i > 0 && contributors == sources[r][i - 1]) {
                row[i] = row[i - 1];
                continue;
            }
            row[i] = merged_wall_coverage(contributors);
            ++unions;
        }
    }
    if (cancel) cancel();
    plan.m_settled_geometry = std::move(coverage);
    BOOST_LOG_TRIVIAL(info) << "[K3 model coverage] object=" << plan.evidence.object_id
        << " revision=" << plan.stamp.revision << " patches=" << plan.wall_patches().size() << " unions=" << unions;
    return std::nullopt;
}

bool valid_footprint(const ExPolygons &area)
{
    return std::all_of(area.begin(), area.end(), [](const ExPolygon &polygon) {
        return polygon.is_valid() && std::isfinite(polygon.area()) && polygon.area() > 0.;
    });
}

namespace {
bool same_band(const LayerBand &a, const LayerBand &b)
{
    return a.bottom_layer == b.bottom_layer && a.top_layer == b.top_layer &&
        std::abs(a.span.bottom_z - b.span.bottom_z) <= EPSILON &&
        std::abs(a.span.top_z - b.span.top_z) <= EPSILON &&
        std::abs(a.span.height - b.span.height) <= EPSILON;
}
bool valid_band(const LayerGrid &grid, const LayerBand &band)
{
    if (band.bottom_layer > band.top_layer || band.top_layer >= grid.print_z.size() || validate_z_span(band.span))
        return false;
    const double bottom = band.bottom_layer == 0 ? grid.bottom_z : grid.print_z[band.bottom_layer - 1];
    if (std::abs(bottom - band.span.bottom_z) > EPSILON ||
        std::abs(grid.print_z[band.top_layer] - band.span.top_z) > EPSILON ||
        std::abs(band.span.top_z - bottom - band.span.height) > EPSILON)
        return false;
    return std::none_of(grid.hard_boundaries.begin(), grid.hard_boundaries.end(), [&](const HardBoundary &boundary) {
        return boundary.print_z > bottom + EPSILON && boundary.print_z < band.span.top_z - EPSILON;
    });
}
} // namespace

ValidationResult validate_model_geometry(const ModelWallPlan &plan, bool complete,
                                        const std::function<void()> &cancel)
{
    if (auto failure = validate_layer_grid(plan.grid)) return failure;
    const size_t count = plan.grid.print_z.size();
    for (const auto &region : plan.regions)
        if (region.active.size() != count || region.original.size() != count || region.effective.size() != count)
            return PlanError {PlanErrorCode::InvalidGrid, "Model classification reference differs from its source grid."};
    std::unordered_set<PlanId> ids;
    std::unordered_map<PlanId, size_t> patch_regions;
    std::vector<ExPolygons> used(count);
    std::vector<std::vector<const ExPolygons *>> used_sources(count);
    const auto &patches = plan.wall_patches();
    // Check structural preconditions before indexing layers. If one fails,
    // the valid prefix can still contain an earlier occupancy error.
    std::vector<std::vector<size_t>> by_layer(count);
    const auto index_patch = [&](size_t p) -> ValidationResult {
        const auto &patch = patches[p];
        if (patch.id == 0 || !ids.insert(patch.id).second || patch.area.empty() || !valid_footprint(patch.area))
            return PlanError {PlanErrorCode::InvalidReference, "Wall task has a missing/duplicate identity or invalid footprint."};
        if (auto failure = validate_patch_height(plan, patch)) return failure;
        patch_regions.emplace(patch.id, patch.region);
        if (patch.bed_contact != (patch.band.bottom_layer == 0 && std::abs(plan.grid.bottom_z) <= EPSILON))
            return PlanError {PlanErrorCode::InvalidBand, "Wall task bed contact differs from its actual floor."};
        for (size_t i = patch.band.bottom_layer; i <= patch.band.top_layer; ++i)
            by_layer[i].push_back(p);
        return std::nullopt;
    };
    ValidationResult invalid_patch;
    for (size_t p = 0; p < patches.size(); ++p) {
        if (cancel) cancel();
        invalid_patch = index_patch(p);
        if (invalid_patch) break;
    }
    // Different layers share no occupancy or rounding budget. Within a layer
    // the input order (including every integer union) is significant.
    std::vector<size_t> conflict(count, invalid_index);
    std::vector<double> layer_rounding_mm2(count, 0.);
    const bool keep_union = std::any_of(plan.dispositions.begin(), plan.dispositions.end(),
        [](const auto &d) { return d.kind == ModelDispositionKind::Suppressed; });
    tbb::parallel_for(size_t{0}, count, [&](size_t i) {
        double &rounding_mm2 = layer_rounding_mm2[i];
        for (size_t p : by_layer[i]) {
            if (cancel) cancel();
            const auto &patch = patches[p];
            const auto &region = plan.regions[patch.region];
            if (!region.active[i] ||
                wall_occupancy_conflicts(patch.area, used[i], used_sources[i], region.nozzle.diameter, rounding_mm2)) {
                conflict[i] = p;
                break;
            }
            extend_occupancy(used[i], used_sources[i], patch.area);
        }
        if (!keep_union) used[i].clear();
    });
    // min_element breaks ties by ascending layer, as in the patch-major scan.
    const auto first = std::min_element(conflict.begin(), conflict.end());
    if (first != conflict.end() && *first != invalid_index) {
        const size_t i = size_t(first - conflict.begin());
        const auto &patch = patches[*first];
        if (!plan.regions[patch.region].active[i])
            return PlanError {PlanErrorCode::InvalidReference, "Settled wall task crosses an inactive configuration interval."};
        PlanError error {PlanErrorCode::ObjectGeometryConflict, "Settled model volume is assigned to multiple wall tasks."};
        error.task_id = patch.id;
        error.region = plan.regions[patch.region].source;
        error.print_z = plan.grid.print_z[i];
        return error;
    }
    if (invalid_patch) return invalid_patch;
    for (const auto &record : plan.recoveries) {
        if (cancel) cancel();
        if (record.region >= plan.regions.size() || record.area.empty() || !valid_band(plan.grid, record.source_band))
            return PlanError {PlanErrorCode::InvalidReference, "Recovery record has no source region, footprint or grid span."};
        const bool suppressed = is_model_suppression(record.kind);
        if (suppressed != record.result_patch_ids.empty())
            return PlanError {PlanErrorCode::InvalidReference, "Recovery must identify deposited tasks or an explicit suppression."};
        if (!suppressed && !valid_footprint(record.area))
            return PlanError {PlanErrorCode::InvalidReference, "Deposited wall recovery has invalid source geometry."};
        for (PlanId id : record.result_patch_ids) {
            const auto found = patch_regions.find(id);
            if (found == patch_regions.end() || found->second != record.region)
                return PlanError {PlanErrorCode::InvalidReference, "Recovery refers to a stale or different-material wall task."};
        }
    }
    if (complete && !plan.residuals.empty())
        return PlanError {PlanErrorCode::ObjectGeometryConflict, "Final model geometry still has explicit unresolved planning orphans."};
    for (size_t index = 0; index < plan.dispositions.size(); ++index) {
        const auto &disposition = plan.dispositions[index];
        if (disposition.kind == ModelDispositionKind::JointWallCoverage) {
            if (disposition.source_region >= plan.regions.size() || disposition.target_region != invalid_index ||
                !valid_band(plan.grid, disposition.band) || disposition.area.empty() || !valid_footprint(disposition.area))
                return PlanError {PlanErrorCode::InvalidReference, "Joint wall coverage has an invalid source."};
            for (size_t i = disposition.band.bottom_layer; i <= disposition.band.top_layer; ++i) {
                if (cancel) cancel();
                for (const ExPolygon &part : disposition.area) {
                    if (!deposited_walls_cover(part, nearby_walls(part, used_sources[i])))
                        return PlanError {PlanErrorCode::ObjectGeometryConflict,
                            "Joint wall coverage no longer covers its assigned island.", plan.regions[disposition.source_region].source,
                            plan.regions[disposition.source_region].nozzle.filament_id, plan.grid.print_z[i]};
                }
            }
            continue;
        }
        if (disposition.kind != ModelDispositionKind::Suppressed) continue;
        if (disposition.source_region >= plan.regions.size() || disposition.target_region != invalid_index ||
            !valid_band(plan.grid, disposition.band))
            return PlanError {PlanErrorCode::InvalidReference, "Suppression has invalid source geometry."};
        for (size_t i = disposition.band.bottom_layer; i <= disposition.band.top_layer; ++i) {
            if (cancel) cancel();
            if (!geometry_has_overlap(disposition.area, used[i])) continue;
            // This record describes a void. In particular, a collapsed
            // triangle contained in the mask is not a second extrusion.
            const auto cost = wall_boundary_cost(disposition.area, used[i],
                plan.regions[disposition.source_region].nozzle.diameter, layer_rounding_mm2[i]);
            if (!cost)
                return suppression_overlap_failure(plan, false, index, disposition.source_region, i,
                    disposition.band, disposition.area, used[i]);
            layer_rounding_mm2[i] += *cost;
        }
    }
    return std::nullopt;
}

namespace {

PlanError uncovered_source_solid(const ModelWallPlan &plan, const PrintObject *object, size_t region,
                                 const LayerBand &band, const ExPolygon &island)
{
    const auto &source = plan.regions[region];
    const int filament = source.config.solid_infill_filament.value;
    const BoundingBox bounds = get_extents(island);
    std::ostringstream details;
    details.imbue(std::locale::classic());
    details << std::setprecision(12) << (object ?
        "Classified solid fill has room for a bead in a legal band but has no solid task." :
        "The source print object is required to evaluate an uncovered classified solid fill.");
    details << " object=" << plan.evidence.object_id;
    if (object) details << " name=" << object->model_object()->name;
    details << " region=" << region << " filament=" << filament
            << " grid_layers=[" << band.bottom_layer << ',' << band.top_layer << ']'
            << " z_mm=[" << band.span.bottom_z << ',' << band.span.top_z << ']'
            << " local_xy_mm=[(" << unscale<double>(bounds.min.x()) << ',' << unscale<double>(bounds.min.y())
            << "),(" << unscale<double>(bounds.max.x()) << ',' << unscale<double>(bounds.max.y()) << ")]"
            << " missing_area_mm2=" << island.area() * SCALING_FACTOR * SCALING_FACTOR;
    PlanError error {object ? PlanErrorCode::ObjectGeometryConflict : PlanErrorCode::InvalidReference, details.str()};
    error.region = source.source;
    if (filament > 0) error.filament_id = unsigned(filament - 1);
    error.print_z = band.span.top_z;
    BOOST_LOG_TRIVIAL(error) << "[K3 source solid fill] " << error.message;
    return error;
}

ValidationResult check_solid_gap_band(const PrintObject &object, const ModelWallPlan &plan, size_t region,
    const PrintRegion &config, const NozzleAssignment &nozzle, const LayerBand &band, ExPolygons gap,
    std::optional<FillSurfaceCache> &cache, const std::function<void()> &cancel)
{
    if (gap.empty()) return std::nullopt;
    // Skip seam remnants too small for any possible solid role before looking up
    // the actual top/bridge/floor geometry. Classify all remaining islands together.
    const bool bed = band.bottom_layer == 0 && std::abs(band.span.bottom_z) <= EPSILON;
    std::array<double, stCount> spacing {};
    double narrowest = std::numeric_limits<double>::infinity();
    for (SurfaceType type : solid_fill_roles) {
        spacing[type] = solid_fill_probe_spacing(object, config, nozzle, type, band.span.height, bed);
        if (spacing[type] > 0.) narrowest = std::min(narrowest, spacing[type]);
    }
    if (!std::isfinite(narrowest) || std::none_of(gap.begin(), gap.end(),
        [&](const ExPolygon &piece) { return solid_island_admits_bead(piece, narrowest); }))
        return std::nullopt;

    ModelFillBand probe;
    probe.region = region;
    probe.band = band;
    probe.nozzle = nozzle;
    probe.includes_solid = true;
    probe.area = std::move(gap);
    probe.solid_required = probe.area;
    try {
        if (!cache) cache.emplace(plan, cancel);
        const SurfaceCollection roles = collect_band_surfaces(object, plan, probe, cancel, *cache);
        for (const Surface &surface : roles.surfaces) {
            if (!surface.is_solid()) continue;
            const double line_spacing = spacing[surface.surface_type];
            if (line_spacing > 0. && solid_island_admits_bead(surface.expolygon, line_spacing))
                return uncovered_source_solid(plan, &object, region, band, surface.expolygon);
        }
    } catch (const FlowError &) {
        // An unusable hypothetical flow provides no evidence of missing extrusion.
    }
    return std::nullopt;
}

ValidationResult validate_source_solid_fill(const ModelWallPlan &plan, const PrintObject *object,
    const std::unordered_map<PlanId, ExPolygons> &band_solid, const std::vector<ExPolygons> &occupied,
    const std::unordered_map<PlanId, ExPolygons> &omitted_by_band,
    const std::function<void()> &cancel)
{
    const auto &grid = plan.grid;
    const size_t count = grid.print_z.size();
    std::optional<FillSurfaceCache> cache;
    std::vector<std::vector<const ModelFillBand *>> bands_by_region(plan.regions.size());
    for (const ModelFillBand &band : plan.fill_bands)
        if (band.includes_solid) bands_by_region[band.region].push_back(&band);

    for (size_t r = 0; r < plan.regions.size(); ++r) {
        const auto &region = plan.regions[r];
        std::vector<std::vector<const ExPolygons *>> solid_at(count);
        std::unordered_map<size_t, std::vector<const ExPolygons *>> omitted_at;
        for (const ModelFillBand *band : bands_by_region[r]) {
            if (cancel) cancel();
            const ExPolygons &solid = band_solid.at(band->id);
            const auto omitted = omitted_by_band.find(band->id);
            if (solid.empty() && omitted == omitted_by_band.end()) continue;
            for (size_t i = band->band.bottom_layer; i <= band->band.top_layer; ++i) {
                if (!solid.empty()) solid_at[i].push_back(&solid);
                if (omitted != omitted_by_band.end()) omitted_at[i].push_back(&omitted->second);
            }
        }
        // Classification already clipped every source surface to the actual wall cavity.
        // Only validated solid tasks in this region and its solid filament can discharge it.
        std::vector<ExPolygons> missing(count);
        // Each fine layer has its own solid demand. The later search for a
        // printable height spans several layers and stays in grid order.
        tbb::parallel_for(size_t{0}, count, [&](size_t i) {
            if (cancel) cancel();
            Polygons contours;
            for (const Surface &surface : plan.fine_surfaces[r][i].surfaces.surfaces)
                if (surface.is_solid()) polygons_append(contours, surface.expolygon);
            if (contours.empty()) return;
            ExPolygons required = union_ex(contours);
            if (solid_at[i].size() == 1)
                missing[i] = fill_partition_difference(required, *solid_at[i].front());
            else {
                Polygons cover;
                for (const ExPolygons *area : solid_at[i]) polygons_append(cover, *area);
                missing[i] = fill_partition_difference(required, union_ex(cover));
            }
            // Only the same region's validated solid domains may explain a known omission
            // on this fine layer. Keep actual coverage and unrelated source gaps independent.
            if (!missing[i].empty() && !omitted_at.empty()) {
                const auto known = omitted_at.find(i);
                if (known != omitted_at.end()) {
                    if (known->second.size() == 1)
                        missing[i] = diff_ex(missing[i], *known->second.front());
                    else {
                        Polygons local;
                        for (const ExPolygons *gap : known->second) polygons_append(local, *gap);
                        missing[i] = diff_ex(missing[i], union_ex(local));
                    }
                }
            }
        });
        const auto first_gap = std::find_if(missing.begin(), missing.end(),
            [](const ExPolygons &area) { return !area.empty(); });
        if (first_gap == missing.end()) continue;
        if (!object) {
            const size_t i = size_t(first_gap - missing.begin());
            const double z = i == 0 ? grid.bottom_z : grid.print_z[i - 1];
            return uncovered_source_solid(plan, nullptr, r, {i, i, {z, grid.print_z[i], grid.print_z[i] - z}},
                                          missing[i].front());
        }
        if (region.source.region_id >= object->num_printing_regions() || region.active.size() != count)
            return PlanError {PlanErrorCode::InvalidReference, "Solid fill demand has no matching source region/grid."};
        const PrintRegion &config = object->printing_region(region.source.region_id);
        const unsigned filament = config.extruder(frSolidInfill);
        if (filament == 0 || region.config.solid_infill_filament.value != int(filament))
            return PlanError {PlanErrorCode::InvalidMapping, "Solid fill demand has no matching source filament."};
        auto assignment = resolve_nozzle_assignment(object->print()->config(), filament - 1);
        if (const auto *error = std::get_if<PlanError>(&assignment)) return *error;
        const auto &nozzle = std::get<NozzleAssignment>(assignment);

        // A thin solid cell may share a legal slab with still unassigned sparse
        // space of the same material. Existing fill, holes and intentional void
        // cannot supply that space. At least one cell must actually owe solid.
        std::vector<ExPolygons> available = missing;
        if (region.config.sparse_infill_density.value > 0. &&
            region.config.sparse_infill_filament.value == int(filament)) {
            for (size_t i = 0; i < count; ++i) {
                if (cancel) cancel();
                Polygons sparse;
                for (const Surface &surface : plan.fine_surfaces[r][i].surfaces.surfaces)
                    if (surface.surface_type == stInternal) polygons_append(sparse, surface.expolygon);
                if (!sparse.empty()) join(available[i], diff_ex(union_ex(sparse), occupied[i]));
            }
        }
        size_t last_gap = invalid_index;
        for (size_t top = 0; top < count; ++top) {
            if (cancel) cancel();
            if (!missing[top].empty()) last_gap = top;
            if (last_gap == invalid_index || available[top].empty()) continue;
            const double gap_floor = last_gap == 0 ? grid.bottom_z : grid.print_z[last_gap - 1];
            if (grid.print_z[top] - gap_floor > nozzle.heights.maximum + EPSILON) continue;
            ExPolygons common = available[top], owed;
            for (size_t bottom = top + 1; bottom-- > 0;) {
                if (cancel) cancel();
                const double z = bottom == 0 ? grid.bottom_z : grid.print_z[bottom - 1];
                const LayerBand band {bottom, top, {z, grid.print_z[top], grid.print_z[top] - z}};
                if (!region.active[bottom] || band.span.height > nozzle.heights.maximum + EPSILON ||
                    top - bottom >= std::numeric_limits<unsigned short>::max() || !valid_band(grid, band)) break;
                if (bottom != top) common = intersection_ex(common, available[bottom]);
                if (common.empty()) break;
                join(owed, missing[bottom]);
                if (owed.empty() || band.span.height < nozzle.heights.minimum - EPSILON) continue;
                if (auto error = check_solid_gap_band(*object, plan, r, config, nozzle, band,
                                                      intersection_ex(common, owed), cache, cancel))
                    return error;
            }
        }
    }
    return std::nullopt;
}

} // namespace

ValidationResult validate_model_fill_plan(const ModelWallPlan &plan, const std::function<void()> &cancel,
                                          const PrintObject *object, const ModelCountProgress &progress)
{
    if (cancel) cancel();
    using Clock = std::chrono::steady_clock;
    const auto started = Clock::now();
    if (auto failure = validate_layer_grid(plan.grid)) return failure;
    const size_t count = plan.grid.print_z.size();
    const size_t region_count = plan.regions.size();
    const auto make_error = [&](PlanErrorCode code, const char *message, size_t region,
                                size_t layer, PlanId id) {
        PlanError error {code, message};
        if (region < region_count) error.region = plan.regions[region].source;
        if (layer < count) error.print_z = plan.grid.print_z[layer];
        error.task_id = id;
        std::ostringstream details;
        details.imbue(std::locale::classic());
        details << message << " object=" << plan.evidence.object_id;
        if (region < region_count) details << " region=" << region;
        if (layer < count) details << " grid_layer=" << layer << " print_z=" << plan.grid.print_z[layer];
        if (id != 0) details << " task=" << id;
        error.message = details.str();
        return error;
    };
    const auto report = [](PlanError error) -> ValidationResult {
        BOOST_LOG_TRIVIAL(error) << "[K3 settled fill validation] " << error.message;
        return error;
    };
    const auto fail = [&](PlanErrorCode code, const char *message, size_t region,
                          size_t layer, PlanId id = 0) {
        return report(make_error(code, message, region, layer, id));
    };
    if (plan.fine_surfaces.size() != region_count)
        return fail(PlanErrorCode::InvalidGrid, "Fill classification has no complete region grid.", invalid_index, invalid_index);
    for (size_t r = 0; r < region_count; ++r) {
        if (plan.fine_surfaces[r].size() != count)
            return fail(PlanErrorCode::InvalidGrid, "Fill classification differs from its source grid.", r, invalid_index);
        const double density = plan.regions[r].config.sparse_infill_density.value;
        if (!std::isfinite(density) || density < 0. || density > 100.)
            return fail(PlanErrorCode::InvalidReference, "Fill density is outside its valid range.", r, invalid_index);
    }
    std::unordered_set<PlanId> ids;
    std::unordered_map<PlanId, const ModelWallPatch *> wall_by_id;
    for (const auto &patch : plan.wall_patches()) {
        if (patch.id == 0 || !ids.insert(patch.id).second)
            return fail(PlanErrorCode::DuplicateId, "Wall identities are not unique before fill validation.", patch.region, invalid_index, patch.id);
        wall_by_id.emplace(patch.id, &patch);
    }
    if (auto error = validate_settled_model_geometry(plan)) return error;
    const auto &settled = settled_model_geometry(plan);
    std::unordered_map<PlanId, const ModelFillBand *> band_by_id;
    std::unordered_map<PlanId, ExPolygons> band_solid;
    std::vector<ExPolygons> occupied(count);
    std::vector<std::vector<const ModelFillBand *>> fill_owners(count);
    std::vector<double> contact_fraction(count, 0.);
    const auto overlaps_deposited_fill = [&](const ExPolygons &area, size_t layer, const ModelFillBand *incoming = nullptr) {
        if (!geometry_has_overlap(area, occupied[layer])) return false;
        for (const ModelFillBand *owner : fill_owners[layer]) {
            if (cancel) cancel();
            if (!fill_domains_share_interior(area, owner->area)) continue;
            if (!incoming) return true; // Suppressions cannot claim deposited volume.
            const auto cost = fill_boundary_fraction(*incoming, *owner, cancel);
            if (!cost || contact_fraction[layer] + *cost > 1.) return true;
            contact_fraction[layer] += *cost;
        }
        return false;
    };
    for (size_t i = 0; i < plan.fill_bands.size(); ++i) {
        if (progress) progress(L("Checking infill bands: %1% / %2%"), i, plan.fill_bands.size());
        const ModelFillBand &domain = plan.fill_bands[i];
        if (cancel) cancel();
        if (domain.id == 0 || !ids.insert(domain.id).second || domain.region >= region_count ||
            !valid_band(plan.grid, domain.band) || (!domain.includes_solid && !domain.includes_sparse) ||
            (!domain.includes_solid && !domain.solid_required.empty()))
            return fail(PlanErrorCode::InvalidReference, "Settled fill domain has an invalid identity, band or role.", domain.region, invalid_index, domain.id);
        const auto &config = plan.regions[domain.region].config;
        if (domain.height_policy == ModelHeightPolicy::CombinedSparse && (domain.includes_solid || !domain.includes_sparse))
            return fail(PlanErrorCode::InvalidReference, "Combined fill domain must be sparse only.", domain.region, domain.band.top_layer, domain.id);
        const auto matches_material = [&](int material) {
            return material > 0 && unsigned(material - 1) == domain.nozzle.filament_id;
        };
        if ((domain.includes_solid && !matches_material(config.solid_infill_filament.value)) ||
            (domain.includes_sparse && !matches_material(config.sparse_infill_filament.value)))
            return fail(PlanErrorCode::InvalidMapping, "Settled fill domain does not use its role's material.", domain.region, domain.band.top_layer, domain.id);
        if (domain.area.empty() || !valid_footprint(domain.area) || !valid_footprint(domain.solid_required) ||
            !geometry_is_covered(domain.solid_required, domain.area))
            return fail(PlanErrorCode::ObjectGeometryConflict, "Settled fill domain has invalid geometry or lies outside its material footprint.", domain.region, domain.band.top_layer, domain.id);
        if (domain.wall_patch_id != 0) {
            const auto wall = wall_by_id.find(domain.wall_patch_id);
            if (wall == wall_by_id.end() || wall->second->region != domain.region ||
                !same_band(wall->second->band, domain.band))
                return fail(PlanErrorCode::InvalidReference, "Wall-following fill domain lost its settled wall source.", domain.region, domain.band.top_layer, domain.id);
            if (!geometry_is_covered(domain.area, wall->second->area))
                return fail(PlanErrorCode::ObjectGeometryConflict, "Wall-following fill domain extends outside its wall.", domain.region, domain.band.top_layer, domain.id);
        }
        for (size_t i = domain.band.bottom_layer; i <= domain.band.top_layer; ++i) {
            if (cancel) cancel();
            if (!geometry_is_covered(domain.area, settled[domain.region][i]))
                return fail(PlanErrorCode::ObjectGeometryConflict, "Settled fill domain leaves the final model volume.", domain.region, i, domain.id);
            if (overlaps_deposited_fill(domain.area, i, &domain))
                return fail(PlanErrorCode::ObjectGeometryConflict, "Settled fill domains assign the same volume twice.", domain.region, i, domain.id);
            fill_owners[i].push_back(&domain);
            join(occupied[i], domain.area);
        }
        band_by_id.emplace(domain.id, &domain);
    }
    if (progress) progress(L("Checking infill bands: %1% / %2%"), plan.fill_bands.size(), plan.fill_bands.size());
    const auto bands_done = Clock::now();
    std::unordered_map<PlanId, const ModelFillPatch *> fill_by_id;
    enum class Problem { None, Footprint, Mask, Overlap, Sparse };
    struct BandCheck {
        std::vector<size_t> indices;
        ExPolygons covered;
        ExPolygons solid;
        size_t index = invalid_index;
        Problem problem{};
        bool only_solid = true;
        double tip_fraction = 0.;
        size_t first_tip = invalid_index;
    };
    std::vector<BandCheck> checks(plan.fill_bands.size());
    // Global identities and provenance must be checked in publication order.
    // Stop indexing at the first bad reference, but still report an earlier
    // geometry failure from the valid prefix if there is one.
    const auto index_surface = [&](size_t i) -> ValidationResult {
        const ModelFillPatch &patch = plan.fill_patches[i];
        const auto owner = band_by_id.find(patch.fill_band_id);
        if (patch.id == 0 || !ids.insert(patch.id).second || patch.region >= region_count || owner == band_by_id.end())
            return make_error(PlanErrorCode::InvalidReference, "Fill surface has no unique identity or settled domain.", patch.region, invalid_index, patch.id);
        const auto &domain = *owner->second;
        if (patch.region != domain.region || !same_band(patch.band, domain.band) ||
            patch.nozzle.filament_id != domain.nozzle.filament_id ||
            patch.nozzle.physical_nozzle_id != domain.nozzle.physical_nozzle_id ||
            std::abs(patch.nozzle.diameter - domain.nozzle.diameter) > EPSILON ||
            patch.height_policy != domain.height_policy || patch.recovery_index != domain.recovery_index ||
            patch.wall_patch_id != domain.wall_patch_id)
            return make_error(PlanErrorCode::InvalidReference, "Fill surface contradicts its settled material/height domain.", patch.region, patch.band.top_layer, patch.id);
        if (patch.surface.surface_type < stTop || patch.surface.surface_type >= stCount ||
            patch.surface.surface_type == stPerimeter || patch.surface.surface_type == stInternalVoid)
            return make_error(PlanErrorCode::InvalidReference, "Fill task must have a real fill role.", patch.region, patch.band.top_layer, patch.id);
        const auto &region = plan.regions[patch.region];
        const bool solid = patch.surface.is_solid();
        const int material = solid ? region.config.solid_infill_filament.value : region.config.sparse_infill_filament.value;
        if (material <= 0 || patch.nozzle.filament_id != unsigned(material - 1) ||
            patch.nozzle.physical_nozzle_id == invalid_tool || !std::isfinite(patch.nozzle.diameter) || patch.nozzle.diameter <= 0. ||
            !std::isfinite(patch.nozzle.heights.minimum) || !std::isfinite(patch.nozzle.heights.maximum) ||
            patch.nozzle.heights.minimum <= 0. || patch.nozzle.heights.maximum < patch.nozzle.heights.minimum)
            return make_error(PlanErrorCode::InvalidNozzle, "Fill task does not use its resolved role material/nozzle window.", patch.region, patch.band.top_layer, patch.id);
        if ((solid && !domain.includes_solid) || (!solid && (!domain.includes_sparse || region.config.sparse_infill_density.value <= 0.)))
            return make_error(PlanErrorCode::InvalidReference, "Fill surface has a role not assigned to this material domain.", patch.region, patch.band.top_layer, patch.id);
        if (auto failure = validate_fill_patch_height(plan, patch)) return failure;
        if (patch.bed_contact != (patch.band.bottom_layer == 0 && std::abs(plan.grid.bottom_z) <= EPSILON) ||
            !std::isfinite(patch.surface.thickness) || std::abs(patch.surface.thickness - patch.band.span.height) > EPSILON)
            return make_error(PlanErrorCode::InvalidHeight, "Fill surface height/bed contact differs from its settled band.", patch.region, patch.band.top_layer, patch.id);
        auto &check = checks[owner->second - plan.fill_bands.data()];
        check.indices.push_back(i);
        check.only_solid &= solid;
        fill_by_id.emplace(patch.id, &patch);
        return std::nullopt;
    };
    ValidationResult metadata_error;
    for (size_t i = 0; i < plan.fill_patches.size(); ++i) {
        if (cancel) cancel();
        metadata_error = index_surface(i);
        if (metadata_error) break;
    }

    // Only faces within the same domain depend on each other's integer
    // clipping order. Workers own their accumulators and never publish errors.
    const auto check_band = [&](size_t b) {
        auto &check = checks[b];
        const auto &domain = plan.fill_bands[b];
        for (size_t i : check.indices) {
            if (cancel) cancel();
            const auto &patch = plan.fill_patches[i];
            const ExPolygons area{patch.surface.expolygon};
            const bool solid = patch.surface.is_solid();
            const auto charge = [&](std::optional<double> fraction) {
                if (!fraction) return false;
                check.tip_fraction += *fraction;
                if (*fraction > 0. && check.first_tip == invalid_index) check.first_tip = i;
                return true;
            };
            if (!charge(fill_surface_edge_fraction(area, domain)))
                check.problem = Problem::Footprint;
            else if (!valid_footprint(patch.no_overlap) || !geometry_is_covered(patch.no_overlap, area))
                check.problem = Problem::Mask;
            else if (geometry_has_overlap(area, check.covered) &&
                     !charge(joined_face_fraction(plan, check.indices, i, area, cancel)))
                check.problem = Problem::Overlap;
            else if (!solid && geometry_has_overlap(area, domain.solid_required))
                check.problem = Problem::Sparse;
            if (check.problem != Problem::None) {
                check.index = i;
                break;
            }
            // Check the actual published faces. A running union of rounded
            // contours can erase a hole before the next face is considered.
            check.covered.push_back(patch.surface.expolygon);
            if (solid && !check.only_solid) check.solid.push_back(patch.surface.expolygon);
        }
    };
    const BandCheck *first = nullptr;
    constexpr size_t batch_size = 32;
    size_t completed = 0;
    for (size_t begin = 0; begin < checks.size(); begin += batch_size) {
        if (cancel) cancel();
        if (progress) progress(L("Checking infill surfaces: %1% / %2%"), completed, plan.fill_patches.size());
        const size_t end = std::min(begin + batch_size, checks.size());
        tbb::parallel_for(begin, end, check_band);
        for (size_t b = begin; b < end; ++b) {
            auto &check = checks[b];
            if (check.tip_fraction > 0.) {
                const LayerBand &band = plan.fill_bands[b].band;
                BOOST_LOG_TRIVIAL(info) << "[K3 fill edge] band=" << plan.fill_bands[b].id << " fraction=" << check.tip_fraction;
                for (size_t i = band.bottom_layer; i <= band.top_layer; ++i) {
                    contact_fraction[i] += check.tip_fraction;
                    if (contact_fraction[i] > 1. && check.first_tip < check.index) {
                        check.index = check.first_tip;
                        check.problem = Problem::Footprint;
                    }
                }
            }
            completed += check.indices.size();
            if (check.problem != Problem::None && (!first || check.index < first->index))
                first = &check;
        }
    }
    if (first) {
        const auto &patch = plan.fill_patches[first->index];
        if (first->problem == Problem::Footprint)
            return fail(PlanErrorCode::ObjectGeometryConflict, "Fill surface is invalid or extends outside its domain.", patch.region, patch.band.top_layer, patch.id);
        if (first->problem == Problem::Mask)
            return fail(PlanErrorCode::ObjectGeometryConflict, "Auxiliary no-overlap mask is invalid or extends outside its fill surface.", patch.region, patch.band.top_layer, patch.id);
        return fill_partition_overlap_failure(plan, patch, *band_by_id.at(patch.fill_band_id), first->covered,
                                              first->problem == Problem::Overlap);
    }
    if (metadata_error) return report(std::move(*metadata_error));
    if (progress) progress(L("Checking infill surfaces: %1% / %2%"), plan.fill_patches.size(), plan.fill_patches.size());
    const auto surfaces_done = Clock::now();
    std::vector<double> skipped_sparse_mm2, coverage_edges_mm2;
    std::unordered_map<PlanId, ExPolygons> omitted_by_band;
    std::unordered_set<size_t> empty_solid_recoveries;
    struct Coverage {
        ExPolygons missing;
        ExPolygons missing_solid;
    };
    std::array<Coverage, batch_size> gaps;
    for (size_t i = 0; i < plan.fill_bands.size(); ++i) {
        if (progress) progress(L("Checking infill coverage: %1% / %2%"), i, plan.fill_bands.size());
        const ModelFillBand &domain = plan.fill_bands[i];
        if (cancel) cancel();
        // Finish independent cuts before moving the faces into band_solid.
        // Omission records and per-layer budgets are consumed in band order.
        if (i % batch_size == 0) {
            tbb::parallel_for(i, std::min(i + batch_size, checks.size()), [&](size_t j) {
                if (cancel) cancel();
                const auto &band = plan.fill_bands[j];
                const auto &pieces = checks[j];
                auto &gap = gaps[j - i];
                gap.missing = fill_partition_difference(band.area, pieces.covered);
                if (pieces.only_solid && band.solid_required == band.area)
                    gap.missing_solid = gap.missing;
                else
                    gap.missing_solid = fill_partition_difference(band.solid_required,
                        pieces.only_solid ? pieces.covered : pieces.solid);
            });
        }
        auto &check = checks[i];
        auto &solid_area = check.only_solid ? check.covered : check.solid;
        const ExPolygons &solid = band_solid.emplace(domain.id, std::move(solid_area)).first->second;
        const ExPolygons &covered = check.only_solid ? solid : check.covered;
        auto &[missing, missing_solid] = gaps[i % batch_size];
        if (!missing_solid.empty() && valid_footprint(missing_solid) &&
            (intersection_ex(missing_solid, covered).empty() || !fill_domains_share_interior(missing_solid, covered))) {
            const auto &nozzle = domain.nozzle;
            if (nozzle.physical_nozzle_id == invalid_tool || !std::isfinite(nozzle.diameter) || nozzle.diameter <= 0. ||
                !std::isfinite(nozzle.heights.minimum) || !std::isfinite(nozzle.heights.maximum) ||
                nozzle.heights.minimum <= 0. || nozzle.heights.maximum < nozzle.heights.minimum)
                return fail(PlanErrorCode::InvalidNozzle, "Solid fill omission has no valid nozzle window.",
                            domain.region, domain.band.top_layer, domain.id);
            if (object) {
                const size_t region = plan.regions[domain.region].source.region_id;
                if (region >= object->num_printing_regions() ||
                    object->printing_region(region).extruder(frSolidInfill) != nozzle.filament_id + 1)
                    return fail(PlanErrorCode::InvalidMapping, "Solid fill omission has no matching source material.",
                                domain.region, domain.band.top_layer, domain.id);
                if (auto error = validate_nozzle_assignment(object->print()->config(), nozzle)) return error;
            }
            if (covered.empty()) {
                // No patch exists to validate the band's height or bind its original recovery.
                const ModelRecoveryRecord *record = nullptr;
                if (domain.recovery_index) {
                    const size_t n = *domain.recovery_index;
                    if (n >= plan.fill_recoveries.size())
                        return fail(PlanErrorCode::InvalidReference, "Unprinted fill domain has no recovery source.",
                                    domain.region, domain.band.top_layer, domain.id);
                    record = &plan.fill_recoveries[n];
                    if (is_model_suppression(record->kind) || record->region != domain.region ||
                        !record->result_patch_ids.empty() || record->source_band.bottom_layer < domain.band.bottom_layer ||
                        record->source_band.top_layer > domain.band.top_layer || !geometry_is_covered(domain.area, record->area) ||
                        !geometry_is_covered(record->area, domain.area) || !empty_solid_recoveries.insert(n).second)
                        return fail(PlanErrorCode::InvalidReference, "Unprinted fill domain contradicts its recovery source.",
                                    domain.region, domain.band.top_layer, domain.id);
                }
                const bool diameter = domain.height_policy == ModelHeightPolicy::ResidualDiameter;
                const bool direct = domain.height_policy == ModelHeightPolicy::DirectGrid && !record &&
                                    is_direct_grid_layer(nozzle, domain.band);
                if ((diameter && (!record || (record->kind != ModelRecoveryKind::DiameterUp && record->kind != ModelRecoveryKind::DiameterDown))) ||
                    (!diameter && !direct && domain.height_policy != ModelHeightPolicy::Normal) ||
                    domain.band.span.height < nozzle.heights.minimum - EPSILON ||
                    domain.band.span.height > (diameter || direct ? nozzle.diameter : nozzle.heights.maximum) + EPSILON)
                    return fail(PlanErrorCode::InvalidHeight, "Unprinted solid fill domain has an invalid band height.",
                                domain.region, domain.band.top_layer, domain.id);
            }
            const double area_mm2 = diagnostic_area_mm2(missing_solid);
            if (area_mm2 > sub_bead_area_budget(nozzle.diameter) ||
                std::any_of(missing_solid.begin(), missing_solid.end(), [&](const ExPolygon &piece) {
                    return get_extents(piece).size().maxCoeff() * SCALING_FACTOR >= nozzle.diameter;
                })) {
                const BoundingBox box = get_extents(missing_solid);
                BOOST_LOG_TRIVIAL(info) << "[K3 solid fill omission] object=" << plan.evidence.object_id
                    << " region=" << domain.region << " domain=" << domain.id << " filament=" << nozzle.filament_id + 1
                    << " bottom_z=" << domain.band.span.bottom_z << " top_z=" << domain.band.span.top_z
                    << " local_xy_mm=[(" << unscale<double>(box.min.x()) << ',' << unscale<double>(box.min.y())
                    << "),(" << unscale<double>(box.max.x()) << ',' << unscale<double>(box.max.y()) << ")]"
                    << " missing_area_mm2=" << area_mm2;
            }
            // A solid-only partition can share the exact gap with the
            // overall partition. Re-clipping identical folded edges can
            // manufacture a second gap after the first has been recorded.
            if (missing == missing_solid) missing.clear();
            else missing = diff_ex(missing, missing_solid);
            omitted_by_band[domain.id].swap(missing_solid);
        }
        if (!missing.empty() && missing_solid.empty() && domain.includes_sparse && !domain.solid_required.empty()) {
            // At a junction of several roles, expanding the shortened outputs
            // does not invert the safety cut made against the original solid.
            // Check the sparse obligation with the same forward cut as the producer.
            missing = fill_partition_difference(sparse_fill_outside_solid(domain.area, domain.solid_required),
                                                covered);
            // The sparse pattern can miss sub-bead tips at role junctions. Limit
            // their total area per fine layer after accounting for solid omissions.
            if (!missing.empty() && valid_footprint(missing)) {
                const bool bed = domain.band.bottom_layer == 0 && std::abs(domain.band.span.bottom_z) <= EPSILON;
                const double width = object ? object->printing_region(domain.region)
                    .flow(*object, frInfill, domain.band.span.height, bed).width() : domain.nozzle.diameter;
                const double area_mm2 = diagnostic_area_mm2(missing);
                const double budget = sub_bead_area_budget(width);
                if (std::isfinite(width) && width > 0. && area_mm2 > 0. && area_mm2 <= budget &&
                    sparse_tip_fits(missing, covered, width)) {
                    if (skipped_sparse_mm2.empty()) skipped_sparse_mm2.assign(count, 0.);
                    auto first = skipped_sparse_mm2.begin() + domain.band.bottom_layer;
                    auto last = skipped_sparse_mm2.begin() + domain.band.top_layer + 1;
                    if (std::all_of(first, last, [&](double previous) { return previous + area_mm2 <= budget; })) {
                        for (auto i = first; i != last; ++i) *i += area_mm2;
                        BOOST_LOG_TRIVIAL(debug) << "[K3 sparse tip] object=" << plan.evidence.object_id
                            << " domain=" << domain.id << " skipped_mm2=" << area_mm2;
                        missing.clear();
                    }
                }
            }
        }
        if (!missing.empty() || !missing_solid.empty()) {
            const double diameter = std::min(double(multi_diameter_grid_nozzle_diameter), domain.nozzle.diameter);
            const double limit = sub_bead_area_budget(diameter);
            double charge = 0.;
            if (charge_coverage_edge(missing, covered, diameter, charge) &&
                charge_coverage_edge(missing_solid, solid, diameter, charge)) {
                if (coverage_edges_mm2.empty()) coverage_edges_mm2.assign(count, 0.);
                auto first = coverage_edges_mm2.begin() + domain.band.bottom_layer;
                auto last = coverage_edges_mm2.begin() + domain.band.top_layer + 1;
                if (std::all_of(first, last, [&](double used) { return used + charge <= limit; })) {
                    for (auto it = first; it != last; ++it) *it += charge;
                    BOOST_LOG_TRIVIAL(info) << "[K3 fill coverage edge] domain=" << domain.id << " bound_mm2=" << charge;
                    continue;
                }
            }
            BOOST_LOG_TRIVIAL(error) << "[K3 settled fill partition] object=" << plan.evidence.object_id
                << " region=" << domain.region << " domain=" << domain.id
                << " filament=" << domain.nozzle.filament_id + 1 << " nozzle=" << domain.nozzle.diameter
                << " bottom_z=" << domain.band.span.bottom_z << " top_z=" << domain.band.span.top_z
                << " raw_gap_mm2=" << diagnostic_area_mm2(diff_ex(domain.area, covered))
                << " raw_solid_gap_mm2=" << diagnostic_area_mm2(diff_ex(domain.solid_required, solid))
                << " uncovered_components_mm2=" << diagnostic_area_mm2(missing)
                << " uncovered_solid_components_mm2=" << diagnostic_area_mm2(missing_solid)
                << " outside_allowed_edge_mm2=" << diagnostic_area_mm2(fill_partition_uncovered_residual(missing, covered))
                << " outside_allowed_solid_edge_mm2=" << diagnostic_area_mm2(fill_partition_uncovered_residual(missing_solid, solid))
                << " coverage_safety_offset_mm=" << ClipperSafetyOffset * SCALING_FACTOR
                << " coordinate_tolerance_mm=" << model_geometry_tolerance * SCALING_FACTOR;
            return fail(PlanErrorCode::ObjectGeometryConflict, "Settled fill domain has unassigned area or an unsatisfied solid requirement.", domain.region, domain.band.top_layer, domain.id);
        }
    }
    if (progress) progress(L("Checking infill coverage: %1% / %2%"), plan.fill_bands.size(), plan.fill_bands.size());
    const auto coverage_done = Clock::now();
    // Orphan decisions are provenance, not a second editable effective table.
    // Their absence from settled domains is intentional; they may not also own
    // deposited fill volume at the same height.
    for (size_t n = 0; n < plan.fill_suppressions.size(); ++n) {
        const auto &suppression = plan.fill_suppressions[n];
        if (cancel) cancel();
        if (suppression.region >= region_count || !valid_band(plan.grid, suppression.band) ||
            suppression.area.empty() || !is_model_suppression(suppression.reason))
            return fail(PlanErrorCode::InvalidReference, "Fill suppression has no valid source footprint or reason.", suppression.region, invalid_index);
        for (size_t i = suppression.band.bottom_layer; i <= suppression.band.top_layer; ++i)
            if (overlaps_deposited_fill(suppression.area, i))
                return suppression_overlap_failure(plan, true, n, suppression.region, i,
                    suppression.band, suppression.area, occupied[i], nullptr, suppression.reason);
    }
    for (size_t n = 0; n < plan.fill_recoveries.size(); ++n) {
        const auto &record = plan.fill_recoveries[n];
        if (cancel) cancel();
        if (record.region >= region_count || !valid_band(plan.grid, record.source_band) || record.area.empty() ||
            (is_model_suppression(record.kind) || empty_solid_recoveries.count(n) != 0) != record.result_patch_ids.empty())
            return fail(PlanErrorCode::InvalidReference, "Fill recovery has invalid source or result identities.", record.region, invalid_index);
        for (PlanId id : record.result_patch_ids) {
            const auto found = fill_by_id.find(id);
            if (found == fill_by_id.end() || found->second->region != record.region ||
                found->second->recovery_index != std::optional<size_t>(n))
                return fail(PlanErrorCode::InvalidReference, "Fill recovery refers to a stale surface task.", record.region, record.source_band.top_layer, id);
        }
    }
    for (const auto &patch : plan.fill_patches) {
        if (!patch.recovery_index) continue;
        if (*patch.recovery_index >= plan.fill_recoveries.size())
            return fail(PlanErrorCode::InvalidReference, "Fill task references missing recovery provenance.", patch.region, patch.band.top_layer, patch.id);
        const auto &record = plan.fill_recoveries[*patch.recovery_index];
        if (record.region != patch.region || is_model_suppression(record.kind) ||
            std::find(record.result_patch_ids.begin(), record.result_patch_ids.end(), patch.id) == record.result_patch_ids.end())
            return fail(PlanErrorCode::InvalidReference, "Fill task is not bound to its recovery result.", patch.region, patch.band.top_layer, patch.id);
    }
    const auto provenance_done = Clock::now();
    auto result = validate_source_solid_fill(plan, object, band_solid, occupied, omitted_by_band, cancel);
    const auto finished = Clock::now();
    using Milliseconds = std::chrono::duration<double, std::milli>;
    BOOST_LOG_TRIVIAL(info) << "[K3 fill validation] object=" << plan.evidence.object_id
        << " bands=" << plan.fill_bands.size() << " surfaces=" << plan.fill_patches.size()
        << " bands_ms=" << Milliseconds(bands_done - started).count()
        << " surfaces_ms=" << Milliseconds(surfaces_done - bands_done).count()
        << " coverage_ms=" << Milliseconds(coverage_done - surfaces_done).count()
        << " provenance_ms=" << Milliseconds(provenance_done - coverage_done).count()
        << " source_ms=" << Milliseconds(finished - provenance_done).count()
        << " elapsed_ms=" << Milliseconds(finished - started).count();
    return result;
}

} // namespace Slic3r::MultiDiameter::ModelPlanning
