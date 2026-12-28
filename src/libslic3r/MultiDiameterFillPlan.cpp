#include "MultiDiameterFillSurfaceCache.hpp"
#include "MultiDiameterFillGeometry.hpp"
#include "BridgeDetector.hpp"
#include "I18N.hpp"
#include "ClipperUtils.hpp"
#include "Geometry.hpp"
#include "Geometry/ConvexHull.hpp"
#include "Print.hpp"
#include "Slicing.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>
#include <initializer_list>
#include <limits>
#include <map>
#include <unordered_map>
#include <boost/log/trivial.hpp>
#include <tbb/parallel_for.h>

namespace Slic3r::MultiDiameter::ModelPlanning {
namespace {

void join(ExPolygons &into, const ExPolygons &area)
{
    if (area.empty()) return;
    if (into.empty()) { into = area; return; }
    Polygons polygons = to_polygons(into);
    polygons_append(polygons, to_polygons(area));
    into = union_ex(polygons);
}

// Resolve fractional crossings before rounding back to model coordinates.
ExPolygons refined_mask_islands(const ExPolygon &island, std::initializer_list<const ExPolygons *> limits)
{
    if (island.contour.points.empty()) return {};
    Polygons rings = to_polygons(island);
    const BoundingBox cut_box = get_extents(rings);
    BoundingBox box = cut_box;
    std::vector<Polygons> masks;
    for (const ExPolygons *limit : limits) {
        Polygons &mask = masks.emplace_back();
        for (const ExPolygon &part : *limit) {
            const BoundingBox bounds = get_extents(part);
            if (!cut_box.overlap(bounds)) continue;
            box.merge(bounds);
            polygons_append(mask, to_polygons(part));
        }
        if (mask.empty()) return {};
    }

    constexpr int64_t scale = 256;
    for (int axis = 0; axis < 2; ++axis)
        if (int64_t(box.max[axis]) - box.min[axis] > std::numeric_limits<coord_t>::max() / scale)
            return {};
    const auto refine = [&](Polygons &polygons) {
        for (Polygon &ring : polygons)
            for (Point &p : ring.points)
                for (int axis = 0; axis < 2; ++axis)
                    p[axis] = coord_t((int64_t(p[axis]) - box.min[axis]) * scale);
    };
    refine(rings);
    // An inverted cut can still enclose real common material. In that case
    // both original positive-winding sources determine which lobes survive.
    ExPolygons positive = union_ex(rings, masks.empty() ? ClipperLib::pftPositive : ClipperLib::pftNonZero);
    for (Polygons &mask : masks) {
        refine(mask);
        positive = intersection_ex(positive, union_ex(mask, ClipperLib::pftPositive));
    }
    for (ExPolygon &part : positive)
        for (size_t i = 0; i < part.num_contours(); ++i) {
            Points &points = part.contour_or_hole(i).points;
            for (Point &p : points)
                for (int axis = 0; axis < 2; ++axis)
                    p[axis] = coord_t(box.min[axis] + (int64_t(p[axis]) + scale / 2) / scale);
            points.erase(std::unique(points.begin(), points.end()), points.end());
            if (points.size() > 1 && points.front() == points.back())
                points.pop_back();
        }
    return positive;
}

ExPolygons positive_mask_islands(const ExPolygon &island)
{
    ExPolygons positive = union_ex(to_polygons(island), ClipperLib::pftPositive);
    return positive.empty() ? refined_mask_islands(island, {}) : positive;
}

// Only called for a failed intersection. The unchanged cut is still an
// error if a surviving lobe cannot be proven against both sources.
ExPolygons repair_fill_mask(ExPolygons clipped, const ExPolygons &area, const ExPolygons &anchor)
{
    if (!valid_footprint(area))
        return clipped;

    // Keep native valid islands verbatim. A folded ring can contain both
    // material and exterior; preserve the material shared by the source masks.
    ExPolygons repaired;
    for (const ExPolygon &island : clipped)
        if (island.is_valid() && island.area() > 0.)
            repaired.push_back(island);
    for (const ExPolygon &island : clipped) {
        if (island.is_valid() && island.area() > 0.)
            continue;
        if (!island.holes.empty() || island.contour.points.size() < 3 || island.contour.area() > 0.)
            return clipped;
        ExPolygons positive = positive_mask_islands(island);
        if (!mask_cut_is_covered(island, area, anchor, positive)) {
            positive = refined_mask_islands(island, {&area, &anchor});
            if (!mask_cut_is_covered(island, area, anchor, positive)) return clipped;
        }
        if (!valid_footprint(positive) ||
            !offset_ex(positive, -float(model_geometry_tolerance), jtRound, 0.25).empty() ||
            geometry_has_overlap(repaired, positive) || geometry_has_overlap(positive, repaired))
            return clipped;
        for (const ExPolygon &part : positive)
            if (!has_positive_material_intersection(part, area, anchor))
                return clipped;
        append(repaired, std::move(positive));
    }

    if (!geometry_is_covered(repaired, area) || !geometry_is_covered(repaired, anchor))
        return clipped;
    return repaired;
}

LayerBand band_at(const LayerGrid &grid, size_t bottom, size_t top)
{
    const double z = bottom == 0 ? grid.bottom_z : grid.print_z[bottom - 1];
    return {bottom, top, {z, grid.print_z[top], grid.print_z[top] - z}};
}

bool clear_interval(const ModelWallPlan &plan, size_t region, size_t bottom, size_t top)
{
    if (region >= plan.regions.size() || bottom > top || top >= plan.grid.print_z.size()) return false;
    for (size_t i = bottom; i <= top; ++i)
        if (i >= plan.regions[region].active.size() || !plan.regions[region].active[i]) return false;
    const auto band = band_at(plan.grid, bottom, top);
    for (const auto &boundary : plan.grid.hard_boundaries)
        if (boundary.print_z > band.span.bottom_z + EPSILON && boundary.print_z < band.span.top_z - EPSILON)
            return false;
    return true;
}

// Explicit combination keeps sparse fill on the fine grid until the solid
// footprint is claimed, even when both roles use the same filament.
struct FillGroup {
    size_t region = invalid_index;
    NozzleAssignment nozzle;
    bool sparse = false;
    bool solid = false;
    bool follows_wall = false;
    bool combine_sparse = false;
};

struct PlannedFill {
    ModelFillBand domain;
    bool recovered = false;
    ModelRecoveryKind recovery_kind = ModelRecoveryKind::Independent;
    LayerBand recovery_source;
};

bool consume_fill_tip_budget(double area, double width, const LayerBand &band, std::vector<double> &used)
{
    const double fraction = area / sub_bead_area_budget(width);
    auto first = used.begin() + band.bottom_layer;
    auto last = used.begin() + band.top_layer + 1;
    if (!(fraction > 0. && fraction <= 1.) ||
        std::any_of(first, last, [&](double previous) { return previous + fraction > 1.; }))
        return false;
    for (auto layer = first; layer != last; ++layer) *layer += fraction;
    return true;
}

ExPolygons clip_no_overlap(const ExPolygon &surface, const ExPolygons &anchor,
                           const ModelFillBand &domain, std::vector<double> &used)
{
    ExPolygons clipped = intersection_ex(surface, anchor);
    if (valid_footprint(clipped) || !valid_footprint(anchor)) return clipped;
    clipped = repair_fill_mask(std::move(clipped), {surface}, anchor);
    if (valid_footprint(clipped)) return clipped;

    // A folded hole can be attached to a distant needle. Never turn it
    // into a filled island. Charge both rings, retaining the other masks
    // and the actual fill surface without recutting them.
    ExPolygons retained;
    double loss = 0.;
    for (const ExPolygon &part : clipped) {
        if (part.is_valid() && part.area() > 0.) retained.push_back(part);
        else loss += degenerate_cut_bound(part);
    }
    const double width = std::min(domain.nozzle.diameter, double(multi_diameter_grid_nozzle_diameter)) / SCALING_FACTOR;
    if (!valid_footprint(retained) || !geometry_is_covered(retained, {surface}) ||
        !geometry_is_covered(retained, anchor) ||
        !consume_fill_tip_budget(loss, width, domain.band, used)) return clipped;
    BOOST_LOG_TRIVIAL(info) << "[K3 mask residue] band=" << domain.id << " removed=" << clipped.size() - retained.size()
        << " cost_mm2=" << loss * SCALING_FACTOR * SCALING_FACTOR;
    return retained;
}

// Isolate the actual positive intersections before adding integer clearance.
// Long coincident edges elsewhere in these two domains must keep their shape.
ExPolygons fill_contact_windows(const ExPolygons &source, const ExPolygons &owner, double width,
                                const std::function<void()> &cancel)
{
    ExPolygons windows;
    std::vector<BoundingBox> pending{get_extents(source)};
    while (!pending.empty()) {
        if (cancel) cancel();
        BoundingBox box = pending.back();
        pending.pop_back();
        if (!has_positive_material_intersection(ExPolygon(box.polygon()), source, owner)) continue;
        const Vec2d size = box.size().cast<double>();
        const int axis = size.x() >= size.y() ? 0 : 1;
        if (size[axis] <= width) {
            box.offset(model_geometry_tolerance + 1);
            windows.emplace_back(box.polygon());
        } else {
            const coord_t middle = coord_t(int64_t(box.min[axis]) + (int64_t(box.max[axis]) - box.min[axis]) / 2);
            BoundingBox next = box;
            box.max[axis] = middle;
            next.min[axis] = middle;
            pending.push_back(box);
            pending.push_back(next);
        }
    }
    return windows;
}

// At a repeated vertex the boundary closes a separate loop. Every point of
// positive winding lies in at least one loop hull, even for folded rings.
// Their summed areas bound the loss without charging empty space between arms.
double fill_island_loss_bound(const ExPolygon &island, double available)
{
    const Points &ring = island.contour.points;
    const double hull = Geometry::convex_hull(ring).area();
    if (!island.holes.empty()) return hull;
    const double bound = sparse_tip_area_bound(ring, hull);
    if (bound <= available) return bound;

    Points open;
    std::unordered_map<Point, size_t, PointHash> position;
    double closed_area = 0.;
    for (const Point &point : ring) {
        auto [it, inserted] = position.emplace(point, open.size());
        if (inserted) {
            open.push_back(point);
        } else {
            const size_t start = it->second;
            closed_area += Geometry::convex_hull(Points(open.begin() + start, open.end())).area();
            for (size_t j = start + 1; j < open.size(); ++j) position.erase(open[j]);
            open.resize(start + 1);
        }
    }
    if (open.size() == ring.size()) return bound;
    return std::min(bound, closed_area + Geometry::convex_hull(std::move(open)).area());
}

bool sub_bead_fill_contact(const ExPolygons &source, const ExPolygons &claim, double width)
{
    const ExPolygons contact = intersection_ex(source, claim);
    return Slic3r::area(contact) <= sub_bead_area_budget(width) &&
           printable_model_pieces(contact, width * SCALING_FACTOR).empty();
}

// A window cut can split a shared edge at a fractional coordinate. Rounding
// that point may cross another owner on the same or a different fine layer.
// Move only the endpoints of affected edges. Always start from the original
// island, so each vertex can be marked once and offsets never accumulate.
std::optional<ExPolygons> inset_sparse_contacts(const ExPolygon &island, const ExPolygons &owner,
                                               const std::vector<const ExPolygons *> &claims, ExPolygons windows,
                                               double width, const std::function<void()> &cancel)
{
    const ExPolygons source{island};
    for (const ExPolygons *claim : claims) {
        if (claim == &owner || !fill_domains_share_interior(source, *claim)) continue;
        if (!sub_bead_fill_contact(source, *claim, width)) return std::nullopt;
        append(windows, fill_contact_windows(source, *claim, width, cancel));
    }

    ExPolygons holes;
    for (Polygon hole : island.holes) {
        hole.reverse();
        holes.emplace_back(std::move(hole));
    }
    std::vector<std::vector<float>> offsets;
    for (size_t k = 0; k < island.num_contours(); ++k)
        offsets.emplace_back(island.contour_or_hole(k).points.size(), 0.f);

    while (!windows.empty()) {
        bool changed = false;
        for (const ExPolygon &window : windows) {
            if (cancel) cancel();
            const BoundingBox box = get_extents(window);
            for (size_t k = 0; k < island.num_contours(); ++k) {
                const Points &ring = island.contour_or_hole(k).points;
                auto &inset = offsets[k];
                for (size_t i = 0, j = ring.size() - 1; i < ring.size(); j = i++) {
                    if (inset[i] != 0.f && inset[j] != 0.f) continue;
                    if (!Line(ring[j], ring[i]).clip_with_bbox(box)) continue;
                    inset[i] = inset[j] = -float(model_geometry_tolerance);
                    changed = true;
                }
            }
        }
        if (!changed) return std::nullopt;

        ExPolygons trimmed = variable_offset_inner_ex(island, offsets);
        if (trimmed.empty() || !valid_footprint(trimmed)) return std::nullopt;

        // Keep owners separate: combining their rings can hide a positive
        // intersection. A hole may open to the outside but cannot gain fill.
        windows.clear();
        bool clear = true;
        const auto check = [&](const ExPolygons &blocked) {
            if (cancel) cancel();
            if (!fill_domains_share_interior(trimmed, blocked)) return;
            clear = false;
            append(windows, fill_contact_windows(trimmed, blocked, width, cancel));
        };
        if (!holes.empty()) check(holes);
        for (const ExPolygons *claim : claims) check(*claim);
        if (clear) return trimmed;
    }
    return std::nullopt;
}

// A printable band may include disconnected clipping needles. When one
// is wholly inside an earlier claim, treating the entire band as a single
// conflict forces needless cuts on all its printable islands.
bool trim_sparse_contact_fragments(ExPolygons &area, const std::vector<const ExPolygons *> &claims,
    double pitch, const LayerBand &band, std::vector<double> &used, const std::function<void()> &cancel)
{
    const double budget = sub_bead_area_budget(pitch);
    const auto fragment = [&](const ExPolygon &island) {
        if (cancel) cancel();
        const double net = island.area();
        if (!(net > 0. && net <= budget) || !island.is_valid()) return false;
        const double loss = fill_island_loss_bound(island, budget);
        if (!(loss > 0. && loss <= budget)) return false;
        const ExPolygons part{island};
        if (!offset_ex(part, -float(model_geometry_tolerance), jtRound, 0.25).empty()) return false;
        if (std::none_of(claims.begin(), claims.end(),
                [&](const ExPolygons *claim) { return fill_domains_share_interior(part, *claim); })) return false;
        return consume_fill_tip_budget(loss, pitch, band, used);
    };
    auto first = std::remove_if(area.begin(), area.end(), fragment);
    if (first == area.end()) return false;
    BOOST_LOG_TRIVIAL(info) << "[K3 sparse residue] first=" << band.bottom_layer << " last=" << band.top_layer
        << " removed=" << std::distance(first, area.end());
    area.erase(first, area.end());
    return true;
}

// Quantized differences can recreate an island inside the earlier fill, or put a
// crossing just outside the integer intersection. Change only the affected islands.
// The candidate must fit inside the original and clear the original owner by the
// same positive-winding test used for final fill validation.
bool separate_fill_contact(ExPolygons &area, const ExPolygons &owner,
                           const std::vector<const ExPolygons *> &claims, double width, const LayerBand &band,
                           std::vector<double> &used, const std::function<void()> &cancel,
                           const std::vector<bool> &boundary_islands = {})
{
    const BoundingBox bounds = get_extents(owner);
    const double budget = sub_bead_area_budget(width);
    std::array<std::optional<ExPolygons>, model_geometry_tolerance> guards;
    ExPolygons accepted;
    double changed = 0.;
    bool repaired = false;
    for (size_t index = 0; index < area.size(); ++index) {
        if (cancel) cancel();
        const ExPolygon &island = area[index];
        if ((!boundary_islands.empty() && boundary_islands[index]) ||
            !get_extents(island).overlap(bounds) || !fill_domains_share_interior({island}, owner)) {
            accepted.push_back(island);
            continue;
        }
        const ExPolygons source{island};
        if (!sub_bead_fill_contact(source, owner, width)) return false;
        ExPolygons clear;
        std::optional<ExPolygons> windows;
        const double available = budget * (1. - *std::max_element(used.begin() + band.bottom_layer,
                                                                 used.begin() + band.top_layer + 1)) - changed;
        auto accept = [&](ExPolygons candidate) {
            if (!valid_footprint(candidate)) {
                ExPolygons positive;
                for (ExPolygon &part : candidate) {
                    if (part.is_valid() && part.area() > 0.) positive.push_back(std::move(part));
                    else append(positive, positive_mask_islands(part));
                }
                candidate = std::move(positive);
            }
            if (!valid_footprint(candidate) || !geometry_is_covered(candidate, source) ||
                fill_domains_share_interior(candidate, owner)) return false;
            const ExPolygons lost = diff_ex(source, candidate);
            const double cost = candidate.empty() ? fill_island_loss_bound(island, available) :
                std::max(std::abs(island.area() - Slic3r::area(candidate)),
                                         Slic3r::area(lost) + Slic3r::area(diff_ex(candidate, source)));
            if (cost > available || !printable_model_pieces(lost, width * SCALING_FACTOR).empty()) return false;
            changed += cost;
            clear = std::move(candidate);
            return true;
        };
        bool fits = accept(recovery_remainder(source, owner));
        for (size_t i = 0; !fits && i < guards.size(); ++i) {
            if (!guards[i]) guards[i] = offset_ex(owner, float(i + 1), jtRound, 0.25);
            if (!windows) windows = fill_contact_windows(source, owner, width, cancel);
            fits = accept(diff_ex(source, intersection_ex(*guards[i], *windows))) ||
                   accept(diff_ex(source, *guards[i])) ||
                   accept(diff_ex(shrink_ex(source, float(i + 1)), owner));
        }
        // A rounded needle may have no representable exclusive remainder. Its
        // entire positive source must fit the same per-cell loss budget.
        if (!fits && !accept({})) {
            // The island still carries material. Keep its printable remainder
            // and charge the entire edit through the same per-layer budget.
            if (!windows || !valid_footprint(source)) return false;
            auto trimmed = inset_sparse_contacts(island, owner, claims, std::move(*windows), width, cancel);
            if (!trimmed || !accept(std::move(*trimmed))) return false;
        }
        append(accepted, std::move(clear));
        repaired = true;
    }
    if (!repaired || (changed > 0. && !consume_fill_tip_budget(changed, width, band, used))) return false;
    area = std::move(accepted);
    return true;
}

// A suppression reports uncovered area on one fine layer and emits no path.
// Subtract the original deposited owners together. If rounding at a crossing
// survives, reserve at most the local Clipper safety distance around an owner or retained void edge.
void settle_fill_void(ExPolygons &area, const std::vector<const ExPolygons *> &owners, double width,
                      const std::function<void()> &cancel)
{
    ExPolygons settled;
    for (ExPolygon &part : area) {
        if (cancel) cancel();
        const ExPolygons source{part};
        BoundingBox box = get_extents(part);
        box.offset(coord_t(ClipperSafetyOffset) + 1);
        ExPolygons claims;
        std::vector<const ExPolygons *> nearby;
        for (const ExPolygons *owner : owners) {
            const size_t before = claims.size();
            for (const ExPolygon &island : *owner)
                if (box.overlap(get_extents(island))) claims.push_back(island);
            if (before != claims.size()) nearby.push_back(owner);
        }
        auto overlaps = [&](const ExPolygons &candidate) {
            return std::any_of(nearby.begin(), nearby.end(), [&](const ExPolygons *owner) {
                return fill_domains_share_interior(candidate, *owner);
            });
        };
        if (!overlaps(source)) {
            settled.push_back(std::move(part));
            continue;
        }
        ExPolygons clear;
        bool resolved = false;
        for (float margin : {0.f, float(model_geometry_tolerance), ClipperSafetyOffset}) {
            ExPolygons guard;
            for (const ExPolygon &claim : claims)
                if (margin > 0.f) append(guard, offset_ex(claim, margin, jtRound, 0.25));
                else guard.push_back(claim);
            auto accept = [&](ExPolygons candidate) {
                if (!valid_footprint(candidate) || !geometry_is_covered(candidate, source) || overlaps(candidate)) return false;
                const ExPolygons lost = diff_ex(source, candidate);
                const ExPolygons outside = diff_ex(lost, claims);
                if (!outside.empty()) {
                    ExPolygons envelope = offset_ex(claims, ClipperSafetyOffset, jtRound, 0.25);
                    append(envelope, offset_ex(candidate, ClipperSafetyOffset, jtRound, 0.25));
                    if (!geometry_is_covered(outside, envelope) ||
                        !printable_model_pieces(outside, width * SCALING_FACTOR).empty()) return false;
                }
                clear = std::move(candidate);
                return true;
            };
            if (accept(diff_ex(source, guard))) { resolved = true; break; }
            // A rounded cut can fold the void contour back across a coincident
            // edge. Trim the void side only, keeping the original owner and
            // requiring the same coverage, clearance and lost-area checks.
            if (margin == ClipperSafetyOffset) {
                for (float inset : {1.f, float(model_geometry_tolerance), 0.5f * ClipperSafetyOffset}) {
                    const ExPolygons interior = shrink_ex(source, inset, jtRound, 0.25);
                    if (accept(diff_ex(interior, claims)) || accept(diff_ex(interior, guard))) {
                        resolved = true;
                        break;
                    }
                }
            }
        }
        if (resolved) append(settled, std::move(clear));
        else settled.push_back(std::move(part));
    }
    area = std::move(settled);
}

// Subtracting the accumulated raw groups may put a folded tip back in the
// solid demand. Resolve that contact on the final sparse face, before the
// no-overlap mask, recovery ids and paths are tied to it.
bool settle_sparse_surface(const ModelFillBand &domain, ExPolygons &pieces, double width,
                           std::vector<double> &used, const std::function<void()> &cancel)
{
    const ExPolygons &solid = domain.solid_required;
    if (solid.empty() || !geometry_has_overlap(pieces, solid)) return false;
    // A valid face can carry a long, sub-grid spike. Charge the actual
    // cut to the same per-layer budget as contacts between bands.
    const double limit = std::min(width, domain.nozzle.diameter / SCALING_FACTOR);
    if (!separate_fill_contact(pieces, solid, {&solid}, limit, domain.band, used, cancel)) return false;
    BOOST_LOG_TRIVIAL(info) << "[K3 sparse face] band=" << domain.id << " pieces=" << pieces.size();
    return true;
}

// A final sparse cut may leave a needle shared by multiple earlier faces.
// Their integer union can create or erase tiny areas. Prove coverage against
// the original faces of this band, using independent winding as for walls.
bool redundant_sparse_tip(const ModelWallPlan &plan, const ModelFillBand &domain, const ExPolygon &piece,
                          std::vector<double> &used, const std::function<void()> &cancel)
{
    if (!piece.holes.empty() || plan.fill_patches.empty() || plan.fill_patches.back().fill_band_id != domain.id)
        return false;
    const double diameter = domain.nozzle.diameter / SCALING_FACTOR;
    const double limit = sub_bead_area_budget(diameter);
    const double area = piece.area();
    if (!(area > 0. && area <= limit) || !piece.is_valid()) return false;
    const double bound = collapsed_ring_bound(piece.contour);
    if (!(bound <= limit)) return false;

    const BoundingBox bounds = get_extents(piece);
    ExPolygons neighbors;
    for (auto it = plan.fill_patches.rbegin(); it != plan.fill_patches.rend() && it->fill_band_id == domain.id; ++it) {
        if (cancel) cancel();
        const ExPolygon &peer = it->surface.expolygon;
        if (bounds.overlap(get_extents(peer)) && peer.area() > limit)
            neighbors.push_back(peer);
    }
    return deposited_walls_cover(piece, neighbors) && consume_fill_tip_budget(bound, diameter, domain.band, used);
}

void repair_sparse_partition_tip(ExPolygon &piece, const ModelFillBand &domain, double width, std::vector<double> &used)
{
    if (piece.empty() || !piece.holes.empty()) return;
    const Vec2d size = get_extents(piece).size().cast<double>();
    // Bound even a folded contour by its box. Opposite winding can cancel in its signed area.
    const double box_area = size.x() * size.y();
    if (size.squaredNorm() >= width * width || !(box_area > 0. && box_area <= sub_bead_area_budget(width))) return;
    const ExPolygons raw{piece};
    if (valid_footprint(raw) && geometry_is_covered(raw, domain.area)) return;
    if (fill_domains_share_interior(raw, domain.solid_required)) return;

    ExPolygons trimmed = intersection_ex(raw, domain.area);
    const bool keep = trimmed.size() == 1 && valid_footprint(trimmed) &&
        geometry_is_covered(trimmed, domain.area) && !geometry_has_overlap(trimmed, domain.solid_required) &&
        !fill_domains_share_interior(trimmed, domain.solid_required);
    // A recovered domain needs a surviving patch for its provenance. A purely sparse domain
    // has no separate allowance for a missing tip. Leave those failures to the existing checks.
    if (!keep && (domain.solid_required.empty() || domain.recovery_index)) return;
    if (!consume_fill_tip_budget(box_area, width, domain.band, used)) return;
    if (keep) piece = std::move(trimmed.front());
    else piece.clear();
}

ExPolygons fill_footprint(const SurfaceCollection &surfaces, bool sparse = true, bool solid = true,
                          bool include_bottom = true)
{
    Polygons result;
    for (const Surface &surface : surfaces.surfaces)
        if ((include_bottom || !surface.is_bottom()) &&
            ((sparse && surface.surface_type == stInternal) || (solid && surface.is_solid())))
            polygons_append(result, to_polygons(surface.expolygon));
    return union_ex(result);
}

// Split only the band crossing a needed floor. If one side is below the nozzle
// minimum, attach it to its immediate neighbor without moving another required floor.
bool align_sparse_floor(const ModelWallPlan &plan, const FillGroup &group, const std::set<size_t> &floors,
                        size_t floor, std::vector<LayerBand> &bands)
{
    auto it = std::lower_bound(bands.begin(), bands.end(), floor,
        [](const LayerBand &band, size_t layer) { return band.top_layer < layer; });
    if (it == bands.end() || it->bottom_layer > floor) return false;
    if (it->top_layer == floor) return true;
    const auto legal = [&](const LayerBand &band) {
        return band.span.height >= group.nozzle.heights.minimum - EPSILON &&
               band.span.height <= group.nozzle.heights.maximum + EPSILON &&
               clear_interval(plan, group.region, band.bottom_layer, band.top_layer);
    };
    if (it->bottom_layer == 0 && std::abs(plan.grid.bottom_z) <= EPSILON) return false;
    const LayerBand left = band_at(plan.grid, it->bottom_layer, floor);
    const LayerBand right = band_at(plan.grid, floor + 1, it->top_layer);
    const bool left_ok = legal(left), right_ok = legal(right);
    if (left_ok && right_ok) {
        *it = left;
        bands.insert(it + 1, right);
        return true;
    }
    if (right_ok && it != bands.begin()) {
        LayerBand &previous = *(it - 1);
        if (previous.top_layer + 1 != left.bottom_layer || floors.count(previous.top_layer) ||
            (previous.bottom_layer == 0 && std::abs(plan.grid.bottom_z) <= EPSILON)) return false;
        const LayerBand extended = band_at(plan.grid, previous.bottom_layer, floor);
        if (!legal(extended)) return false;
        previous = extended;
        *it = right;
        return true;
    }
    if (left_ok && it + 1 != bands.end()) {
        LayerBand &next = *(it + 1);
        if (right.top_layer + 1 != next.bottom_layer || floors.count(right.top_layer)) return false;
        const LayerBand extended = band_at(plan.grid, floor + 1, next.top_layer);
        if (!legal(extended)) return false;
        next = extended;
        *it = left;
        return true;
    }
    return false;
}

// A regular band uses a stable nozzle ladder. An isolated short tail is a local
// orphan; it must not discard the legal prefix or start a whole-object retry.
std::variant<std::vector<LayerBand>, PlanError> fill_band_ladder(
    const ModelWallPlan &plan, const FillGroup &group, size_t preferred, const std::vector<ExPolygons> &eligible,
    const std::function<void()> &cancel, const SparseFillFloors &floors)
{
    std::vector<LayerBand> result;
    const size_t count = plan.grid.print_z.size();
    const auto required = floors.find(group.region);
    // Never include the first print layer in an explicit combination. Plan
    // each sparse run as a whole so a short tail can borrow a layer rather
    // than dropping below the nozzle minimum after a full-height band.
    for (size_t begin = group.combine_sparse ? 1 : 0; begin < count;) {
        if (cancel) cancel();
        if ((group.combine_sparse && eligible[begin].empty()) ||
            !clear_interval(plan, group.region, begin, begin)) { ++begin; continue; }
        size_t end = begin;
        while (end + 1 < count && clear_interval(plan, group.region, end, end + 1)) {
            if (group.combine_sparse && (eligible[end + 1].empty() ||
                (required != floors.end() && required->second.count(end)))) break;
            ++end;
        }
        LayerBandRequest request;
        request.nozzle = group.nozzle;
        request.source = plan.regions[group.region].source;
        request.bottom_layer = begin;
        request.top_layer = end;
        request.preferred_layer_count = preferred;
        request.bed_contact = begin == 0 && std::abs(plan.grid.bottom_z) <= EPSILON;
        auto planned = plan_layer_bands(plan.grid, request, cancel);
        if (const auto *bands = std::get_if<LayerBandPlan>(&planned)) {
            result.insert(result.end(), bands->bands.begin(), bands->bands.end());
        } else {
            const PlanError &failure = std::get<PlanError>(planned);
            if (failure.code != PlanErrorCode::NoLegalBandCover) return failure;
            for (size_t bottom = begin; bottom <= end;) {
                size_t best = invalid_index, cost = invalid_index;
                for (size_t top = bottom; top <= end; ++top) {
                    if (cancel) cancel();
                    const LayerBand band = band_at(plan.grid, bottom, top);
                    if (band.span.height > group.nozzle.heights.maximum + EPSILON) {
                        if (is_direct_grid_layer(group.nozzle, band)) best = top;
                        break;
                    }
                    if (band.span.height < group.nozzle.heights.minimum - EPSILON) continue;
                    const size_t layers = top - bottom + 1;
                    const size_t distance = layers > preferred ? layers - preferred : preferred - layers;
                    if (distance <= cost) { cost = distance; best = top; }
                }
                if (best == invalid_index) { ++bottom; continue; }
                result.push_back(band_at(plan.grid, bottom, best));
                bottom = best + 1;
            }
        }
        begin = end + 1;
    }
    if (!group.solid && !group.combine_sparse && required != floors.end())
        for (size_t floor : required->second) {
            if (cancel) cancel();
            if (!align_sparse_floor(plan, group, required->second, floor, result))
                return PlanError {PlanErrorCode::ObjectGeometryConflict,
                    "No legal sparse band ends beneath the missing bridge anchor.",
                    plan.regions[group.region].source, group.nozzle.filament_id};
        }
    return result;
}

// Queries use physical Z, including the part of a round bead below its band.
// Keep source order for both the first collision and integer polygon unions.
struct BridgeIndex {
    std::multimap<double, size_t> tops;
    std::vector<BoundingBox> bounds;
    double max_span = 0.;

    void add(const ZSpan &span, const BoundingBox &box)
    {
        tops.emplace(span.top_z, bounds.size());
        bounds.push_back(box);
        max_span = std::max(max_span, span.top_z - span.bottom_z);
    }

    std::vector<size_t> query(double bottom, double top) const
    {
        std::vector<size_t> result;
        const double limit = top + max_span + EPSILON;
        for (auto it = tops.lower_bound(bottom - EPSILON); it != tops.end() && it->first <= limit; ++it)
            result.push_back(it->second);
        std::sort(result.begin(), result.end());
        return result;
    }
};

struct BridgeCandidate {
    size_t index;
    double height;
    const char *reason = "";
    double angle = -1.;
    bool allowed = false;
};

struct BridgeFloor {
    double bottom = std::numeric_limits<double>::max();
    double top = 0.;
    std::vector<BridgeCandidate> candidates;
    std::vector<size_t> walls, fills;
    std::optional<ExPolygons> anchors;
};

void decide_round_bridge(const ModelWallPlan &plan, BridgeCandidate &candidate,
                         BridgeFloor &floor, const BridgeIndex &walls, const BridgeIndex &fills,
                         FillSurfaceCache &cache, const std::function<void()> &cancel)
{
    const auto &patch = plan.fill_patches[candidate.index];
    const double height = candidate.height;
    const double bottom = patch.band.span.top_z - height;
    auto reject = [&](const char *reason) { candidate.reason = reason; };
    if (!std::isfinite(height) || height + EPSILON < patch.band.span.height) {
        reject("Rounded bridge cannot cover the required band; use fixed-height thin bridge.");
        return;
    }
    if (bottom < -EPSILON) {
        reject("Rounded bridge would cross the bed; use fixed-height thin bridge.");
        return;
    }
    for (const auto &boundary : plan.grid.hard_boundaries)
        if (boundary.print_z > bottom + EPSILON && boundary.print_z < patch.band.span.top_z - EPSILON) {
            reject("Rounded bridge would cross a mandatory boundary; use fixed-height thin bridge.");
            return;
        }
    const ExPolygons area {patch.surface.expolygon};
    // Native bridge anchoring may overlap a nozzle-wide boundary strip, but
    // diameter alone does not justify penetration into a solid interior.
    const ExPolygons interior = offset_ex(area, -float(scale_(patch.nozzle.diameter)));
    const ExPolygons boundary_strip = diff_ex(area, interior);
    const auto box = get_extents(patch.surface.expolygon);
    for (size_t index : floor.walls) {
        if (cancel) cancel();
        const auto &span = plan.wall_patches()[index].band.span;
        if (span.top_z <= bottom + EPSILON || span.bottom_z >= patch.band.span.bottom_z - EPSILON) continue;
        // Deposited wall beads can extend past the nominal wall polygon.
        const auto &footprint = cache.wall_footprint(index);
        if (footprint.polygons.empty() || !box.overlap(footprint.bounds)) continue;
        const bool at_floor = std::abs(span.top_z - patch.band.span.bottom_z) <= EPSILON;
        ExPolygons collision = intersection_ex(area, footprint.polygons);
        if (at_floor) collision = diff_ex(collision, boundary_strip);
        if (!collision.empty()) {
            reject("Rounded bridge would penetrate an actual wall below its band; use fixed-height thin bridge.");
            return;
        }
    }
    for (size_t index : floor.walls) {
        if (cancel) cancel();
        const ModelWallPatch &other = plan.wall_patches()[index];
        if (other.region != patch.region && other.band.span.top_z > bottom + EPSILON &&
            other.band.span.bottom_z < patch.band.span.top_z - EPSILON && box.overlap(walls.bounds[index]) &&
            geometry_has_overlap(area, other.area)) {
            reject("Rounded bridge enters another settled material/configuration; use fixed-height thin bridge.");
            return;
        }
    }
    for (size_t index : floor.fills) {
        if (cancel) cancel();
        const auto &other = plan.fill_patches[index];
        if (other.id == patch.id || other.band.span.top_z <= bottom + EPSILON ||
            other.band.span.bottom_z >= patch.band.span.bottom_z - EPSILON || !box.overlap(fills.bounds[index])) continue;
        const ExPolygons footprint {other.surface.expolygon};
        if (other.nozzle.filament_id != patch.nozzle.filament_id && geometry_has_overlap(area, footprint)) {
            reject("Rounded bridge would penetrate a different fill material; use fixed-height thin bridge.");
            return;
        }
        if (!other.surface.is_solid()) continue;
        const bool at_floor = std::abs(other.band.span.top_z - patch.band.span.bottom_z) <= EPSILON;
        ExPolygons collision = intersection_ex(area, footprint);
        if (at_floor) collision = diff_ex(collision, boundary_strip);
        if (!collision.empty()) {
            reject("Rounded bridge would penetrate a solid fill below its band; use fixed-height thin bridge.");
            return;
        }
    }

    // Only a candidate with clear space needs anchors. Use the published solid
    // faces, not the pre-partition demand in FillSurfaceCache::support_at().
    if (!floor.anchors) {
        ExPolygons &anchors = floor.anchors.emplace();
        const double z = patch.band.span.bottom_z;
        for (size_t index : floor.walls) {
            if (cancel) cancel();
            if (std::abs(plan.wall_patches()[index].band.span.top_z - z) <= EPSILON)
                join(anchors, cache.wall_footprint(index).polygons);
        }
        for (size_t index : floor.fills) {
            if (cancel) cancel();
            const auto &other = plan.fill_patches[index];
            if (std::abs(other.band.span.top_z - z) <= EPSILON && other.surface.is_solid())
                join(anchors, ExPolygons{other.surface.expolygon});
        }
    }
    const ExPolygons &anchors = *floor.anchors;
    BridgeDetector detector(area, anchors, scale_(height));
    const double override_angle = Geometry::deg2rad(plan.regions[patch.region].config.bridge_angle.value);
    if (!detector.detect_angle(override_angle)) {
        reject("Rounded bridge has no proven floor anchors; use fixed-height thin bridge.");
        return;
    }
    const double angle = patch.surface.bridge_angle >= 0. ? patch.surface.bridge_angle : detector.angle;
    ExPolygons covered = union_ex(detector.coverage(angle));
    join(covered, anchors);
    if (!diff_ex(area, covered, ApplySafetyOffset::Yes).empty()) {
        reject("Rounded bridge is not fully covered by its actual anchors; use fixed-height thin bridge.");
        return;
    }
    candidate.angle = angle;
    candidate.allowed = true;
    candidate.reason = "Rounded bridge covers the band with checked local clearance and boundary anchoring.";
}

} // namespace

ExPolygons clip_solid_demand(const ExPolygons &area, const ExPolygons &demand)
{
    ExPolygons clipped = intersection_ex(area, demand);
    if (valid_footprint(clipped))
        return clipped;

    // The union of fine solid surfaces may already contain the fold. Only
    // admit a zero-area ring confined to the integer clipping tolerance.
    // Its positive material must still survive the common mask checks.
    for (const ExPolygon &part : demand) {
        if (part.is_valid() && part.area() > 0.) continue;
        if (!part.holes.empty() || part.contour.points.size() < 3 || part.contour.area() != 0.)
            return clipped;
        const ExPolygon hull(Geometry::convex_hull(part.contour.points));
        if (!hull.is_valid() || !shrink_ex({hull}, float(model_geometry_tolerance)).empty())
            return clipped;
    }
    return repair_fill_mask(std::move(clipped), area, demand);
}

// A change of sparse floor affects only an independent, sparse-only group.
// Keep its pre-recovery bands separate from donated/resized final domains.
struct FillPlanner::Fixed {
    struct Primary {
        size_t top = invalid_index;
        ExPolygons area;
    };
    struct Group {
        std::vector<PlannedFill> planned;
        std::vector<ExPolygons> occupied, deferred;
        std::vector<ExPolygons> eligible, remainder;
        std::vector<Primary> primary;
    };
    std::vector<FillGroup> groups;
    std::vector<Group> saved;
    std::vector<std::vector<ExPolygons>> allowed;
    std::vector<SurfaceCollection> surfaces;
};

FillPlanner::FillPlanner(const PrintObject &source, ModelWallPlan &model, const std::function<void()> &checkpoint)
    : object(source), plan(model), cancel(checkpoint) {}

FillPlanner::~FillPlanner() = default;

ValidationResult plan_model_infill(const PrintObject &object, ModelWallPlan &plan,
    const std::function<void()> &cancel, const SparseFillFloors &floors,
    const ModelCountProgress &progress)
{
    return FillPlanner(object, plan, cancel).run(floors, progress);
}

ValidationResult FillPlanner::run(const SparseFillFloors &floors, const ModelCountProgress &progress)
{
    const size_t count = plan.grid.print_z.size();
    if (count == 0 || plan.fine_surfaces.size() != plan.regions.size() || plan.walls.size() != plan.wall_patches().size())
        return PlanError {PlanErrorCode::InvalidGrid, "Fill planning requires classified surfaces and final wall outputs."};
    if (auto failure = validate_settled_model_geometry(plan)) return failure;
    const auto checkpoint = [&] {
        if (cancel) cancel();
        if (object.print()->canceled()) throw CanceledException();
    };
    for (size_t p = 0; p < plan.wall_patches().size(); ++p) {
        checkpoint();
        const ModelWallPatch &wall = plan.wall_patches()[p];
        if (plan.walls[p].patch_id != wall.id)
            return PlanError {PlanErrorCode::InvalidReference, "Fill planning found a stale wall output."};
    }
    for (const auto &region : plan.fine_surfaces)
        if (region.size() != count)
            return PlanError {PlanErrorCode::InvalidGrid, "Fine fill classification differs from the settled grid."};
    auto prior = std::move(fixed);
    std::vector<ModelFillBand> old_bands;
    if (prior) old_bands.swap(plan.fill_bands);
    plan.fill_bands.clear();
    plan.fill_patches.clear();
    plan.fill_recoveries.clear();
    plan.fill_suppressions.clear();
    plan.fills.clear();
    const auto started = std::chrono::steady_clock::now();
    const auto &settled = settled_model_geometry(plan);
    std::vector<std::vector<ExPolygons>> allowed;
    std::vector<ExPolygons> cavities;
    std::vector<FillGroup> groups;
    if (prior) {
        groups = std::move(prior->groups);
        allowed = std::move(prior->allowed);
    } else {
        allowed.resize(plan.regions.size(), std::vector<ExPolygons>(count));
        cavities.resize(plan.wall_patches().size());
        tbb::parallel_for(size_t{0}, cavities.size(), [&](size_t p) {
            checkpoint();
            cavities[p] = intersection_ex(fill_footprint(plan.walls[p].fill_surfaces), plan.wall_patches()[p].area);
        });
        for (size_t p = 0; p < cavities.size(); ++p) {
            checkpoint();
            const auto &wall = plan.wall_patches()[p];
            for (size_t i = wall.band.bottom_layer; i <= wall.band.top_layer; ++i)
                join(allowed[wall.region][i], cavities[p]);
        }
        for (size_t r = 0; r < plan.regions.size(); ++r) {
            checkpoint();
            if (std::none_of(allowed[r].begin(), allowed[r].end(), [](const ExPolygons &area) { return !area.empty(); }))
                continue;
            const PrintRegion &region = object.printing_region(plan.regions[r].source.region_id);
            // The configuration is shared within one region. Different regions are
            // never merged merely because they happen to select the same filament.
            for (bool solid : {true, false}) {
                if (!solid && region.config().sparse_infill_density.value <= 0.) continue;
                const unsigned extruder = region.extruder(solid ? frSolidInfill : frInfill);
                if (extruder == 0)
                    return PlanError {PlanErrorCode::InvalidMapping, "Fill groups require resolved material identities."};
                auto resolved = resolve_nozzle_assignment(object.print()->config(), extruder - 1);
                if (const auto *error = std::get_if<PlanError>(&resolved)) return *error;
                const NozzleAssignment nozzle = std::get<NozzleAssignment>(resolved);
                if (!solid && region.config().infill_combination.value && region.config().sparse_infill_density.value < 100.) {
                    groups.push_back({r, nozzle, true, false});
                    groups.back().combine_sparse = true;
                    continue;
                }
                auto group = std::find_if(groups.begin(), groups.end(), [&](const FillGroup &candidate) {
                    return candidate.region == r && candidate.nozzle.filament_id == nozzle.filament_id;
                });
                if (group == groups.end()) { groups.push_back({r, nozzle, !solid, solid}); }
                else if (solid) group->solid = true;
                else group->sparse = true;
            }
        }
        // Claim solid demand before any independent sparse fill, including the same filament.
        std::stable_sort(groups.begin(), groups.end(), [](const FillGroup &a, const FillGroup &b) {
            return a.solid && !b.solid;
        });
        for (auto &group : groups) {
            const size_t r = group.region;
            group.follows_wall = !group.combine_sparse &&
                std::abs(group.nozzle.diameter - plan.regions[r].nozzle.diameter) <= EPSILON &&
                std::all_of(plan.wall_patches().begin(), plan.wall_patches().end(), [&](const ModelWallPatch &wall) {
                    if (wall.region != r) return true;
                    if (wall.height_policy == ModelHeightPolicy::DirectGrid)
                        return is_direct_grid_layer(group.nozzle, wall.band);
                    const double maximum = wall.height_policy == ModelHeightPolicy::ResidualDiameter ?
                                           group.nozzle.diameter : group.nozzle.heights.maximum;
                    return wall.band.span.height >= group.nozzle.heights.minimum - EPSILON &&
                           wall.band.span.height <= maximum + EPSILON;
                });
        }
        if (floors.empty() && std::any_of(groups.begin(), groups.end(),
                [](const FillGroup &g) { return !g.solid && !g.follows_wall; })) {
            fixed = std::make_unique<Fixed>();
            fixed->groups = groups;
            fixed->saved.resize(groups.size());
        }
    }
    std::vector<PlannedFill> planned;
    std::vector<std::vector<ExPolygons>> occupied(plan.regions.size(), std::vector<ExPolygons>(count));
    std::vector<std::vector<ExPolygons>> deferred_void(plan.regions.size(), std::vector<ExPolygons>(count));
    const double reference_height = object.slicing_parameters().layer_height;
    // Charge sparse domain omissions and repairs to published tips together on each fine layer.
    std::vector<double> used_fill_budget(count, 0.);
    // Classified surfaces stay fixed while publishing a band changes occupancy on every layer it spans.
    std::vector<std::vector<std::optional<ExPolygons>>> mixed_solids(plan.regions.size());
    const auto solid_footprint = [&](size_t r, size_t i) -> const ExPolygons & {
        auto &layers = mixed_solids[r];
        if (layers.empty()) layers.resize(count);
        auto &solid = layers[i];
        if (!solid) solid = fill_footprint(plan.fine_surfaces[r][i].surfaces, false, true);
        return *solid;
    };
    std::vector<std::unordered_map<size_t, std::optional<ExPolygons>>> anchor_voids(plan.regions.size());
    const auto void_footprint = [&](size_t r, size_t anchor) -> const std::optional<ExPolygons> & {
        auto [it, inserted] = anchor_voids[r].try_emplace(anchor);
        if (inserted) {
            Polygons rings;
            for (const Surface &surface : plan.fine_surfaces[r][anchor].surfaces.surfaces)
                if (surface.surface_type == stInternalVoid)
                    polygons_append(rings, to_polygons(surface.expolygon));
            // With input rings the caller still clips, even when their union is empty.
            if (!rings.empty()) it->second = union_ex(rings);
        }
        return it->second;
    };
    size_t reused_groups = 0, reused_bands = 0, reused_surfaces = 0;
    for (size_t g = 0; g < groups.size(); ++g) {
        checkpoint();
        const FillGroup &group = groups[g];
        const size_t r = group.region;
        const size_t group_begin = planned.size();
        auto *saved = fixed ? &fixed->saved[g] : nullptr;
        auto *old = prior ? &prior->saved[g] : nullptr;
        const bool independent_sparse = !group.solid && !group.follows_wall;
        if (old && (!independent_sparse || !floors.count(r))) {
            // Restore the ordered union itself. Re-unioning resized donors
            // gives different integer intersections at a role boundary.
            append(planned, std::move(old->planned));
            occupied[r] = std::move(old->occupied);
            deferred_void[r] = std::move(old->deferred);
            ++reused_groups;
            continue;
        }
        std::vector<unsigned char> unchanged;
        std::vector<ExPolygons> eligible;
        if (old) {
            unchanged.resize(count);
            eligible = std::move(old->eligible);
        } else {
            if (saved && independent_sparse) saved->primary.resize(count);
            eligible.resize(count);
            tbb::parallel_for(size_t{0}, count, [&](size_t i) {
                checkpoint();
                eligible[i] = fill_footprint(plan.fine_surfaces[r][i].surfaces, group.sparse, group.solid);
            });
        }
        const auto remove_sparse_clipping_fragments = [&](ExPolygons &area, const LayerBand &band) {
            if (group.solid) return;
            double width = 0.;
            area.erase(std::remove_if(area.begin(), area.end(), [&](const ExPolygon &island) {
                // An inverted or folded clip result smaller than a single bead
                // cannot carry a sparse line. Preserve every valid island verbatim.
                if (!island.holes.empty() || (island.is_valid() && island.area() > 0.)) return false;
                if (island.contour.points.empty()) return true;
                if (width == 0.)
                    width = object.printing_region(plan.regions[r].source.region_id)
                                .flow(object, frInfill, band.span.height, band.bottom_layer == 0).scaled_width();
                return get_extents(island).size().cast<double>().squaredNorm() < width * width;
            }), area.end());
        };
        const auto required = floors.find(r);
        const auto clear_fill_interval = [&](size_t bottom, size_t top) {
            if (group.combine_sparse && bottom < top && required != floors.end()) {
                const auto floor = required->second.lower_bound(bottom);
                if (floor != required->second.end() && *floor < top) return false;
            }
            return clear_interval(plan, r, bottom, top);
        };
        const auto fit = [&](const LayerBand &band, ExPolygons area) {
            if (!clear_fill_interval(band.bottom_layer, band.top_layer)) return ExPolygons{};
            for (size_t i = band.bottom_layer; i <= band.top_layer && !area.empty(); ++i) {
                checkpoint();
                // Final wall-derived cavities are authoritative. Fine source
                // slices only classify the projected fill; they do not re-cut it.
                if (!geometry_is_covered(area, allowed[r][i])) area = intersection_ex(area, allowed[r][i]);
                if (!geometry_is_covered(area, settled[r][i])) area = intersection_ex(area, settled[r][i]);
                if (geometry_has_overlap(area, occupied[r][i]))
                    area = diff_ex(area, occupied[r][i]);
            }
            remove_sparse_clipping_fragments(area, band);
            return area;
        };
        const auto publish = [&](const LayerBand &band, ExPolygons area, PlanId wall_id,
                                 ModelHeightPolicy policy, bool recovered,
                                 ModelRecoveryKind kind, const LayerBand &source_band) {
            if (area.empty()) return;
            PlannedFill entry;
            entry.domain.region = r;
            entry.domain.band = band;
            entry.domain.area = std::move(area);
            entry.domain.nozzle = group.nozzle;
            entry.domain.wall_patch_id = wall_id;
            entry.domain.height_policy = policy;
            entry.domain.includes_sparse = group.sparse;
            entry.domain.includes_solid = group.solid;
            entry.recovered = recovered;
            entry.recovery_kind = kind;
            entry.recovery_source = source_band;
            // An independent extension moves material out of an already
            // registered donor. Its original layers are still occupied. Only
            // the newly attached cell gains coverage; re-unioning the same
            // material can multiply folded holes elsewhere on the layer.
            // A recovered wall still needs its entire span registered.
            const LayerBand &added = recovered && !wall_id && kind != ModelRecoveryKind::Independent ? source_band : band;
            for (size_t i = added.bottom_layer; i <= added.top_layer; ++i)
                join(occupied[r][i], entry.domain.area);
            planned.push_back(std::move(entry));
        };
        const bool follows_wall = group.follows_wall;
        std::vector<std::shared_ptr<const ExPolygons>> sparse_exclusions;
        double sparse_limit = group.nozzle.diameter;
        const auto fits_combined_height = [&](double height) {
            // Flow stores both width and height as floats and requires width >= height.
            return height <= group.nozzle.diameter + EPSILON &&
                   (!group.combine_sparse || float(height) <= float(sparse_limit));
        };
        if (follows_wall) {
            for (size_t p = 0; p < plan.wall_patches().size(); ++p) {
                checkpoint();
                const ModelWallPatch &wall = plan.wall_patches()[p];
                if (wall.region != r || cavities[p].empty()) continue;
                const size_t anchor = wall.band.bottom_layer == 0 ? 0 : wall.band.top_layer;
                // The wall already owns the cavity through this span. Preserve bottom surfaces for bridge partitioning.
                const auto &blocked = void_footprint(r, anchor);
                ExPolygons solid_demand;
                if (group.solid && (!group.sparse || blocked)) {
                    for (size_t i = wall.band.bottom_layer; i <= wall.band.top_layer; ++i)
                        join(solid_demand, group.sparse ? solid_footprint(r, i) : eligible[i]);
                }
                ExPolygons area;
                if (!group.solid) area = intersection_ex(cavities[p], eligible[anchor]);
                else if (!group.sparse) area = intersection_ex(cavities[p], solid_demand);
                else area = cavities[p];
                if (blocked) {
                    if (group.solid) area = diff_ex(area, diff_ex(*blocked, solid_demand));
                    else area = diff_ex(area, *blocked);
                }
                area = fit(wall.band, std::move(area));
                ModelRecoveryKind kind = ModelRecoveryKind::Independent;
                LayerBand source_band = wall.band;
                if (wall.height_policy == ModelHeightPolicy::ResidualDiameter) {
                    if (!wall.recovery_index || *wall.recovery_index >= plan.recoveries.size())
                        return PlanError {PlanErrorCode::InvalidReference, "Inherited fill band has no wall recovery provenance."};
                    kind = plan.recoveries[*wall.recovery_index].kind;
                    source_band = plan.recoveries[*wall.recovery_index].source_band;
                }
                publish(wall.band, std::move(area), wall.id, wall.height_policy,
                        wall.height_policy == ModelHeightPolicy::ResidualDiameter, kind, source_band);
            }
        } else {
            FillGroup request = group;
            float sparse_clearance = 0.f;
            if (group.combine_sparse) {
                sparse_exclusions.resize(count);
                const PrintRegion &region = object.printing_region(plan.regions[r].source.region_id);
                const Flow flow = region.flow(object, frInfill, reference_height, false);
                sparse_limit = std::min(sparse_limit, double(flow.width()));
                const auto pattern = region.config().sparse_infill_pattern.value;
                const bool grows_to_walls = pattern == ipRectilinear || pattern == ipMonotonic ||
                    pattern == ipGrid || pattern == ipLine || pattern == ipHoneycomb;
                sparse_clearance = 0.5f * region.flow(object, frPerimeter, reference_height).scaled_width() +
                    (grows_to_walls ? 1.5f : 0.5f) * region.flow(object, frSolidInfill, reference_height).scaled_width();
                // Only the scheduling request gets the wider window. Published
                // tasks keep the real nozzle assignment and an explicit policy.
                request.nozzle.heights.maximum = sparse_limit;
            }
            const size_t preferred = group.combine_sparse ? count : size_t(std::max(1, nozzle_layer_band_size(
                object.print()->config(), group.nozzle.diameter, reference_height)));
            auto ladder = fill_band_ladder(plan, request, preferred, eligible, cancel, floors);
            if (const auto *error = std::get_if<PlanError>(&ladder)) return *error;
            std::vector<std::optional<ExPolygons>> without_bottom(count);
            const auto mergeable = [&](size_t i) -> const ExPolygons & {
                if (i == 0 || !group.solid) return eligible[i];
                auto &area = without_bottom[i];
                if (!area) {
                    const auto &surfaces = plan.fine_surfaces[r][i].surfaces;
                    if (std::none_of(surfaces.surfaces.begin(), surfaces.surfaces.end(),
                                     [](const Surface &surface) { return surface.is_bottom(); }))
                        return eligible[i];
                    area = fill_footprint(surfaces, group.sparse, group.solid, false);
                }
                return *area;
            };
            for (LayerBand band : std::get<std::vector<LayerBand>>(ladder)) {
                checkpoint();
                const bool first = band.bottom_layer == 0;
                if (group.combine_sparse) {
                    if (band.bottom_layer == band.top_layer || !fits_combined_height(band.span.height)) continue;
                } else if (!first) {
                    while (band.top_layer > band.bottom_layer && mergeable(band.top_layer).empty())
                        band = band_at(plan.grid, band.bottom_layer, band.top_layer - 1);
                    if (band.span.height < group.nozzle.heights.minimum - EPSILON) continue;
                }
                const auto policy = group.combine_sparse ? ModelHeightPolicy::CombinedSparse :
                    is_direct_grid_layer(group.nozzle, band) ? ModelHeightPolicy::DirectGrid : ModelHeightPolicy::Normal;
                // Primary ladder intervals are disjoint. At an unchanged span
                // the only possible earlier occupant is the same solid group.
                if (old && old->primary[band.bottom_layer].top == band.top_layer) {
                    publish(band, std::move(old->primary[band.bottom_layer].area), 0,
                            policy, false, ModelRecoveryKind::Independent, band);
                    std::fill(unchanged.begin() + band.bottom_layer, unchanged.begin() + band.top_layer + 1, 1);
                    ++reused_bands;
                    continue;
                }
                if (group.combine_sparse) {
                    ExPolygons common = eligible[band.bottom_layer];
                    for (size_t i = band.bottom_layer + 1; i <= band.top_layer && !common.empty(); ++i) {
                        checkpoint();
                        common = intersection_ex(common, eligible[i]);
                    }
                    common = printable_model_pieces(fit(band, std::move(common)), group.nozzle.diameter);
                    if (common.empty()) continue;
                    // Leave the original fine contours intact for a bridge-floor retry.
                    // Only the residual cuts need clearance around the thick bead.
                    const auto exclusion = std::make_shared<const ExPolygons>(offset_ex(common, sparse_clearance));
                    std::fill(sparse_exclusions.begin() + band.bottom_layer,
                              sparse_exclusions.begin() + band.top_layer + 1, exclusion);
                    if (saved) saved->primary[band.bottom_layer] = {band.top_layer, common};
                    publish(band, std::move(common), 0, policy, false, ModelRecoveryKind::Independent, band);
                    continue;
                }
                ExPolygons area = mergeable(first ? 0 : band.top_layer);
                Polygons blocked;
                if (!first)
                    for (size_t i = band.bottom_layer; i < band.top_layer; ++i)
                        for (const Surface &surface : plan.fine_surfaces[r][i].surfaces.surfaces)
                            if (surface.is_bottom()) polygons_append(blocked, to_polygons(surface.expolygon));
                if (!blocked.empty()) area = diff_ex(area, union_ex(blocked));
                area = fit(band, std::move(area));
                if (saved && independent_sparse) saved->primary[band.bottom_layer] = {band.top_layer, area};
                publish(band, std::move(area), 0, policy, false, ModelRecoveryKind::Independent, band);
            }
        }
        std::vector<ExPolygons> remainder(count);
        tbb::parallel_for(size_t{0}, count, [&](size_t i) {
            checkpoint();
            if (old && unchanged[i]) {
                remainder[i] = std::move(old->remainder[i]);
                return;
            }
            // Only material still owed by this group can enter recovery or be
            // recorded as void. A rounded difference may return an entire
            // island already covered by a fill band on the same grid layer.
            if (group.combine_sparse && sparse_exclusions[i]) {
                const ExPolygons fine = diff_ex(eligible[i], *sparse_exclusions[i]);
                if (!fine.empty()) remainder[i] = recovery_remainder(fine, occupied[r][i]);
            } else if (!eligible[i].empty())
                remainder[i] = occupied[r][i].empty() ? eligible[i] : recovery_remainder(eligible[i], occupied[r][i]);
            remainder[i] = fit(band_at(plan.grid, i, i), std::move(remainder[i]));
        });
        if (saved && independent_sparse) {
            saved->eligible = std::move(eligible);
            saved->remainder = remainder;
        }
        if (group.combine_sparse) {
            // Publish in layer order after all parallel cuts and before donor recovery.
            // Sub-minimum cells still need the bounded local recovery below.
            for (size_t i = 0; i < count; ++i) {
                if (remainder[i].empty()) continue;
                checkpoint();
                const LayerBand cell = band_at(plan.grid, i, i);
                if (cell.span.height < group.nozzle.heights.minimum - EPSILON) continue;
                if (i != 0 && !fits_combined_height(cell.span.height))
                    return PlanError {PlanErrorCode::InvalidHeight, "Sparse infill width cannot cover a single layer.",
                                      plan.regions[r].source, group.nozzle.filament_id, cell.span.top_z};
                const auto policy = is_direct_grid_layer(group.nozzle, cell) ?
                    ModelHeightPolicy::DirectGrid : ModelHeightPolicy::Normal;
                publish(cell, std::move(remainder[i]), 0, policy, false, ModelRecoveryKind::Independent, cell);
                remainder[i].clear();
            }
        }
        // Matching-nozzle fill stays on the final wall bands. Independent fill
        // gets only bounded local repairs, never a wall-owner/global role solver.
        if (!follows_wall) {
            // A legal solid line can have a smaller pitch than its nozzle.
            // Test the same printable core as the final source-coverage check,
            // both for an independent band and for an extension of a donor.
            const auto probe_width = [&](const LayerBand &band) {
                double width = group.nozzle.diameter;
                if (group.solid) {
                    const auto &config = object.printing_region(plan.regions[r].source.region_id);
                    const bool bed = band.bottom_layer == 0 && std::abs(plan.grid.bottom_z) <= EPSILON;
                    for (SurfaceType type : solid_fill_roles) {
                        const double spacing = solid_fill_probe_spacing(object, config, group.nozzle, type, band.span.height, bed);
                        if (spacing > 0.) width = std::min(width, spacing);
                    }
                }
                return width;
            };
            for (size_t top = 0; top < count; ++top) {
                while (!remainder[top].empty()) {
                    checkpoint();
                    ExPolygons common = remainder[top];
                    size_t bottom = top;
                    bool found = false;
                    for (size_t candidate = top + 1; candidate-- > 0;) {
                        const LayerBand band = band_at(plan.grid, candidate, top);
                        if (band.span.height > group.nozzle.heights.maximum + EPSILON ||
                            (group.combine_sparse && !fits_combined_height(band.span.height)) ||
                            !clear_fill_interval(candidate, top)) break;
                        if (candidate != top) common = intersection_ex(common, remainder[candidate]);
                        if (common.empty()) break;
                        if (band.span.height >= group.nozzle.heights.minimum - EPSILON) {
                            bottom = candidate; found = true; break;
                        }
                    }
                    if (!found) break;
                    const LayerBand band = band_at(plan.grid, bottom, top);
                    common = printable_model_pieces(fit(band, std::move(common)), probe_width(band));
                    if (common.empty()) break;
                    std::vector<ExPolygons> shrunk;
                    for (size_t i = bottom; i <= top; ++i) shrunk.push_back(diff_ex(remainder[i], common));
                    if (area(remainder[top]) - area(shrunk.back()) < 0.9 * area(common)) break;
                    publish(band, common, 0, ModelHeightPolicy::Normal, true, ModelRecoveryKind::Independent, band);
                    for (size_t i = bottom; i <= top; ++i) remainder[i] = std::move(shrunk[i - bottom]);
                }
            }
            // Bambu's residual-only D ceiling: first extend the slab below,
            // then the slab above. Unchanged footprints keep their old bands.
            for (bool from_above : {false, true}) {
                // A donor can extend to just one adjacent cell in this pass.
                // Index new extensions too, preserving the original scan order.
                std::vector<std::vector<size_t>> donors(count);
                const auto offer = [&](size_t p) {
                    const auto &band = planned[p].domain.band;
                    if (band.bottom_layer == 0 && std::abs(plan.grid.bottom_z) <= EPSILON) return;
                    if (from_above) {
                        if (band.bottom_layer > 0) donors[band.bottom_layer - 1].push_back(p);
                    } else if (band.top_layer + 1 < count) {
                        donors[band.top_layer + 1].push_back(p);
                    }
                };
                for (size_t p = group_begin; p < planned.size(); ++p) offer(p);
                for (size_t step = 0; step < count; ++step) {
                    const size_t layer = from_above ? count - step - 1 : step;
                    if (remainder[layer].empty()) continue;
                    for (size_t p : donors[layer]) {
                        if (remainder[layer].empty()) break;
                        checkpoint();
                        auto &donor = planned[p].domain;
                        if (donor.area.empty()) continue;
                        const LayerBand band = band_at(plan.grid, from_above ? layer : donor.band.bottom_layer,
                                                       from_above ? donor.band.top_layer : layer);
                        if (!fits_combined_height(band.span.height) ||
                            !clear_fill_interval(band.bottom_layer, band.top_layer)) continue;
                        ExPolygons extension = printable_model_pieces(
                            intersection_ex(donor.area, remainder[layer]), probe_width(band));
                        extension = fit(band_at(plan.grid, layer, layer), std::move(extension));
                        if (extension.empty()) continue;
                        ExPolygons pending = diff_ex(remainder[layer], extension);
                        if (area(remainder[layer]) - area(pending) < 0.9 * area(extension)) continue;
                        donor.area = diff_ex(donor.area, extension);
                        remove_sparse_clipping_fragments(donor.area, donor.band);
                        const bool relaxed = band.span.height > group.nozzle.heights.maximum + EPSILON;
                        publish(band, std::move(extension), 0,
                                relaxed ? ModelHeightPolicy::ResidualDiameter : ModelHeightPolicy::Normal,
                                true, relaxed ? (from_above ? ModelRecoveryKind::DiameterUp : ModelRecoveryKind::DiameterDown) :
                                                (from_above ? ModelRecoveryKind::AbsorbUp : ModelRecoveryKind::AbsorbDown),
                                band_at(plan.grid, layer, layer));
                        offer(planned.size() - 1);
                        remainder[layer] = std::move(pending);
                    }
                }
            }
        }
        for (size_t i = 0; i < count; ++i)
            join(deferred_void[r][i], remainder[i]);
        if (saved) {
            saved->planned.assign(planned.begin() + group_begin, planned.end());
            saved->occupied = occupied[r];
            saved->deferred = deferred_void[r];
        }
    }
    if (fixed) fixed->allowed = std::move(allowed);
    anchor_voids.clear();
    PlanId next_id = 1;
    for (const ModelWallPatch &wall : plan.wall_patches()) {
        if (wall.id == std::numeric_limits<PlanId>::max())
            return PlanError {PlanErrorCode::InvalidIdentity, "Fill planning exhausted its identity range."};
        next_id = std::max(next_id, wall.id + 1);
    }
    // Donor resizing is complete. Use the same ordered layer union and original
    // owners as final validation. The union and a single owner can round differently.
    struct LayerOwners { ExPolygons area; std::vector<const ModelFillBand *> domains; };
    plan.fill_bands.reserve(planned.size());
    std::vector<LayerOwners> final_owners(count);
    for (PlannedFill &entry : planned) {
        checkpoint();
        ModelFillBand &domain = entry.domain;
        remove_redundant_holes(domain.area);
        if (domain.area.empty()) continue;
        // A resized donor or an independently clipped band can consist
        // entirely of slivers. Do not give them ownership over a printable
        // band. Keep wall-bound and recovered solids with their provenance.
        const double diameter = domain.nozzle.diameter / SCALING_FACTOR;
        double width = 0.;
        if (!domain.includes_solid || (!domain.wall_patch_id && !entry.recovered &&
                Slic3r::area(domain.area) <= sub_bead_area_budget(diameter))) {
            const bool bed = domain.band.bottom_layer == 0 && std::abs(plan.grid.bottom_z) <= EPSILON;
            width = object.printing_region(plan.regions[domain.region].source.region_id)
                .flow(object, domain.includes_solid ? frSolidInfill : frInfill, domain.band.span.height, bed).scaled_width();
            const double pitch = std::min(width, diameter);
            const double budget = sub_bead_area_budget(pitch);
            if (Slic3r::area(domain.area) <= budget && valid_footprint(domain.area)) {
                double loss = 0.;
                for (const ExPolygon &island : domain.area) {
                    loss += fill_island_loss_bound(island, budget - loss);
                    if (loss > budget) break;
                }
                if (loss > 0. && loss <= budget && shrink_ex(domain.area, float(0.5 * pitch)).empty() &&
                    consume_fill_tip_budget(loss, pitch, domain.band, used_fill_budget)) {
                    BOOST_LOG_TRIVIAL(info) << "[K3 fill residue] region=" << domain.region
                        << " first=" << domain.band.bottom_layer << " last=" << domain.band.top_layer
                        << " cost_mm2=" << loss * SCALING_FACTOR * SCALING_FACTOR;
                    continue;
                }
            }
        }
        if (!domain.includes_solid) {
            struct Contact { size_t layer; const ModelFillBand *owner; };
            const auto contacts = [&] {
                std::vector<Contact> found;
                for (size_t i = domain.band.bottom_layer; i <= domain.band.top_layer; ++i) {
                    checkpoint();
                    const LayerOwners &used = final_owners[i];
                    if (!geometry_has_overlap(domain.area, used.area)) continue;
                    for (const ModelFillBand *prior : used.domains) {
                        if (std::any_of(found.begin(), found.end(),
                                        [prior](const Contact &hit) { return hit.owner == prior; })) continue;
                        if (fill_domains_share_interior(domain.area, prior->area))
                            found.push_back({i, prior});
                    }
                }
                return found;
            };

            // Decide on all original contacts before editing this footprint.
            // A cut for one owner can remove much more than the contact and
            // leave too little clearance budget to resolve another layer.
            const auto boundary_only = [&](const std::vector<Contact> &hits) {
                const size_t first = domain.band.bottom_layer;
                std::vector<double> charged(domain.band.top_layer - first + 1, 0.);
                for (const Contact &hit : hits) {
                    const ModelFillBand &owner = *hit.owner;
                    const auto cost = fill_boundary_fraction(domain, owner, cancel);
                    if (!cost) return false;
                    const size_t last = std::min(domain.band.top_layer, owner.band.top_layer);
                    for (size_t i = std::max(first, owner.band.bottom_layer); i <= last; ++i) {
                        charged[i - first] += *cost;
                        if (used_fill_budget[i] + charged[i - first] > 1.) return false;
                    }
                }
                for (size_t j = 0; j < charged.size(); ++j) used_fill_budget[first + j] += charged[j];
                BOOST_LOG_TRIVIAL(info) << "[K3 fill boundary] band=" << next_id << " owners=" << hits.size();
                return true;
            };

            // Cutting one layer changes this footprint on every layer it spans.
            // Recheck the settled owners after each batch of cuts. Only a reduction
            // in contacts or a newly encountered owner can justify another batch.
            const auto claim_for = [&](const ModelFillBand &prior) -> const ExPolygons * {
                if (domain.region != prior.region) return nullptr;
                const ExPolygons &claim = prior.nozzle.filament_id == domain.nozzle.filament_id ?
                    prior.area : prior.solid_required;
                return claim.empty() ? nullptr : &claim;
            };
            auto pending = contacts();
            std::vector<PlanId> visited;
            while (!pending.empty()) {
                if (boundary_only(pending)) break;
                // All contacts span the same incoming footprint. Retain the
                // original material restrictions and the order of the owners.
                std::vector<const ExPolygons *> claims;
                claims.reserve(pending.size());
                for (const Contact &hit : pending) {
                    const ModelFillBand &prior = *hit.owner;
                    if (std::find(visited.begin(), visited.end(), prior.id) == visited.end())
                        visited.push_back(prior.id);
                    if (const auto *claim = claim_for(prior)) claims.push_back(claim);
                }
                if (trim_sparse_contact_fragments(domain.area, claims, std::min(width, diameter),
                        domain.band, used_fill_budget, cancel)) {
                    pending = contacts();
                    continue;
                }
                const auto separate = [&](bool keep_edges) {
                    bool changed = false;
                    for (const Contact &hit : pending) {
                        const auto *claim = claim_for(*hit.owner);
                        if (!claim || !fill_domains_share_interior(domain.area, *claim)) continue;
                        std::vector<bool> edges;
                        if (keep_edges && fill_boundary_fraction(domain, *hit.owner, cancel, &edges)) continue;
                        if (separate_fill_contact(domain.area, *claim, claims, width, domain.band, used_fill_budget, cancel, edges))
                            changed = true;
                    }
                    return changed;
                };
                // One intrusion must not spend the layer's allowance cutting
                // every unrelated rounded edge. Reclassify after each edit and
                // accept only if all owners and all spanned layers still fit.
                if (pending.size() > 1 || domain.area.size() > 1) {
                    auto original = domain.area;
                    auto budget = used_fill_budget;
                    if (separate(true)) {
                        const auto left = contacts();
                        if (left.empty() || boundary_only(left)) break;
                        domain.area.swap(original);
                        used_fill_budget.swap(budget);
                    }
                }
                const bool changed = separate(false);
                auto remaining = changed ? contacts() : std::move(pending);
                if (remaining.empty()) break;
                if (!changed || (remaining.size() >= pending.size() &&
                    std::all_of(remaining.begin(), remaining.end(), [&](const Contact &hit) {
                        return std::find(visited.begin(), visited.end(), hit.owner->id) != visited.end();
                    }))) {
                    if (changed && boundary_only(remaining)) break;
                    const Contact &hit = remaining.front();
                    return PlanError {PlanErrorCode::ObjectGeometryConflict,
                        "Sparse fill domain still overlaps settled domain " + std::to_string(hit.owner->id) + ".",
                        plan.regions[domain.region].source, domain.nozzle.filament_id, plan.grid.print_z[hit.layer], next_id};
                }
                pending = std::move(remaining);
            }
        }
        if (domain.area.empty()) continue;
        if (next_id == std::numeric_limits<PlanId>::max())
            return PlanError {PlanErrorCode::InvalidIdentity, "Fill planning exhausted its identity range."};
        domain.id = next_id++;
        if (domain.includes_solid) {
            if (!domain.includes_sparse) domain.solid_required = domain.area;
            else {
                ExPolygons demand;
                for (size_t i = domain.band.bottom_layer; i <= domain.band.top_layer; ++i)
                    join(demand, solid_footprint(domain.region, i));
                domain.solid_required = clip_solid_demand(domain.area, demand);
            }
        }
        if (entry.recovered) {
            domain.recovery_index = plan.fill_recoveries.size();
            plan.fill_recoveries.push_back({entry.recovery_kind, domain.region,
                                           entry.recovery_source, domain.area, {}});
        }
        plan.fill_bands.push_back(std::move(domain));
        const ModelFillBand &published = plan.fill_bands.back();
        for (size_t i = published.band.bottom_layer; i <= published.band.top_layer; ++i) {
            final_owners[i].domains.push_back(&published);
            join(final_owners[i].area, published.area);
        }
    }
    mixed_solids.clear();
    // A void is a one-way outcome in the current region, never an instruction
    // to reconstruct all bands or promote an unbounded chain of upper shells.
    for (size_t r = 0; r < deferred_void.size(); ++r)
        for (size_t i = 0; i < count; ++i) {
            checkpoint();
            ExPolygons remaining = std::move(deferred_void[r][i]);
            if (remaining.empty()) continue;
            const LayerBand cell = band_at(plan.grid, i, i);
            const LayerOwners &owners = final_owners[i];
            if (geometry_has_overlap(remaining, occupied[r][i])) {
                remaining = recovery_remainder(remaining, occupied[r][i]);
            }
            // A later rounded difference may recreate a sliver inside an earlier
            // owner. Reconcile the final void against the final owners.
            if (geometry_has_overlap(remaining, owners.area)) {
                const PrintRegion &region = object.printing_region(plan.regions[r].source.region_id);
                const bool bed = i == 0 && std::abs(plan.grid.bottom_z) <= EPSILON;
                const double width = std::min(region.flow(object, frInfill, cell.span.height, bed).scaled_width(),
                                              region.flow(object, frSolidInfill, cell.span.height, bed).scaled_width());
                std::vector<const ExPolygons *> deposited;
                for (const ModelFillBand *published : owners.domains) deposited.push_back(&published->area);
                settle_fill_void(remaining, deposited, width, cancel);
            }
            if (!remaining.empty())
                plan.fill_suppressions.push_back({r, band_at(plan.grid, i, i), std::move(remaining),
                                                  ModelRecoveryKind::SuppressedUnresolved});
        }
    const size_t following = std::count_if(plan.fill_bands.begin(), plan.fill_bands.end(),
        [](const ModelFillBand &band) { return band.wall_patch_id != 0; });
    const size_t orphans = std::count_if(plan.fill_recoveries.begin(), plan.fill_recoveries.end(),
        [](const ModelRecoveryRecord &record) { return record.kind == ModelRecoveryKind::Independent; });
    BOOST_LOG_TRIVIAL(warning) << "[K3 fill domains] object=" << object.id().id
        << " groups=" << groups.size() << " domains=" << plan.fill_bands.size()
        << " wall_following=" << following << " independent=" << plan.fill_bands.size() - following
        << " orphan_recovered=" << orphans << " local_recoveries=" << plan.fill_recoveries.size()
        << " suppressed_cells=" << plan.fill_suppressions.size() << " elapsed_ms="
        << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    using Clock = std::chrono::steady_clock;
    Clock::duration surface_time{}, mask_time{};
    const auto index_started = Clock::now();
    // Solid/mixed groups precede sparse-only groups and retain their exact
    // domains. A changed lower floor can still retype a solid as a bridge.
    std::vector<unsigned char> changed_floor;
    if (prior) {
        changed_floor.resize(count);
        std::vector<std::vector<const ModelFillBand *>> ending(count);
        for (const auto &band : old_bands) ending[band.band.top_layer].push_back(&band);
        std::vector<size_t> cursor(count);
        for (const auto &band : plan.fill_bands) {
            const size_t layer = band.band.top_layer;
            const size_t n = cursor[layer]++;
            const auto &before = ending[layer];
            if (n >= before.size() || before[n]->area != band.area || before[n]->solid_required != band.solid_required)
                changed_floor[layer] = 1;
        }
        for (size_t i = 0; i < count; ++i)
            if (cursor[i] != ending[i].size()) changed_floor[i] = 1;
    }
    if (fixed) fixed->surfaces.resize(plan.fill_bands.size());
    FillSurfaceCache cache(plan, cancel);
    const auto partition_started = Clock::now();
    const auto publish = [&](const ModelFillBand &domain, SurfaceCollection &surfaces) -> ValidationResult {
        cache.finish_domain(domain);
        const auto publish_face = [&](Surface &&surface) -> ValidationResult {
            if (surface.surface_type == stInternal &&
                redundant_sparse_tip(plan, domain, surface.expolygon, used_fill_budget, cancel)) {
                BOOST_LOG_TRIVIAL(info) << "[K3 sparse face] covered tip band=" << domain.id
                    << " area_mm2=" << surface.expolygon.area() * SCALING_FACTOR * SCALING_FACTOR;
                return std::nullopt;
            }
            if (next_id == std::numeric_limits<PlanId>::max())
                return PlanError {PlanErrorCode::InvalidIdentity, "Fill surfaces exhausted their identity range."};
            ModelFillPatch patch;
            patch.id = next_id++;
            patch.fill_band_id = domain.id;
            patch.region = domain.region;
            patch.wall_patch_id = domain.wall_patch_id;
            patch.band = domain.band;
            patch.nozzle = domain.nozzle;
            patch.height_policy = domain.height_policy;
            patch.recovery_index = domain.recovery_index;
            patch.bed_contact = domain.band.bottom_layer == 0 && std::abs(plan.grid.bottom_z) <= EPSILON;
            patch.surface = std::move(surface);
            patch.surface.thickness = domain.band.span.height;
            // The selected anchor is the same one that generated the final
            // wall cavity; swallowed fine layers must not cut this mask again.
            const size_t anchor = domain.band.bottom_layer == 0 ? 0 : domain.band.top_layer;
            const auto mask_started = Clock::now();
            patch.no_overlap = clip_no_overlap(patch.surface.expolygon, plan.fine_surfaces[domain.region][anchor].no_overlap,
                                               domain, used_fill_budget);
            mask_time += Clock::now() - mask_started;
            if (patch.recovery_index) plan.fill_recoveries[*patch.recovery_index].result_patch_ids.push_back(patch.id);
            plan.fill_patches.push_back(std::move(patch));
            return std::nullopt;
        };
        double sparse_width = 0.;
        for (Surface &surface : surfaces.surfaces) {
            // A folded zero-area hole invalidates its entire parent in
            // ExPolygon. Keep the shell and every real hole, including small ones.
            auto &holes = surface.expolygon.holes;
            const size_t before = holes.size();
            holes.erase(std::remove_if(holes.begin(), holes.end(), [&](const Polygon &hole) {
                if (hole.is_clockwise()) return false;
                return consume_fill_tip_budget(collapsed_ring_bound(hole), domain.nozzle.diameter / SCALING_FACTOR,
                                               domain.band, used_fill_budget);
            }), holes.end());
            if (holes.size() < before)
                BOOST_LOG_TRIVIAL(info) << "[K3 collapsed hole] band=" << domain.id << " removed=" << before - holes.size();
            if (surface.surface_type == stInternal && domain.includes_solid && !surface.empty()) {
                if (sparse_width == 0.) {
                    const bool bed = domain.band.bottom_layer == 0 && std::abs(plan.grid.bottom_z) <= EPSILON;
                    sparse_width = object.printing_region(plan.regions[domain.region].source.region_id)
                        .flow(object, frInfill, domain.band.span.height, bed).scaled_width();
                }
                repair_sparse_partition_tip(surface.expolygon, domain, sparse_width, used_fill_budget);
                if (surface.empty()) continue;
                ExPolygons pieces{surface.expolygon};
                if (settle_sparse_surface(domain, pieces, sparse_width, used_fill_budget, cancel)) {
                    for (ExPolygon &piece : pieces)
                        if (auto error = publish_face(Surface(surface, std::move(piece)))) return error;
                    continue;
                }
            }
            if (!surface.empty())
                if (auto error = publish_face(std::move(surface))) return error;
        }
        return std::nullopt;
    };

    // Collect only against settled inputs. Keep publication (IDs, recovery
    // references and per-layer sparse budgets) on the owning thread.
    constexpr size_t batch_size = 32;
    struct Collected {
        SurfaceCollection surfaces;
        std::exception_ptr failure;
        bool reused = false;
    };
    for (size_t begin = 0; begin < plan.fill_bands.size(); begin += batch_size) {
        checkpoint();
        const size_t end = std::min(begin + batch_size, plan.fill_bands.size());
        if (progress) progress(L("Partitioning infill bands: %1% / %2%"), begin, plan.fill_bands.size());
        std::vector<Collected> batch(end - begin);
        const auto surface_started = Clock::now();
        tbb::parallel_for(begin, end, [&](size_t i) {
            auto &result = batch[i - begin];
            const auto &band = plan.fill_bands[i];
            if (prior && band.includes_solid && i < old_bands.size() &&
                (!band.band.bottom_layer || !changed_floor[band.band.bottom_layer - 1])) {
                const auto &old = old_bands[i];
                if (old.includes_solid && old.includes_sparse == band.includes_sparse && old.region == band.region &&
                    old.band.bottom_layer == band.band.bottom_layer && old.band.top_layer == band.band.top_layer &&
                    old.nozzle.filament_id == band.nozzle.filament_id && old.area == band.area &&
                    old.solid_required == band.solid_required) {
                    result.surfaces = std::move(prior->surfaces[i]);
                    result.reused = true;
                    return;
                }
            }
            try { result.surfaces = collect_band_surfaces(object, plan, band, cancel, cache); }
            catch (const CanceledException &) { throw; }
            catch (...) { result.failure = std::current_exception(); }
        });
        surface_time += Clock::now() - surface_started;
        for (size_t i = begin; i < end; ++i) {
            checkpoint();
            const auto &domain = plan.fill_bands[i];
            auto &result = batch[i - begin];
            if (result.failure) {
                try { std::rethrow_exception(result.failure); }
                catch (const std::exception &error) {
                    BOOST_LOG_TRIVIAL(error) << "[K3 fill partition failed] object=" << object.id().id
                        << " region=" << domain.region << " domain=" << domain.id
                        << " filament=" << domain.nozzle.filament_id + 1 << " nozzle=" << domain.nozzle.diameter
                        << " bottom_z=" << domain.band.span.bottom_z << " top_z=" << domain.band.span.top_z
                        << " reason=" << error.what();
                    throw;
                }
            }
            // Store before tip repair, mask clipping and bridge angle selection.
            // Budgets, IDs, provenance and clearance are always evaluated anew.
            if (fixed && domain.includes_solid) fixed->surfaces[i] = result.surfaces;
            if (result.reused) ++reused_surfaces;
            if (auto error = publish(domain, result.surfaces)) return error;
        }
    }
    if (progress) progress(L("Partitioning infill bands: %1% / %2%"), plan.fill_bands.size(), plan.fill_bands.size());
    const auto bridge_started = Clock::now();
    // Wall IDs were checked when the cavities were built. Both the spatial
    // index and the anchors expire on every replan, including sparse floors.
    std::map<double, BridgeFloor> floors_by_z;
    size_t candidates = 0, anchored_floors = 0, round_bridges = 0;
    for (size_t i = 0; i < plan.fill_patches.size(); ++i) {
        checkpoint();
        const auto &patch = plan.fill_patches[i];
        if (auto failure = validate_fill_patch_height(plan, patch)) return failure;
        if (!patch.surface.is_bridge() ||
            !(patch.surface.is_internal_bridge() ? object.config().thick_internal_bridges.value :
                                                   object.config().thick_bridges.value)) continue;
        const auto &span = patch.band.span;
        auto &floor = floors_by_z[span.bottom_z];
        const double height = std::sqrt(plan.regions[patch.region].config.bridge_flow.value) * patch.nozzle.diameter;
        floor.bottom = std::min({floor.bottom, span.bottom_z, span.top_z - height});
        floor.top = std::max(floor.top, span.top_z);
        floor.candidates.push_back({i, height});
        ++candidates;
    }
    if (!floors_by_z.empty()) {
        BridgeIndex walls, fills;
        for (const auto &wall : plan.wall_patches()) {
            checkpoint();
            walls.add(wall.band.span, get_extents(wall.area));
        }
        for (const auto &patch : plan.fill_patches) {
            checkpoint();
            fills.add(patch.band.span, get_extents(patch.surface.expolygon));
        }
        const std::function<void()> bridge_cancel = checkpoint;
        using Floor = decltype(floors_by_z)::value_type;
        std::vector<Floor *> ordered;
        for (auto &entry : floors_by_z) ordered.push_back(&entry);
        size_t completed = 0;
        for (size_t begin = 0; begin < ordered.size(); begin += batch_size) {
            if (progress) progress(L("Checking bridge flow: %1% / %2%"), completed, candidates);
            const size_t end = std::min(begin + batch_size, ordered.size());
            tbb::parallel_for(begin, end, [&](size_t i) {
                auto &[z, floor] = *ordered[i];
                floor.walls = walls.query(floor.bottom, floor.top);
                floor.fills = fills.query(floor.bottom, z);
                for (auto &candidate : floor.candidates) {
                    checkpoint();
                    decide_round_bridge(plan, candidate, floor, walls, fills, cache, bridge_cancel);
                }
            });
            for (size_t i = begin; i < end; ++i) {
                checkpoint();
                auto &floor = ordered[i]->second;
                if (floor.anchors) ++anchored_floors;
                for (const auto &candidate : floor.candidates) {
                    auto &patch = plan.fill_patches[candidate.index];
                    patch.allow_round_bridge = candidate.allowed;
                    if (candidate.allowed) {
                        patch.surface.bridge_angle = candidate.angle;
                        ++round_bridges;
                    }
                    patch.bridge_policy_reason = candidate.reason;
                }
                completed += floor.candidates.size();
                floor = {};
            }
        }
        if (progress) progress(L("Checking bridge flow: %1% / %2%"), candidates, candidates);
    }
    const auto finished = Clock::now();
    using Milliseconds = std::chrono::duration<double, std::milli>;
    BOOST_LOG_TRIVIAL(warning) << "[K3 fill partition] object=" << object.id().id
        << " groups=" << groups.size() << " bands=" << plan.fill_bands.size()
        << " surfaces=" << plan.fill_patches.size() << " local_recoveries=" << plan.fill_recoveries.size()
        << " native_partition=1 safety_offset_mm=" << ClipperSafetyOffset * SCALING_FACTOR
        << " void_cells=" << plan.fill_suppressions.size()
        << " index_ms=" << Milliseconds(partition_started - index_started).count()
        << " collect_surfaces_ms=" << Milliseconds(surface_time).count()
        << " no_overlap_ms=" << Milliseconds(mask_time).count()
        << " publish_patches_ms=" << Milliseconds(bridge_started - partition_started - surface_time).count()
        << " bridge_candidates=" << candidates << " bridge_floors=" << floors_by_z.size()
        << " anchor_floors=" << anchored_floors << " round_bridges=" << round_bridges
        << " reused_groups=" << reused_groups << " reused_sparse_bands=" << reused_bands
        << " reused_surface_domains=" << reused_surfaces
        << " bridge_policy_ms=" << Milliseconds(finished - bridge_started).count()
        << " elapsed_ms=" << Milliseconds(finished - started).count();
    return std::nullopt;
}

} // namespace Slic3r::MultiDiameter::ModelPlanning
