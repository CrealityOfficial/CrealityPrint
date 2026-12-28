#include "MultiDiameterModel.hpp"
#include "SupportMergePlan.hpp"
#include "MultiDiameterFillSurfaceCache.hpp"
#include "ClipperUtils.hpp"
#include "Geometry/ConvexHull.hpp"
#include "Layer.hpp"
#include "Print.hpp"
#include "I18N.hpp"
#include "Slicing.hpp"
#include <algorithm>
#include <cmath>
#include <chrono>
#include <deque>
#include <map>
#include <set>
#include <boost/log/trivial.hpp>
#include <boost/format.hpp>
#include <tbb/parallel_for.h>

namespace Slic3r { namespace MultiDiameter {

namespace {

double floor_z(const LayerGrid &grid, size_t layer)
{
    return layer == 0 ? grid.bottom_z : grid.print_z[layer - 1];
}

LayerBand band_at(const LayerGrid &grid, size_t bottom, size_t top)
{
    const double z = floor_z(grid, bottom);
    return {bottom, top, {z, grid.print_z[top], grid.print_z[top] - z}};
}

void add_area(ExPolygons &to, const ExPolygons &from)
{
    if (from.empty()) return;
    if (to.empty()) { to = from; return; }
    Polygons all = to_polygons(to);
    append(all, to_polygons(from));
    to = union_ex(all);
}

} // namespace

ModelPlanning::PlacedModelSlices::PlacedModelSlices(Print &print, const std::function<void()> &cancel)
{
    if (print.objects().size() == 1 && print.get_object(0)->instances().size() <= 1) return;
    for (size_t index = 0; index < print.objects().size(); ++index) {
        PrintObject &object = *print.get_object(index);
        if (cancel) cancel();
        if (!object.is_step_done(posSlice)) object.slice();
        BoundingBox &bounds = m_object_bounds[&object];
        for (const Layer *layer : object.layers()) {
            if (cancel) cancel();
            for (const LayerRegion *region : layer->regions())
                for (const ExPolygon &island : region->raw_slices) {
                    const BoundingBox box = get_extents(island);
                    m_island_bounds.emplace(&island, box);
                    bounds.merge(box);
                }
        }
    }
}

void ModelPlanning::PlacedModelSlices::record_support(const PrintObject &object, const SupportMergePlan &plan)
{
    if (!m_object_bounds.empty() && !plan.tasks.empty())
        m_support.emplace(&object, &plan);
}

// Express nearby instances' authored model volumes in this object's local XY.
// Each fine cell sees every neighboring slice whose deposited Z interval overlaps.
std::vector<ExPolygons> ModelPlanning::PlacedModelSlices::neighbors(const PrintObject &object, const LayerGrid &grid,
                                                                   const std::function<void()> &cancel,
                                                                   const BoundingBox *support_bounds) const
{
    std::vector<ExPolygons> neighbors;
    if (m_object_bounds.empty()) return neighbors;
    const BoundingBox &local_bounds = support_bounds ? *support_bounds : m_object_bounds.at(&object);
    if (!local_bounds.defined) return neighbors;
    for (const PrintObject *other : object.print()->objects()) {
        const BoundingBox &other_bounds = m_object_bounds.at(other);
        if (!other_bounds.defined) continue;
        const auto support = support_bounds ? m_support.find(other) : m_support.end();
        for (const PrintInstance &placed : other->instances()) {
            for (const PrintInstance &here : object.instances()) {
                if (&placed == &here) continue;
                const Point shift = placed.shift - here.shift;
                // Branches and bed expansion can extend beyond their parent's
                // bounds. Map each actual extrusion interval to every cell it spans.
                if (support != m_support.end()) {
                    for (const auto &task : support->second->tasks) {
                        if (cancel) cancel();
                        if (task.span.top_z <= grid.bottom_z + EPSILON || task.span.bottom_z >= grid.print_z.back() - EPSILON)
                            continue;
                        BoundingBox box = get_extents(task.area);
                        box.translate(shift.x(), shift.y());
                        if (!box.overlap(local_bounds)) continue;
                        const size_t first = std::upper_bound(grid.print_z.begin(), grid.print_z.end(),
                                                              task.span.bottom_z + EPSILON) - grid.print_z.begin();
                        ExPolygons area = task.area;
                        translate(area, shift);
                        if (neighbors.empty()) neighbors.resize(grid.print_z.size());
                        for (size_t i = first; i < neighbors.size() && floor_z(grid, i) < task.span.top_z - EPSILON; ++i)
                            append(neighbors[i], area);
                    }
                }
                BoundingBox bounds = other_bounds;
                bounds.translate(shift.x(), shift.y());
                if (!bounds.overlap(local_bounds)) continue;
                if (neighbors.empty()) neighbors.resize(grid.print_z.size());
                size_t first = 0;
                for (const Layer *layer : other->layers()) {
                    if (cancel) cancel();
                    while (first < neighbors.size() && grid.print_z[first] <= layer->bottom_z() + EPSILON)
                        ++first;
                    if (first == neighbors.size()) break;
                    ExPolygons nearby;
                    for (size_t r = 0; r < layer->region_count(); ++r) {
                        for (const ExPolygon &part : layer->get_region(int(r))->raw_slices) {
                            BoundingBox part_bounds = m_island_bounds.at(&part);
                            part_bounds.translate(shift.x(), shift.y());
                            if (!part_bounds.overlap(local_bounds)) continue;
                            nearby.push_back(part);
                            nearby.back().translate(shift);
                        }
                    }
                    for (size_t i = first; i < neighbors.size() && floor_z(grid, i) < layer->print_z - EPSILON; ++i)
                        append(neighbors[i], nearby);
                }
            }
        }
    }
    return neighbors;
}

namespace {

ValidationResult candidates(const PrintObject &object, ModelWallPlan &plan,
                            const std::function<void()> &cancel)
{
    const size_t count = plan.grid.print_z.size();
    // A local height override on the second layer must not set the preferred band size for the whole object.
    const double regular_height = object.slicing_parameters().layer_height;
    // A diameter owns one ladder over the object grid. Material starts and ends
    // select from it instead of creating a different phase for every colour.
    struct Ladder { NozzleAssignment nozzle; std::vector<LayerBand> bands; };
    std::map<double, Ladder> ladders;
    for (const ModelRegionGeometry &region : plan.regions) {
        cancel();
        if (region.nozzle.filament_id == invalid_tool) continue;
        auto inserted = ladders.emplace(region.nozzle.diameter, Ladder {region.nozzle, {}});
        if (!inserted.second) {
            auto &window = inserted.first->second.nozzle.heights;
            window.minimum = std::max(window.minimum, region.nozzle.heights.minimum);
            window.maximum = std::min(window.maximum, region.nozzle.heights.maximum);
        }
    }
    std::vector<size_t> cuts;
    for (const HardBoundary &boundary : plan.grid.hard_boundaries) {
        const auto found = std::lower_bound(plan.grid.print_z.begin(), plan.grid.print_z.end(), boundary.print_z - EPSILON);
        if (found != plan.grid.print_z.end() && std::abs(*found - boundary.print_z) <= EPSILON)
            cuts.push_back(size_t(found - plan.grid.print_z.begin()) + 1);
    }
    cuts.push_back(count);
    std::sort(cuts.begin(), cuts.end());
    cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
    for (auto &entry : ladders) {
        Ladder &ladder = entry.second;
        if (ladder.nozzle.heights.maximum < ladder.nozzle.heights.minimum)
            return PlanError {PlanErrorCode::ObjectGeometryConflict, "Materials sharing a nozzle diameter have no common printable height window."};
        const size_t preferred = std::max(size_t(1), size_t(nozzle_layer_band_size(object.print()->config(), entry.first, regular_height)));
        size_t begin = 0;
        for (size_t cut : cuts) {
            if (cut <= begin) continue;
            const size_t end = cut - 1;
            LayerBandRequest request;
            request.nozzle = ladder.nozzle;
            request.bottom_layer = begin;
            request.top_layer = end;
            request.preferred_layer_count = preferred;
            request.bed_contact = begin == 0 && std::abs(plan.grid.bottom_z) <= EPSILON;
            auto result = plan_layer_bands(plan.grid, request, cancel);
            if (auto *normal = std::get_if<LayerBandPlan>(&result)) {
                append(ladder.bands, std::move(normal->bands));
            } else {
                const auto &failure = std::get<PlanError>(result);
                if (failure.code != PlanErrorCode::NoLegalBandCover) return failure;
                // These are common ownership proposals, not proof of deposition.
                // Illegal short pieces become explicit no-band orphans below.
                for (size_t bottom = begin; bottom <= end;) {
                    cancel();
                    size_t best = invalid_index, best_cost = invalid_index, last_fitting = invalid_index;
                    for (size_t top = bottom; top <= end; ++top) {
                        const LayerBand band = band_at(plan.grid, bottom, top);
                        if (band.span.height > ladder.nozzle.heights.maximum + EPSILON) break;
                        last_fitting = top;
                        if (band.span.height < ladder.nozzle.heights.minimum - EPSILON) continue;
                        const size_t cells = top - bottom + 1;
                        const size_t cost = cells > preferred ? cells - preferred : preferred - cells;
                        if (cost <= best_cost) { best = top; best_cost = cost; }
                    }
                    if (best == invalid_index) best = last_fitting;
                    if (best == invalid_index) best = bottom;
                    ladder.bands.push_back(band_at(plan.grid, bottom, best));
                    bottom = best + 1;
                }
            }
            begin = cut;
        }
    }
    for (ModelRegionGeometry &region : plan.regions) {
        region.candidates.clear();
        if (region.nozzle.filament_id == invalid_tool) continue;
        for (const LayerBand &band : ladders.at(region.nozzle.diameter).bands) {
            for (size_t begin = band.bottom_layer; begin <= band.top_layer;) {
                cancel();
                if (!region.active[begin]) { ++begin; continue; }
                size_t end = begin;
                while (end < band.top_layer && region.active[end + 1]) ++end;
                region.candidates.push_back(band_at(plan.grid, begin, end));
                begin = end + 1;
            }
        }
    }
    return std::nullopt;
}

struct WallEvent {
    size_t region;
    LayerBand band;
    bool first;
    bool fine;
};

} // namespace

// Geometry only: final support/execution order is not certified at step 4.
// Each patch owns a local XY footprint through its entire Z span. Fine paths
// reserve their cells before ordinary coarse slabs; true first coarse bands
// reserve the bed contour first, as in the reference implementation.
namespace ModelPlanning {
namespace {
// Region -> original band bottom -> finer, complete cover of that band.
using WallBandRefinements = std::map<size_t, std::map<size_t, std::vector<LayerBand>>>;

struct WallMaterialClaim {
    size_t source;
    ExPolygon area;
    std::vector<size_t> owners;
};

bool existing_component(const ExPolygon &part, const ExPolygons &pieces)
{
    const BoundingBox box = get_extents(part);
    return std::any_of(pieces.begin(), pieces.end(), [&](const ExPolygon &p) {
        const auto bounds = get_extents(p);
        return bounds.min == box.min && bounds.max == box.max && expolygons_match(part, p);
    });
}

bool orthogonal_wall_contour(const ExPolygon &p)
{
    for (size_t i = 0; i < p.num_contours(); ++i) {
        const Points &ring = p.contour_or_hole(i).points;
        if (ring.size() < 3) return false;
        Point previous = ring.back();
        for (const Point &v : ring) {
            if (previous.x() != v.x() && previous.y() != v.y()) return false;
            previous = v;
        }
    }
    return true;
}

// A nested island may introduce a hole in the surrounding wall, but cannot
// introduce any rounded intersections. Certify the exact partition before
// changing the coarse footprint. The equal-island path simply reuses it.
bool separate_wall_islands(const ExPolygon &source, const ExPolygons &selected, ExPolygons &outside)
{
    if (selected.size() == 1 && expolygons_match(source, selected.front())) return true;
    const ExPolygons original{source};
    outside = diff_ex(original, selected);
    if (!valid_footprint(outside) || source.area() != Slic3r::area(outside) + Slic3r::area(selected) ||
        fill_domains_share_interior(outside, selected) || !wall_remainder_already_assigned(source, {&outside, &selected}))
        return false;
    std::set<std::pair<coord_t, coord_t>> vertices;
    const auto remember = [&](const ExPolygon &p) {
        for (size_t i = 0; i < p.num_contours(); ++i)
            for (const Point &v : p.contour_or_hole(i).points) vertices.emplace(v.x(), v.y());
    };
    remember(source);
    for (const auto &p : selected) remember(p);
    for (const auto &p : outside) {
        if (!wall_remainder_already_assigned(p, {&original})) return false;
        for (size_t i = 0; i < p.num_contours(); ++i)
            for (const Point &v : p.contour_or_hole(i).points)
                if (vertices.find({v.x(), v.y()}) == vertices.end()) return false;
    }
    return true;
}

bool split_wall_claims(const ModelWallPlan &plan, size_t region, size_t bottom, size_t top, const ExPolygons &source,
                       const std::vector<WallMaterialClaim> &claims, const std::vector<ExPolygons> &occupied,
                       const std::vector<ExPolygons> &neighbors, const std::vector<ExPolygons> &incompatible,
                       const std::vector<ExPolygons> &unsupported,
                       std::map<std::pair<size_t, size_t>, ExPolygons> &bands,
                       ExPolygons &available, const std::function<void()> &cancel)
{
    const auto &owner = plan.regions[region];
    std::map<size_t, std::vector<const WallMaterialClaim *>> by_source;
    for (const auto &claim : claims) by_source[claim.source].push_back(&claim);
    bool changed = false;
    for (size_t k = 0; k < source.size(); ++k) {
        cancel();
        const ExPolygon &original = source[k];
        const auto it = by_source.find(k);
        if (it == by_source.end()) { available.push_back(original); continue; }
        ExPolygons selected, outside;
        std::map<std::pair<size_t, size_t>, ExPolygons> local;
        bool unique = true;
        for (const WallMaterialClaim *claim : it->second) {
            const ExPolygon &part = claim->area;
            const ExPolygons area{part};
            if (std::find(claim->owners.begin(), claim->owners.end(), invalid_index) != claim->owners.end() ||
                fill_domains_share_interior(area, selected)) { unique = false; break; }
            std::vector<std::pair<size_t, size_t>> runs;
            bool clear = true;
            for (size_t i = bottom; i <= top && clear; ++i) {
                if (claim->owners[i - bottom] != region) continue;
                bool blocked = false;
                const ExPolygons *masks[] = {&occupied[i], &incompatible[i], &unsupported[i - bottom],
                                             neighbors.empty() ? nullptr : &neighbors[i]};
                for (const ExPolygons *mask : masks) {
                    if (!mask || mask->empty() || !fill_domains_share_interior(area, *mask)) continue;
                    clear = wall_remainder_already_assigned(part, {mask});
                    blocked = true;
                    break;
                }
                if (blocked) continue;
                clear = wall_remainder_already_assigned(part, {&owner.effective[i]});
                if (runs.empty() || runs.back().second + 1 != i) runs.emplace_back(i, i);
                else runs.back().second = i;
            }
            for (const auto &run : runs) {
                const double height = band_at(plan.grid, run.first, run.second).span.height;
                if (height > owner.nozzle.heights.maximum + EPSILON || height < owner.nozzle.heights.minimum - EPSILON)
                    clear = false;
            }
            if (!clear) continue;
            for (const auto &run : runs) local[run].push_back(part);
            selected.push_back(part);
        }
        if (!unique || selected.empty() || !separate_wall_islands(original, selected, outside)) {
            available.push_back(original);
            continue;
        }
        append(available, std::move(outside));
        for (auto &[span, area] : local) append(bands[span], std::move(area));
        changed = true;
    }
    return changed;
}

// A vertical island whose actual contour, including its holes, survives a
// change of color can be scheduled directly. Group cheap signatures once;
// only identical islands observed in multiple materials need exact tests.
template<class Transfers, class Publish>
void plan_stable_wall_islands(const ModelWallPlan &plan, const std::vector<WallEvent> &events,
    const std::vector<unsigned char> &cut_before, const std::vector<ExPolygons> &reservations,
    const std::vector<ExPolygons> &occupied, const std::vector<ExPolygons> &neighbor,
    const Transfers &transfers, const Publish &publish, const std::function<void()> &cancel)
{
    using Key = std::tuple<coord_t, coord_t, coord_t, coord_t, double, size_t, size_t>;
    struct Entry { Key key; size_t layer, region; const ExPolygon *area; };
    const size_t count = plan.grid.print_z.size();
    std::vector<Entry> entries;
    std::vector<size_t> preferred(plan.regions.size(), 1);
    std::vector<std::vector<const WallEvent *>> crossings(count);
    for (const WallEvent &event : events) {
        preferred[event.region] = std::max(preferred[event.region], event.band.top_layer - event.band.bottom_layer + 1);
        for (size_t i = event.band.bottom_layer + 1; i <= event.band.top_layer; ++i) crossings[i].push_back(&event);
    }
    for (size_t r = 0; r < plan.regions.size(); ++r) {
        const auto &owner = plan.regions[r];
        if (owner.nozzle.filament_id == invalid_tool) continue;
        const double minimum = minimum_recovery_area_mm2(owner.nozzle.diameter);
        for (size_t i = 0; i < count; ++i) {
            cancel();
            for (const ExPolygon &p : owner.effective[i]) {
                const double area = p.area();
                if (area * SCALING_FACTOR * SCALING_FACTOR < minimum) continue;
                const auto bounds = get_extents(p);
                entries.push_back({{bounds.min.x(), bounds.min.y(), bounds.max.x(), bounds.max.y(), area,
                                    p.contour.size(), p.holes.size()}, i, r, &p});
            }
        }
    }
    std::sort(entries.begin(), entries.end(), [](const Entry &a, const Entry &b) {
        return std::tie(a.key, a.layer) < std::tie(b.key, b.layer);
    });
    for (size_t group = 0; group < entries.size();) {
        cancel();
        size_t stop = group + 1;
        while (stop < entries.size() && entries[stop].key == entries[group].key) ++stop;
        size_t first = group; group = stop;
        if (std::none_of(entries.begin()+first+1, entries.begin()+stop,
                [&](const Entry &v) { return v.region != entries[first].region; })) continue;
        // A key may collide. Require identical complete polygons and unique rows;
        // otherwise the ordinary domain-aware producer handles this group.
        const ExPolygon &part = *entries[first].area;
        bool unique = true;
        for (size_t k = first + 1; k < stop && unique; ++k)
            unique = entries[k-1].layer != entries[k].layer && expolygons_match(part, *entries[k].area);
        if (!unique) continue;
        const ExPolygons island{part};
        const auto crossed = [&](size_t cut) {
            if (!cut || cut >= count || cut_before[cut]) return false;
            return std::any_of(crossings[cut].begin(), crossings[cut].end(), [&](const WallEvent *e) {
                const auto &shape = plan.regions[e->region].effective[e->first ? 0 : e->band.top_layer];
                return fill_domains_share_interior(island, shape);
            });
        };
        while (first < stop) {
            size_t last = first + 1;
            while (last < stop && entries[last].layer == entries[last-1].layer+1 && !cut_before[entries[last].layer]) ++last;
            size_t begin = first; first = last;
            // Bed reservations own their entire original span.
            if (entries[begin].layer == 0 && std::abs(plan.grid.bottom_z) <= EPSILON) ++begin;
            while (begin < last && fill_domains_share_interior(island, reservations[entries[begin].layer])) ++begin;
            if (begin == last || crossed(entries[begin].layer) || crossed(entries[last-1].layer+1)) continue;
            bool changed = false;
            for (size_t k = begin+1; k < last && !changed; ++k)
                changed = plan.regions[entries[k].region].nozzle.filament_id !=
                          plan.regions[entries[k-1].region].nozzle.filament_id;
            if (!changed) continue;
            std::vector<std::pair<size_t, LayerBand>> bands;
            bool clear = true;
            const auto group_id = plan.regions[entries[begin].region].transfer_group;
            for (size_t k = begin; k < last && clear;) {
                const size_t r = entries[k].region, start = k;
                while (k < last && entries[k].region == r) ++k;
                const auto &owner = plan.regions[r];
                if (owner.transfer_group != group_id) { clear = false; break; }
                LayerBandRequest request{owner.nozzle, entries[start].layer, entries[k-1].layer, preferred[r], false, owner.source};
                auto result = plan_layer_bands(plan.grid, request, cancel);
                const auto *chosen = std::get_if<LayerBandPlan>(&result);
                if (!chosen) { clear = false; break; }
                for (size_t j = start; j < k && clear; ++j) {
                    const size_t i = entries[j].layer;
                    clear = owner.active[i] && existing_component(part, owner.original[i]) &&
                        !fill_domains_share_interior(island, occupied[i]) &&
                        (neighbor.empty() || !fill_domains_share_interior(island, neighbor[i]));
                    for (size_t t = 0; t < plan.regions.size() && clear; ++t)
                        if (t != r) clear = !fill_domains_share_interior(island, plan.regions[t].original[i]) &&
                                            !fill_domains_share_interior(island, plan.regions[t].effective[i]);
                    for (const auto *record : transfers(i))
                        if (record->target_region != r && fill_domains_share_interior(island, record->area)) clear = false;
                }
                for (const auto &band : chosen->bands) bands.emplace_back(r, band);
            }
            if (clear)
                for (const auto &[r, band] : bands) publish(r, band.bottom_layer, band.top_layer, island, island);
        }
    }
}

// Select a wall which both owns this cell and physically contains the whole
// sliver. An independent island of the same size cannot serve as its keeper.
const ModelWallPatch *covering_wall(const ModelWallPlan &plan, const ModelWallPatch &patch,
    const ExPolygons &island, size_t i, const std::vector<ModelWallPatch *> &candidates)
{
    const auto &region = plan.regions[patch.region];
    const ExPolygon &part = island.front();
    const double minimum_area = minimum_recovery_area_mm2(region.nozzle.diameter);
    const double area = part.area();
    const BoundingBox box = get_extents(part);
    const ModelWallPatch *selected = nullptr;
    for (const ModelWallPatch *other : candidates) {
        if (other == &patch) continue;
        const bool covers = std::any_of(other->area.begin(), other->area.end(), [&](const ExPolygon &body) {
            const BoundingBox enclosing = get_extents(body);
            if (!enclosing.contains(box)) return false;
            if (body.area() * SCALING_FACTOR * SCALING_FACTOR < minimum_area) {
                // A pair of sub-nozzle dots of the same material can also
                // share one physical footprint. Strict hull growth prevents
                // mutual removal or a cycle of coincident owners.
                if (other->region != patch.region || !body.holes.empty() ||
                    enclosing.size().maxCoeff() >= scale_(0.5 * region.nozzle.diameter) ||
                    Geometry::convex_hull(body.contour.points).area() <= Geometry::convex_hull(part.contour.points).area())
                    return false;
            }
            const ExPolygons keeper {body};
            if (wall_remainder_already_assigned(part, {&keeper})) return true;
            if (other->region != patch.region || other->height_policy != patch.height_policy ||
                other->band.bottom_layer > patch.band.bottom_layer ||
                other->band.top_layer < patch.band.top_layer ||
                body.area() * SCALING_FACTOR * SCALING_FACTOR < minimum_area ||
                !covered_native_empty_wall_fold(part, keeper)) return false;
            // A fold touching any other input to its native wall group could
            // affect the merged outline. Only the isolated component may go.
            size_t touching = 0;
            for (const ModelWallPatch *peer : candidates) {
                if (peer->band.bottom_layer != patch.band.bottom_layer || peer->band.top_layer != patch.band.top_layer ||
                    peer->bed_contact != patch.bed_contact || peer->height_policy != patch.height_policy ||
                    plan.regions[peer->region].nozzle.filament_id != region.nozzle.filament_id) continue;
                for (const ExPolygon &component : peer->area)
                    if (box.overlap(get_extents(component)) && ++touching > 1) return false;
            }
            return touching == 1;
        });
        if (!covers) continue;
        if (other->region == patch.region) { selected = other; break; }
        const auto &owner = plan.regions[other->region];
        const auto &raw = region.original[i], &effective = region.effective[i];
        const auto &other_raw = owner.original[i], &other_effective = owner.effective[i];
        const size_t anchor = other->band.top_layer;
        bool assigned = wall_remainder_already_assigned(part, {&other_effective}) &&
                        !fill_domains_share_interior(island, effective);
        if (!assigned && anchor > patch.band.top_layer &&
            plan.grid.print_z[anchor] - plan.grid.print_z[patch.band.top_layer] < owner.nozzle.heights.minimum - EPSILON)
            assigned = wall_remainder_already_assigned(part, {&owner.original[anchor]}) &&
                       wall_remainder_already_assigned(part, {&owner.effective[anchor]}) &&
                       !fill_domains_share_interior(island, region.original[anchor]) &&
                       !fill_domains_share_interior(island, other_raw);
        if (!assigned && intersection_ex(island, raw).empty() && intersection_ex(island, effective).empty() &&
            !wall_remainder_already_assigned(part, {&raw}) && !wall_remainder_already_assigned(part, {&effective}) &&
            std::none_of(raw.begin(), raw.end(), [&](const ExPolygon &p) { return expolygons_match(part, p); })) {
            const auto full_clip = [&](const ExPolygons &mask) {
                return Slic3r::area(intersection_ex(island, mask)) == area && diff_ex(island, mask).empty();
            };
            assigned = full_clip(other_raw) && full_clip(other_effective) &&
                       has_positive_material_intersection(part, other_raw, other_effective);
        }
        if (assigned) selected = other;
    }
    return selected;
}

// Several existing walls can close a paint-boundary sliver collectively.
// Keep each original contour for the winding test, including its holes.
bool jointly_covered_wall_island(const ModelWallPlan &plan, const ModelWallPatch &patch,
    const ExPolygons &island, size_t layer, const std::vector<ModelWallPatch *> &candidates)
{
    const ExPolygon &part = island.front();
    const BoundingBox box = get_extents(part);
    ExPolygons cover, deposited;
    const bool sub_resolution_triangle = part.holes.empty() && part.contour.size() == 3 &&
        part.simplify_p(0.2 * scaled<double>(EPSILON)).empty();
    size_t count = 0;
    bool has_printable_owner = false;
    const double hull_area = Geometry::convex_hull(part.contour.points).area();
    for (const ModelWallPatch *prior : candidates) {
        if (prior->id >= patch.id) continue;
        const auto &region = plan.regions[prior->region];
        const double minimum = minimum_recovery_area_mm2(region.nozzle.diameter);
        bool used = false;
        for (const ExPolygon &body : prior->area) {
            if (!box.overlap(get_extents(body))) continue;
            if (sub_resolution_triangle) deposited.push_back(body);
            const bool printable_size = body.area() * SCALING_FACTOR * SCALING_FACTOR >= minimum;
            if (!printable_size && (!body.holes.empty() || Geometry::convex_hull(body.contour.points).area() <= hull_area))
                continue;
            const ExPolygons actual {body};
            if (!fill_domains_share_interior(island, actual)) continue;
            if (prior->region != patch.region && !has_positive_material_intersection(part, actual, region.effective[layer]))
                continue;
            cover.push_back(body);
            has_printable_owner = has_printable_owner || printable_size;
            used = true;
        }
        if (used) ++count;
    }
    // A triangle which disappears at the native minimum resolution may be
    // split across projected walls of a different material. Keep those walls
    // only if their original positive winding covers the whole triangle here.
    return (has_printable_owner && count >= 2 && deposited_walls_cover(part, cover)) ||
           (sub_resolution_triangle && deposited_walls_cover(part, deposited));
}

// Exact representation of a triangular subtraction when its base is already
// an outer contour edge. Replacing only that edge preserves every other
// vertex and hole, and avoids clipping both sides of the same thin triangle.
std::optional<ExPolygons> notch_on_shared_edge(const ExPolygon &body, const ExPolygons &island)
{
    const Points &tri = island.front().contour.points, &ring = body.contour.points;
    if (tri.size() != 3) return std::nullopt;
    for (size_t k = 0; k < ring.size(); ++k) {
        const Point &a = ring[k], &b = ring[(k + 1) % ring.size()];
        if (a == b || std::find(tri.begin(), tri.end(), a) == tri.end() ||
            std::find(tri.begin(), tri.end(), b) == tri.end()) continue;
        auto third = std::find_if(tri.begin(), tri.end(), [&](const Point &p) { return p != a && p != b; });
        if (third == tri.end() || std::find(ring.begin(), ring.end(), *third) != ring.end()) continue;
        ExPolygons cut {body};
        Points &points = cut.front().contour.points;
        points.insert(points.begin() + k + 1, *third);
        if (body.area() - cut.front().area() == island.front().area() && !fill_domains_share_interior(cut, island))
            return cut;
    }
    return std::nullopt;
}

// Both a wall and its unassigned remainder come from the same cuts.
// A clipping artifact may even put a larger hole on a folded outline.
// Bound the whole point set, including holes, before discarding anything.
void trim_invalid_wall_cuts(ModelWallPlan &plan, std::deque<ModelWallPatch> &patches, WallSeamRepair &seams,
                            const std::function<void()> &cancel)
{
    for (ModelWallPatch &patch : patches)
        if (!patch.recovery_index)
            trim_degenerate_wall_cuts(plan, patch.region, patch.band, patch.area, seams.trimmed_mm2, cancel);
    // A floating flag refers to the entire residual. Keep it on surviving
    // islands when a single invalid cut is removed from that residual.
    for (auto it = plan.residuals.begin(); it != plan.residuals.end();) {
        if (it->kind == ModelResidualKind::TooThin && !it->area.empty()) {
            trim_degenerate_wall_cuts(plan, it->region, it->band, it->area, seams.trimmed_mm2, cancel);
            if (it->area.empty()) {
                it = plan.residuals.erase(it);
                continue;
            }
        }
        ++it;
    }
}

// Settle coordinate-thin islands against the wall that actually covers each
// fine layer. Preserve printable components and return uncovered, under-height
// paint to the existing local recovery pass.
void reconcile_wall_islands(ModelWallPlan &plan, std::deque<ModelWallPatch> &patches,
                           WallSeamRepair &seams, const std::function<void()> &cancel)
{
    std::vector<std::vector<ModelWallPatch *>> by_layer(plan.grid.print_z.size());
    for (ModelWallPatch &patch : patches)
        for (size_t i = patch.band.bottom_layer; i <= patch.band.top_layer; ++i)
            by_layer[i].push_back(&patch);

    bool check_folded_walls = false;
    if (seams.trimmed_mm2.empty()) seams.trimmed_mm2.assign(by_layer.size(), 0.);
    for (ModelWallPatch &patch : patches) {
        cancel();
        const auto &region = plan.regions[patch.region];
        const double minimum_area = minimum_recovery_area_mm2(region.nozzle.diameter);
        const auto assigned_elsewhere = [&](const ExPolygon &part) {
            const double area = part.area();
            if (area == 0. && part.holes.empty() && part.contour.size() == 4) check_folded_walls = true;
            if (!part.holes.empty() || area <= 0. || area * SCALING_FACTOR * SCALING_FACTOR >= minimum_area)
                return false;
            const ExPolygons island {part};
            if (!shrink_ex(island, float(model_geometry_tolerance)).empty())
                return false;
            const double bound = Geometry::convex_hull(part.contour.points).area() * SCALING_FACTOR * SCALING_FACTOR;
            const double budget = sub_bead_area_budget(std::min(region.nozzle.diameter, double(multi_diameter_grid_nozzle_diameter)));
            if (bound <= 0. || bound > budget || !printable_model_pieces(island, region.nozzle.diameter).empty())
                return false;
            std::vector<const ModelWallPatch *> owners;
            std::vector<bool> jointly_covered;
            bool has_owner = false;
            for (size_t i = patch.band.bottom_layer; i <= patch.band.top_layer; ++i) {
                if (seams.trimmed_mm2[i] + bound > budget) return false;
                const ModelWallPatch *selected = covering_wall(plan, patch, island, i, by_layer[i]);
                const bool joint = !selected && jointly_covered_wall_island(plan, patch, island, i, by_layer[i]);
                owners.push_back(selected);
                jointly_covered.push_back(joint);
                has_owner = has_owner || selected != nullptr || joint;
            }
            if (!has_owner) return false;
            std::vector<ModelWallResidual> unresolved;
            for (size_t idx = 0; idx < owners.size();) {
                if (owners[idx] || jointly_covered[idx]) { ++idx; continue; }
                const size_t a = idx;
                while (idx < owners.size() && !owners[idx] && !jointly_covered[idx]) ++idx;
                const auto remaining = band_at(plan.grid, patch.band.bottom_layer + a, patch.band.bottom_layer + idx - 1);
                bool needs_paint = false;
                for (size_t i = remaining.bottom_layer; i <= remaining.top_layer && !needs_paint; ++i)
                    needs_paint = has_positive_material_intersection(part, region.original[i], region.effective[i]);
                if (!needs_paint) continue;
                if (remaining.span.height >= region.nozzle.heights.minimum - EPSILON) return false;
                unresolved.push_back({patch.region, remaining, island, ModelResidualKind::TooThin, false});
            }
            // Keep the material of each physical cell. Where the remaining
            // paint is genuinely present but this nozzle cannot print its
            // Z span alone, the ordinary residual pass owns that exact island.
            for (size_t idx = 0; idx < owners.size(); ++idx) {
                const size_t i = patch.band.bottom_layer + idx;
                if (jointly_covered[idx])
                    plan.dispositions.push_back({ModelDispositionKind::JointWallCoverage, patch.region,
                        invalid_index, band_at(plan.grid, i, i), island});
                else if (owners[idx] && owners[idx]->region != patch.region)
                    plan.dispositions.push_back({ModelDispositionKind::BandProjection, patch.region,
                        owners[idx]->region, band_at(plan.grid, i, i), island});
                seams.trimmed_mm2[i] += bound;
            }
            plan.residuals.insert(plan.residuals.end(), std::make_move_iterator(unresolved.begin()),
                                  std::make_move_iterator(unresolved.end()));
            return true;
        };
        patch.area.erase(std::remove_if(patch.area.begin(), patch.area.end(), assigned_elsewhere), patch.area.end());
    }
    // Conversely, preserve an original painted island enclosed by a later
    // wall. Carve its own footprint only, keeping the surrounding wall, its
    // original holes and the coverage of every physical layer of that wall.
    for (const ModelWallPatch &prior : patches) {
        cancel();
        const auto &paint = plan.regions[prior.region];
        const double minimum_area = minimum_recovery_area_mm2(paint.nozzle.diameter);
        for (const ExPolygon &part : prior.area) {
            const double area = part.area();
            if (!part.holes.empty() || area <= 0. || area * SCALING_FACTOR * SCALING_FACTOR >= minimum_area)
                continue;
            const ExPolygons island {part};
            if (!shrink_ex(island, float(model_geometry_tolerance)).empty()) continue;
            bool painted = true;
            for (size_t i = prior.band.bottom_layer; i <= prior.band.top_layer && painted; ++i)
                for (const ExPolygons *mask : {&paint.original[i], &paint.effective[i]})
                    if (Slic3r::area(intersection_ex(island, *mask)) != area || !diff_ex(island, *mask).empty())
                        painted = false;
            bool true_paint = painted;
            if (!true_paint && part.contour.points.size() == 3) {
                true_paint = true;
                for (size_t i = prior.band.bottom_layer; i <= prior.band.top_layer && true_paint; ++i)
                    true_paint = has_positive_material_intersection(part, paint.original[i], paint.effective[i]);
            }
            if (!true_paint) continue;
            for (size_t i = prior.band.bottom_layer; i <= prior.band.top_layer; ++i)
                for (ModelWallPatch *later : by_layer[i]) {
                    if (later == &prior || i != std::max(prior.band.bottom_layer, later->band.bottom_layer)) continue;
                    const auto &region = plan.regions[later->region];
                    if (region.nozzle.filament_id == paint.nozzle.filament_id) continue;
                    bool excluded = true;
                    for (size_t j = i; j <= std::min(prior.band.top_layer, later->band.top_layer) && excluded; ++j)
                        excluded = intersection_ex(island, region.original[j]).empty() &&
                                   intersection_ex(island, region.effective[j]).empty() &&
                                   !wall_remainder_already_assigned(part, {&region.original[j]});
                    const bool ordinary_cut = painted && later->id > prior.id && excluded;
                    if (!ordinary_cut) {
                        if (part.contour.points.size() != 3 || prior.band.bottom_layer > later->band.bottom_layer ||
                            prior.band.top_layer < later->band.top_layer) continue;
                        bool raw_overlap = false;
                        for (size_t j = later->band.bottom_layer; j <= later->band.top_layer && !raw_overlap; ++j)
                            raw_overlap = fill_domains_share_interior(island, region.original[j]);
                        if (raw_overlap) continue;
                    }
                    for (ExPolygon &candidate : later->area) {
                        if (!get_extents(candidate).contains(get_extents(part))) continue;
                        const ExPolygons body {candidate};
                        if (!wall_occupancy_conflicts(island, body) || !wall_remainder_already_assigned(part, {&body})) continue;
                        ExPolygons cut;
                        if (ordinary_cut) {
                            cut = wall_difference(body, island);
                        } else {
                            auto notch = notch_on_shared_edge(candidate, island);
                            if (!notch) continue;
                            cut = std::move(*notch);
                        }
                        if (cut.size() != 1 || !valid_footprint(cut) || wall_occupancy_conflicts(cut, island) ||
                            !geometry_is_covered(cut, body)) continue;
                        const auto &holes = cut.front().holes;
                        if (!std::all_of(candidate.holes.begin(), candidate.holes.end(), [&](const Polygon &hole) {
                            return std::any_of(holes.begin(), holes.end(), [&](const Polygon &h) { return polygons_match(hole, h); });
                        })) continue;
                        const double removed = std::max(std::abs(candidate.area() - cut.front().area()),
                            Slic3r::area(diff_ex(body, cut))) * SCALING_FACTOR * SCALING_FACTOR;
                        const double budget = sub_bead_area_budget(std::min({paint.nozzle.diameter, region.nozzle.diameter,
                            double(multi_diameter_grid_nozzle_diameter)}));
                        bool covered = true;
                        for (size_t j = later->band.bottom_layer; j <= later->band.top_layer && covered; ++j) {
                            ExPolygons kept = cut;
                            if (prior.band.bottom_layer <= j && j <= prior.band.top_layer) append(kept, island);
                            covered = seams.trimmed_mm2[j] + removed <= budget && geometry_is_covered(body, union_ex(kept));
                        }
                        if (covered) {
                            for (size_t j = later->band.bottom_layer; j <= later->band.top_layer; ++j)
                                seams.trimmed_mm2[j] += removed;
                            candidate = std::move(cut.front());
                        }
                    }
                }
        }
    }
    if (check_folded_walls) settle_generated_wall_folds(plan, patches, cancel);
    trim_invalid_wall_cuts(plan, patches, seams, cancel);
    for (ModelWallPatch &patch : patches)
        seams.trim_collapsed_cuts(plan, patch, by_layer, cancel);
    patches.erase(std::remove_if(patches.begin(), patches.end(),
        [](const ModelWallPatch &patch) { return patch.area.empty(); }), patches.end());
}

// A rounded boolean may put a tiny positive-winding ring in the hole
// list. Remove it only if it lies wholly inside this material on every
// physical layer. Correct holes are preserved verbatim.
void restore_solid_wall_rings(const ModelWallPlan &plan, size_t region_index, const LayerBand &band,
    ExPolygons &area, const std::vector<std::vector<const ExPolygons *>> &previous, WallSeamRepair &seams)
{
    const auto &region = plan.regions[region_index];
    const double budget = sub_bead_area_budget(std::min(region.nozzle.diameter, double(multi_diameter_grid_nozzle_diameter)));
    for (ExPolygon &body : area) {
        if (std::none_of(body.holes.begin(), body.holes.end(), [](const Polygon &h) { return h.is_counter_clockwise(); }))
            continue;
        ExPolygon solid = body;
        solid.holes.erase(std::remove_if(solid.holes.begin(), solid.holes.end(),
            [](const Polygon &h) { return h.is_counter_clockwise(); }), solid.holes.end());
        const ExPolygons parent {solid};
        if (!valid_footprint(parent)) continue;
        double bound = 0.;
        bool certified = true;
        for (const Polygon &hole : body.holes) {
            if (!hole.is_counter_clockwise()) continue;
            if (!hole.is_valid()) { certified = false; break; }
            const ExPolygon part {hole};
            const ExPolygons island {part};
            bound += Geometry::convex_hull(hole.points).area() * SCALING_FACTOR * SCALING_FACTOR;
            if (bound <= 0. || bound > budget || !shrink_ex(island, float(model_geometry_tolerance)).empty() ||
                !wall_remainder_already_assigned(part, {&parent})) { certified = false; break; }
            for (size_t i = band.bottom_layer; i <= band.top_layer && certified; ++i) {
                certified = wall_remainder_already_assigned(part, {&region.original[i]}) &&
                            wall_remainder_already_assigned(part, {&region.effective[i]});
                if (!certified) break;
                for (const auto &other : plan.regions)
                    if (other.nozzle.filament_id != region.nozzle.filament_id && fill_domains_share_interior(island, other.effective[i])) {
                        certified = false; break;
                    }
                if (certified)
                    certified = std::none_of(previous[i].begin(), previous[i].end(),
                        [&](const ExPolygons *wall) { return fill_domains_share_interior(island, *wall); });
            }
            if (!certified) break;
        }
        if (!certified) continue;
        if (seams.trimmed_mm2.empty()) seams.trimmed_mm2.assign(plan.grid.print_z.size(), 0.);
        for (size_t i = band.bottom_layer; i <= band.top_layer && certified; ++i)
            certified = seams.trimmed_mm2[i] + bound <= budget;
        if (!certified) continue;
        for (size_t i = band.bottom_layer; i <= band.top_layer; ++i)
            seams.trimmed_mm2[i] += bound;
        body = std::move(solid);
    }
}

// A rounded union may cross a patch even when every individual wall passed the
// pairwise test. Recut only this narrow contact against the occupied cells.
// Every cell must retain coverage by this patch or by a wall already deposited.
void trim_aggregate_wall_seam(const ModelWallPlan &plan, size_t region, const LayerBand &band, ExPolygons &area,
    const std::deque<ModelWallPatch> &patches, const std::vector<ExPolygons> &occupied,
    WallSeamRepair &seams, const std::function<void()> &cancel)
{
    const auto width = [&](size_t r, const LayerBand &span) {
        if (!seams.object) return plan.regions[r].nozzle.diameter;
        const bool bed = span.bottom_layer == 0 && std::abs(plan.grid.bottom_z) <= EPSILON;
        return double(seams.object->printing_region(r).flow(*seams.object, frExternalPerimeter, span.span.height,
            bed, plan.outer_wall_width[span.top_layer]).width());
    };
    const BoundingBox bounds = get_extents(area);
    double line_width = std::min(multi_diameter_grid_nozzle_diameter, width(region, band));
    for (const ModelWallPatch &prior : patches) {
        cancel();
        if (prior.band.bottom_layer > band.top_layer || prior.band.top_layer < band.bottom_layer ||
            !bounds.overlap(get_extents(prior.area))) continue;
        if (wall_occupancy_conflicts(area, prior.area)) return;
        line_width = std::min(line_width, width(prior.region, prior.band));
    }

    ExPolygons owners, contacts;
    for (size_t i = band.bottom_layer; i <= band.top_layer; ++i) {
        if (!wall_occupancy_conflicts(area, occupied[i])) continue;
        append(owners, occupied[i]);
        append(contacts, intersection_ex(area, occupied[i]));
        append(contacts, intersection_ex(occupied[i], area));
    }
    contacts = union_ex(contacts);
    const double scale2 = SCALING_FACTOR * SCALING_FACTOR;
    const double budget = sub_bead_area_budget(line_width);
    if (contacts.empty() || Slic3r::area(contacts) * scale2 > budget ||
        !offset_ex(contacts, -float(model_geometry_tolerance), jtSquare).empty()) return;
    owners = union_ex(owners);
    // First use the unmodified occupancy. Allow at most one coordinate of
    // clearance if its rounded intersection still falls inside an earlier wall.
    for (float guard : {0.f, 1.f}) {
        const ExPolygons clip = guard == 0.f ? owners : offset_ex(owners, guard, jtSquare);
        ExPolygons clear;
        for (const ExPolygon &island : area) {
            const ExPolygons piece{island};
            bool touches = false;
            for (size_t i = band.bottom_layer; i <= band.top_layer && !touches; ++i)
                touches = !intersection_ex(piece, occupied[i]).empty() || !intersection_ex(occupied[i], piece).empty();
            if (!touches) {
                clear.push_back(island);
                continue;
            }
            ExPolygons part = wall_difference(piece, clip);
            size_t holes = 0;
            for (const ExPolygon &p : part) holes += p.holes.size();
            if (part.empty() || holes != island.holes.size() || Slic3r::area(part) < 0.5 * island.area()) {
                clear.clear();
                break;
            }
            append(clear, std::move(part));
        }
        if (clear.empty() || !valid_footprint(clear) || !geometry_is_covered(clear, area)) continue;
        const double changed = scale2 * std::max({std::abs(Slic3r::area(area) - Slic3r::area(clear)),
            Slic3r::area(diff_ex(area, clear)), Slic3r::area(diff_ex(clear, area))});
        if (changed > budget) continue;
        if (seams.trimmed_mm2.empty()) seams.trimmed_mm2.assign(occupied.size(), 0.);
        bool fits = true;
        for (size_t i = band.bottom_layer; i <= band.top_layer && fits; ++i) {
            cancel();
            ExPolygons covered = clear;
            add_area(covered, occupied[i]);
            fits = seams.trimmed_mm2[i] + changed <= budget && !wall_occupancy_conflicts(clear, occupied[i]) &&
                   geometry_is_covered(area, covered);
        }
        if (!fits) continue;
        for (size_t i = band.bottom_layer; i <= band.top_layer; ++i) seams.trimmed_mm2[i] += changed;
        area = std::move(clear);
        return;
    }
}

using WallRoundProgress = std::function<void(size_t round, size_t completed, size_t total)>;

// Refinement only changes candidate bands. Raw/effective slices, foreign
// materials, neighbours and disposition records remain fixed until reconcile.
// Keep the previous round's ordered contributions, never the final ownership.
struct WallRound {
    struct Output {
        size_t first_patch, end_patch, first_residual, end_residual;
        bool independent;
    };
    std::vector<WallEvent> events;
    std::vector<std::vector<size_t>> ending;
    std::vector<Output> outputs;
    std::deque<ModelWallPatch> patches;
    std::vector<ModelWallResidual> residuals;
    std::vector<std::vector<const ModelWallPatch *>> owners;
    std::vector<double> trimmed;

    const Output *unchanged(size_t index, const std::vector<WallEvent> &current,
        const std::vector<std::vector<size_t>> &current_ending,
        const std::vector<std::vector<const ModelWallPatch *>> &current_owners,
        const std::vector<double> &current_trimmed) const
    {
        const auto &event = current[index];
        if (events.empty() || event.first || event.fine) return nullptr;
        const auto same = [](const WallEvent &a, const WallEvent &b) {
            return a.region == b.region && a.fine == b.fine && a.first == b.first &&
                a.band.bottom_layer == b.band.bottom_layer && a.band.top_layer == b.band.top_layer;
        };
        const size_t top = event.band.top_layer;
        const auto &candidates = ending[top];
        const auto it = std::find_if(candidates.begin(), candidates.end(),
            [&](size_t e) { return same(event, events[e]); });
        if (it == candidates.end()) return nullptr;
        const Output &saved = outputs[*it];
        if (!saved.independent) return nullptr;
        for (size_t i = event.band.bottom_layer; i <= top; ++i) {
            if ((!trimmed.empty() && trimmed[i] != 0.) || (!current_trimmed.empty() && current_trimmed[i] != 0.))
                return nullptr;
            // A material claim can also depend on a future event ending
            // inside this slab. Compare those anchors in publication order.
            if (i < top) {
                if (ending[i].size() != current_ending[i].size()) return nullptr;
                for (size_t j = 0; j < ending[i].size(); ++j) {
                    const size_t a = ending[i][j], b = current_ending[i][j];
                    if ((a < *it) != (b < index) || !same(events[a], current[b])) return nullptr;
                }
            }
            // Patch IDs are one-based. Only the prefix published before
            // this event affected the original clipping and contributor tests.
            const auto &prior = owners[i];
            const auto &live = current_owners[i];
            if (live.size() > prior.size() ||
                (live.size() < prior.size() && prior[live.size()]->id <= saved.first_patch)) return nullptr;
            for (size_t j = 0; j < live.size(); ++j) {
                const ModelWallPatch &a = *prior[j], &b = *live[j];
                if (a.id > saved.first_patch || a.region != b.region ||
                    a.band.bottom_layer != b.band.bottom_layer || a.band.top_layer != b.band.top_layer ||
                    a.area != b.area) return nullptr;
            }
        }
        return &saved;
    }
};

ValidationResult plan_wall_patches_once(ModelWallPlan &plan, const std::function<void()> &cancel,
                                        const std::vector<ExPolygons> &object_slices, const std::vector<ExPolygons> &neighbor_only,
                                        WallBandRefinements &refinements, WallSeamRepair &seams, WallRound &previous,
                                        size_t round, const WallRoundProgress &progress)
{
    using Clock = std::chrono::steady_clock;
    const auto started = Clock::now();
    const size_t count = plan.grid.print_z.size();
    std::vector<ExPolygons> occupied(count), reservations(count);
    std::vector<WallEvent> events;
    std::vector<unsigned char> cut_before(count, 0);
    for (const HardBoundary &boundary : plan.grid.hard_boundaries) {
        const auto found = std::lower_bound(plan.grid.print_z.begin(), plan.grid.print_z.end(), boundary.print_z - EPSILON);
        if (found != plan.grid.print_z.end() && std::abs(*found - boundary.print_z) <= EPSILON &&
            size_t(found - plan.grid.print_z.begin()) + 1 < count)
            cut_before[size_t(found - plan.grid.print_z.begin()) + 1] = 1;
    }
    plan.residuals.clear();
    for (size_t r = 0; r < plan.regions.size(); ++r) {
        const auto &region = plan.regions[r];
        if (region.nozzle.filament_id == invalid_tool) continue;
        std::vector<unsigned char> covered(count, 0);
        size_t preferred = 1;
        const auto register_event = [&](const LayerBand &band, bool fine) {
            const bool first = band.bottom_layer == 0 && std::abs(plan.grid.bottom_z) <= EPSILON;
            events.push_back({r, band, first, fine});
            for (size_t i = band.bottom_layer; i <= band.top_layer; ++i) covered[i] = 1;
        };
        for (const LayerBand &candidate : region.candidates) {
            cancel();
            preferred = std::max(preferred, candidate.top_layer - candidate.bottom_layer + 1);
            const bool first = candidate.bottom_layer == 0 && std::abs(plan.grid.bottom_z) <= EPSILON;
            size_t top = candidate.top_layer;
            // The bed contour owns the complete first band. Later bands may
            // pull an empty top down to the highest layer this material owns.
            if (first) {
                if (region.effective.front().empty()) continue;
            } else {
                while (top > candidate.bottom_layer && region.effective[top].empty()) --top;
                if (region.effective[top].empty()) continue;
            }
            const LayerBand live = band_at(plan.grid, candidate.bottom_layer, top);
            if (live.span.height < region.nozzle.heights.minimum - EPSILON ||
                (live.span.height > region.nozzle.heights.maximum + EPSILON &&
                 !is_direct_grid_layer(region.nozzle, live))) continue;
            register_event(live, candidate.bottom_layer == candidate.top_layer);
        }
        // Only material runs not served by any legal ladder event are orphans.
        // Sloped-wall differences inside a served band are normal sampling,
        // never rediscovered afterwards from source minus emitted footprints.
        for (size_t begin = 0; begin < count;) {
            if (covered[begin] || region.effective[begin].empty()) { ++begin; continue; }
            size_t end = begin;
            while (end + 1 < count && !cut_before[end + 1] && region.active[end + 1] &&
                   !covered[end + 1] && !region.effective[end + 1].empty()) ++end;
            LayerBandRequest request;
            request.nozzle = region.nozzle;
            request.source = region.source;
            request.bottom_layer = begin;
            request.top_layer = end;
            request.preferred_layer_count = preferred;
            request.bed_contact = begin == 0 && std::abs(plan.grid.bottom_z) <= EPSILON;
            auto split = plan_layer_bands(plan.grid, request, cancel);
            if (const auto *bands = std::get_if<LayerBandPlan>(&split)) {
                for (const LayerBand &band : bands->bands)
                    register_event(band, band.bottom_layer == band.top_layer);
            } else {
                if (const auto &error = std::get<PlanError>(split); error.code != PlanErrorCode::NoLegalBandCover)
                    return error;
                ExPolygons area;
                for (size_t i = begin; i <= end; ++i) add_area(area, region.effective[i]);
                if (!area.empty())
                    plan.residuals.push_back({r, band_at(plan.grid, begin, end), std::move(area), ModelResidualKind::NoBand, false});
            }
            begin = end + 1;
        }
    }
    std::stable_sort(events.begin(), events.end(), [&plan](const WallEvent &a, const WallEvent &b) {
        if (a.band.bottom_layer != b.band.bottom_layer) return a.band.bottom_layer < b.band.bottom_layer;
        const double ad = plan.regions[a.region].nozzle.diameter;
        const double bd = plan.regions[b.region].nozzle.diameter;
        if (ad != bd) return ad > bd;
        if (a.band.top_layer != b.band.top_layer) return a.band.top_layer < b.band.top_layer;
        return a.region < b.region;
    });

    // A physical reservation is not permission to override an incompatible
    // local configuration. Cache their coordinated reference independently.
    std::map<size_t, std::vector<ExPolygons>> foreign_domains;
    // Include implicit events covering a previously unscheduled span. All
    // domains must exist before parallel slab sampling starts.
    for (const WallEvent &event : events) {
        const size_t group = plan.regions[event.region].transfer_group;
        auto [entry, inserted] = foreign_domains.try_emplace(group, count);
        if (!inserted) continue;
        for (const auto &other : plan.regions) {
            if (other.transfer_group == group) continue;
            for (size_t i = 0; i < count; ++i) {
                cancel();
                add_area(entry->second[i], other.effective[i]);
            }
        }
    }
    const auto foreign = [&](size_t r) -> const std::vector<ExPolygons> & {
        return foreign_domains.at(plan.regions[r].transfer_group);
    };
    const auto setup_done = Clock::now();
    // Only a real scheduled wall can reserve material from another band.
    std::vector<std::vector<size_t>> events_ending(count);
    std::vector<BoundingBox> anchor_bounds(events.size());
    for (size_t e = 0; e < events.size(); ++e) {
        const WallEvent &event = events[e];
        if (event.first) continue;
        anchor_bounds[e] = get_extents(plan.regions[event.region].effective[event.band.top_layer]);
        events_ending[event.band.top_layer].push_back(e);
    }
    // Built only on first positive contact, after colour coordination and before
    // wall reconciliation can append new projection records.
    std::vector<std::vector<const ModelDisposition *>> layer_transfers;
    const auto transfers_at = [&](size_t layer) -> const std::vector<const ModelDisposition *> & {
        if (layer_transfers.empty()) {
            layer_transfers.resize(count);
            for (const ModelDisposition &record : plan.dispositions)
                for (size_t i = record.band.bottom_layer; i <= record.band.top_layer && i < count; ++i)
                    layer_transfers[i].push_back(&record);
        }
        return layer_transfers[layer];
    };
    auto legal = [&plan](const WallEvent &event) {
        const auto &nozzle = plan.regions[event.region].nozzle;
        return event.band.span.height >= nozzle.heights.minimum - EPSILON &&
               (event.band.span.height <= nozzle.heights.maximum + EPSILON ||
                is_direct_grid_layer(nozzle, event.band));
    };
    struct Slab {
        size_t top;
        ExPolygons area;
    };
    struct Sample {
        ExPolygons source;
        std::vector<ExPolygons> unsupported;
    };
    std::vector<std::vector<Slab>> event_slabs(events.size());
    for (size_t e = 0; e < events.size(); ++e) {
        const auto &event = events[e];
        if (!event.first || event.fine || !legal(event)) continue;
        ExPolygons claim = plan.regions[event.region].effective.front();
        for (size_t i = 0; i <= event.band.top_layer && !claim.empty(); ++i) {
            cancel();
            claim = ModelPlanning::wall_difference(claim, foreign(event.region)[i]);
            claim = ModelPlanning::wall_difference(claim, reservations[i]);
        }
        const auto reserve = [&](size_t top, ExPolygons area) {
            if (area.empty()) return;
            const LayerBand band = band_at(plan.grid, 0, top);
            if (band.span.height < plan.regions[event.region].nozzle.heights.minimum - EPSILON) {
                plan.residuals.push_back({event.region, band, std::move(area), ModelResidualKind::TooThin, false});
                return;
            }
            for (size_t i = 0; i <= top; ++i)
                add_area(reservations[i], area);
            event_slabs[e].push_back({top, std::move(area)});
        };
        // The first band samples the bed contour. A neighbor entering later
        // caps only the part above its footprint, at the last free layer.
        ExPolygons capped;
        for (size_t i = 1; !neighbor_only.empty() && i <= event.band.top_layer; ++i) {
            cancel();
            if (neighbor_only[i].empty()) continue;
            ExPolygons part = unassigned_wall_area(ownership_intersection(claim, neighbor_only[i]), capped);
            if (part.empty()) continue;
            append(capped, part);
            reserve(i - 1, std::move(part));
        }
        reserve(event.band.top_layer, capped.empty() ? std::move(claim) : unassigned_wall_area(claim, capped));
        std::reverse(event_slabs[e].begin(), event_slabs[e].end());
    }
    // Keep contributor addresses stable while accumulating the same per-layer
    // occupancy consumed by recovery and the final ownership audit.
    std::deque<ModelWallPatch> patches;
    std::vector<std::vector<const ExPolygons *>> contributors(count);
    std::vector<std::vector<const ModelWallPatch *>> walls_at(count);
    seams.trimmed_mm2.clear();
    bool independent = false;
    auto publish_patch = [&](size_t r, size_t bottom, size_t top, ExPolygons area, const ExPolygons &source, bool shorter_sibling = false) {
        const double diameter = plan.regions[r].nozzle.diameter;
        const double minimum_recovery_area = minimum_recovery_area_mm2(diameter);
        // A rounded difference can cross its own hole even when its outer ring
        // is counter-clockwise. Recovery checks this demand against each cell's
        // real owner and the walls already deposited before assigning a path.
        area.erase(std::remove_if(area.begin(), area.end(), [&](const ExPolygon &part) {
            if (part.is_valid() && part.area() > 0.) return false;
            auto pending = recover_wall_winding(part, source);
            if (!pending) return false;
            plan.residuals.push_back({r, band_at(plan.grid, bottom, top), std::move(*pending), ModelResidualKind::TooThin, false});
            return true;
        }), area.end());
        std::vector<size_t> occupied_layers;
        for (size_t i = bottom; i <= top; ++i)
            if (!occupied[i].empty() && (occupied_layers.empty() || occupied[i] != occupied[occupied_layers.back()]))
                occupied_layers.push_back(i);
        const auto overlaps_layers = [&](const ExPolygons &shape) {
            for (size_t i : occupied_layers)
                if (wall_occupancy_conflicts(shape, occupied[i])) return true;
            return false;
        };
        // Occupancy is unchanged until this patch is published. Trimming and
        // subdivision may query the identical large footprint several times.
        std::optional<ExPolygons> last_area;
        bool last_conflict = false;
        const auto conflicts = [&](const ExPolygons &shape) {
            if (&shape != &area) return overlaps_layers(shape);
            if (!last_area || *last_area != shape) {
                last_area = shape;
                last_conflict = overlaps_layers(shape);
            }
            return last_conflict;
        };
        const auto clear_seam = [&](ExPolygons &piece) {
            ExPolygons clear = piece;
            for (size_t i = bottom; i <= top; ++i) {
                cancel();
                if (wall_occupancy_conflicts(clear, occupied[i]))
                    if (auto trimmed = trim_wall_seam(clear, occupied[i], &source))
                        clear = std::move(*trimmed);
            }
            if (!conflicts(clear) && geometry_is_covered(piece, clear) && geometry_is_covered(clear, piece))
                piece = std::move(clear);
        };
        if (conflicts(area)) {
            ExPolygons accepted;
            for (ExPolygon &island : area) {
                ExPolygons piece {std::move(island)};
                if (!conflicts(piece)) {
                    accepted.emplace_back(std::move(piece.front()));
                    continue;
                }
                if (piece.front().area() * SCALING_FACTOR * SCALING_FACTOR >= minimum_recovery_area) {
                    // A printable wall may have a rounded contact at one edge.
                    // Preserve the complete body through its original Z span.
                    clear_seam(piece);
                    append(accepted, std::move(piece));
                    continue;
                }
                std::vector<ExPolygons> remainders;
                for (size_t i = bottom; i <= top; ++i) {
                    cancel();
                    if (wall_remainder_already_assigned(piece.front(), contributors[i])) {
                        // This provisional difference owns no area. Its original
                        // registered walls continue to represent all of it.
                        remainders.emplace_back();
                        continue;
                    }
                    auto remainder = resolve_wall_seam(piece.front(), source, plan.regions[r].effective[i], contributors[i]);
                    if (!remainder) break;
                    remainders.emplace_back(std::move(*remainder));
                }
                if (remainders.size() != top - bottom + 1) {
                    accepted.emplace_back(std::move(piece.front()));
                    continue;
                }
                for (size_t i = bottom; i <= top; ++i)
                    if (!remainders[i - bottom].empty())
                        plan.residuals.push_back({r, band_at(plan.grid, i, i), std::move(remainders[i - bottom]),
                                                  ModelResidualKind::TooThin, false});
            }
            area = std::move(accepted);
            // A seam can become visible only against the union of several islands.
            if (area.size() > 1 && conflicts(area))
                clear_seam(area);
            // A taller piece of this very region may have won the same XY for
            // the entire incoming span (for example, the exposed rim of a cap).
            // Its boundary can round back into the shorter piece on a second
            // boolean cut. Recut against those proven owners only, then check
            // the footprint and all layers against the original occupancy.
            if (conflicts(area)) {
                // The remaining decisions consult the candidate ladder, the
                // round's refinements and seam budget. Always redo them.
                independent = false;
                ExPolygons owners;
                for (const ModelWallPatch &prior : patches) {
                    if (prior.region == r && prior.band.bottom_layer <= bottom && prior.band.top_layer >= top)
                        for (const ExPolygon &part : prior.area)
                            if (wall_occupancy_conflicts(area, {part})) owners.push_back(part);
                }
                if (!owners.empty()) {
                    ExPolygons clear = wall_difference(area, offset_ex(owners, 1.f, jtSquare));
                    if (!clear.empty() && valid_footprint(clear) && !conflicts(clear) &&
                        geometry_is_covered(area, clear) && geometry_is_covered(clear, area))
                        area = std::move(clear);
                }
                if (bottom < top) {
                    const auto &region = plan.regions[r];
                    std::vector<size_t> conflicting_cells;
                    for (size_t i = bottom; i <= top; ++i)
                        if (wall_occupancy_conflicts(area, occupied[i]) &&
                            !wall_occupancy_conflicts(region.effective[i], occupied[i]))
                            conflicting_cells.push_back(i);

                    const auto candidate = std::find_if(region.candidates.begin(), region.candidates.end(),
                        [&](const LayerBand &band) { return band.bottom_layer <= bottom && top <= band.top_layer; });
                    if (!conflicting_cells.empty() && candidate != region.candidates.end()) {
                        const bool bed = candidate->bottom_layer == 0 && std::abs(plan.grid.bottom_z) <= EPSILON;
                        const LayerBandRequest request {region.nozzle, candidate->bottom_layer, candidate->top_layer,
                                                        1, bed, region.source};
                        // Prefer the finest complete cover. Among equally legal
                        // layer heights choose an anchor that clears the wall
                        // already assigned to each conflicting cell.
                        const auto span_allowed = [&](size_t begin, size_t end) {
                            size_t anchor = bed && begin == 0 ? begin : end;
                            while (anchor > begin && region.effective[anchor].empty()) --anchor;
                            return std::none_of(conflicting_cells.begin(), conflicting_cells.end(), [&](size_t i) {
                                return begin <= i && i <= end && wall_occupancy_conflicts(region.effective[anchor], occupied[i]);
                            });
                        };
                        auto result = plan_layer_bands(plan.grid, request, cancel, span_allowed);
                        if (auto *cover = std::get_if<LayerBandPlan>(&result); cover && cover->bands.size() > 1)
                            refinements[r].emplace(candidate->bottom_layer, std::move(cover->bands));
                    }
                }
                // After ordinary clipping and legal subdivision, share a tiny
                // color edge with the earlier wall by trimming the later one.
                // Keep one budget across all its blockers and on each fine layer.
                if (conflicts(area) && (shorter_sibling || refinements.empty())) {
                    const bool cleared = seams.trim(plan, r, band_at(plan.grid, bottom, top), area, patches, occupied, cancel);
                    if (!cleared && shorter_sibling) {
                        // Replan the original band with a boundary where the short piece starts.
                        // Both pieces must still fit this nozzle's layer-height limits.
                        const auto &region = plan.regions[r];
                        const auto candidate = std::find_if(region.candidates.begin(), region.candidates.end(),
                            [&](const LayerBand &band) { return band.bottom_layer < bottom && top <= band.top_layer; });
                        if (candidate != region.candidates.end()) {
                            const bool bed = candidate->bottom_layer == 0 && std::abs(plan.grid.bottom_z) <= EPSILON;
                            const LayerBandRequest request {region.nozzle, candidate->bottom_layer, candidate->top_layer, 1, bed, region.source};
                            auto cover = plan_layer_bands(plan.grid, request, cancel,
                                [bottom](size_t first, size_t last) { return last < bottom || first >= bottom; });
                            if (auto *bands = std::get_if<LayerBandPlan>(&cover))
                                refinements[r].emplace(candidate->bottom_layer, std::move(bands->bands));
                        }
                    }
                }
                if (refinements.empty() && conflicts(area))
                    trim_aggregate_wall_seam(plan, r, band_at(plan.grid, bottom, top), area, patches, occupied, seams, cancel);
            }
        }
        if (area.empty()) return;
        const LayerBand settled_band = band_at(plan.grid, bottom, top);
        restore_solid_wall_rings(plan, r, settled_band, area, contributors, seams);
        auto &patch = patches.emplace_back();
        patch.id = PlanId(patches.size());
        patch.region = r;
        patch.band = settled_band;
        if (is_direct_grid_layer(plan.regions[r].nozzle, settled_band))
            patch.height_policy = ModelHeightPolicy::DirectGrid;
        patch.area = std::move(area);
        patch.bed_contact = bottom == 0 && std::abs(plan.grid.bottom_z) <= EPSILON;
        for (size_t i = bottom; i <= top; ++i) {
            cancel();
            extend_occupancy(occupied[i], contributors[i], patch.area);
            walls_at[i].push_back(&patch);
        }
    };
    const auto reservations_done = Clock::now();
    if (plan.regions.size() > 1)
        plan_stable_wall_islands(plan, events, cut_before, reservations, occupied, neighbor_only, transfers_at, publish_patch, cancel);
    const auto stable_islands_done = Clock::now();
    // Fixed-grid regions have no later clipping pass, so reserve them before
    // coarse slabs; first-band reservations are the explicit exception.
    for (const auto &event : events) {
        cancel();
        if (!event.fine || !legal(event)) continue;
        const size_t top = event.band.top_layer;
        ExPolygons area = ModelPlanning::wall_difference(plan.regions[event.region].effective[top], reservations[top]);
        area = ModelPlanning::wall_difference(area, occupied[top]);
        publish_patch(event.region, top, top, std::move(area), plan.regions[event.region].effective[top]);
    }

    const auto fixed_grid_done = Clock::now();
    std::vector<WallRound::Output> outputs(events.size());
    size_t reused = 0;
    const auto prepare_slabs = [&](size_t e) {
        cancel();
        const auto &event = events[e];
        if (event.fine || event.first) return;
        const auto &region = plan.regions[event.region];
        const size_t bottom = event.band.bottom_layer;
        const size_t top = event.band.top_layer;
        auto &slabs = event_slabs[e];
        const ExPolygons &anchor = region.effective[top];
        slabs.push_back({top, anchor});
        // Only a body large enough to accept this nozzle needs a local
        // ceiling. Sloped-wall fringes are the normal layer-band sampling.
        ExPolygons remaining;
        for (size_t i = bottom; i < top; ++i) add_area(remaining, region.effective[i]);
        remaining = ModelPlanning::printable_model_core(diff_ex(remaining, anchor), region.nozzle.diameter);
        for (size_t i = top; i-- > bottom && !remaining.empty();) {
            cancel();
            ExPolygons here = ModelPlanning::printable_model_core(
                intersection_ex(remaining, region.effective[i]), region.nozzle.diameter);
            remaining = diff_ex(remaining, here);
            if (!here.empty()) slabs.push_back({i, std::move(here)});
        }
    };
    const auto sample_source = [&](const WallEvent &event, const Slab &slab, Sample &sample) {
        const auto &region = plan.regions[event.region];
        const auto &range = region.nozzle.heights;
        const size_t bottom = event.band.bottom_layer;
        ExPolygons &source = sample.source;
        source = wall_difference(wall_difference(slab.area, occupied[slab.top]), foreign(event.region)[slab.top]);
        if (source.empty()) return;
        auto &unsupported = sample.unsupported;
        unsupported.resize(slab.top - bottom + 1);
        if (!event.first) {
            ExPolygons thin_faces;
            for (size_t i = bottom; i < slab.top; ++i) {
                unsupported[i - bottom] = ModelPlanning::printable_model_pieces(
                    diff_ex(source, object_slices[i]), region.nozzle.diameter);
                if (band_at(plan.grid, i + 1, slab.top).span.height < range.minimum - EPSILON)
                    add_area(thin_faces, unsupported[i - bottom]);
            }
            for (auto &area : unsupported)
                area = ModelPlanning::printable_model_pieces(intersection_ex(area, thin_faces), region.nozzle.diameter);
        }
    };
    const auto arbitrate_event = [&](size_t e, Sample *prepared) {
        cancel();
        const auto &event = events[e];
        if (event.fine) return;
        const auto &region = plan.regions[event.region];
        const auto &range = region.nozzle.heights;
        const size_t bottom = event.band.bottom_layer;
        auto slabs = std::move(event_slabs[e]);
        for (auto &slab : slabs) {
            cancel();
            Sample sample;
            if (prepared) {
                sample = std::move(*prepared);
                prepared = nullptr;
            } else {
                sample_source(event, slab, sample);
            }
            ExPolygons &source = sample.source;
            if (source.empty()) continue;
            const auto &unsupported = sample.unsupported;
            // Reuse an existing complete material boundary. Rounded seams and
            // partially overlapping paint retain the normal coarse-wall clip.
            std::vector<WallMaterialClaim> claims;
            if (!event.first && bottom < slab.top) {
                const BoundingBox bounds = get_extents(source);
                std::vector<BoundingBox> component_boxes;
                std::vector<signed char> orthogonal;
                for (size_t last = bottom; last < slab.top; ++last)
                    for (size_t other_index : events_ending[last]) {
                        const WallEvent &other = events[other_index];
                        const bool published = other.fine || other_index < e;
                        if (published && other.band.bottom_layer <= bottom) continue;
                        const auto &receiver = plan.regions[other.region];
                        const BoundingBox &box = anchor_bounds[other_index];
                        if (receiver.transfer_group != region.transfer_group || receiver.nozzle.filament_id == region.nozzle.filament_id ||
                            (bounds.max.array() <= box.min.array()).any() || (box.max.array() <= bounds.min.array()).any()) continue;
                        if (component_boxes.empty()) {
                            for (const auto &part : source) component_boxes.push_back(get_extents(part));
                            orthogonal.assign(source.size(), -1);
                        }
                        for (const ExPolygon &anchor : receiver.effective[last]) {
                            const double minimum = minimum_recovery_area_mm2(std::min(region.nozzle.diameter, receiver.nozzle.diameter));
                            if (anchor.area() * SCALING_FACTOR * SCALING_FACTOR < minimum) continue;
                            const BoundingBox anchor_box = get_extents(anchor);
                            std::optional<bool> stable, axis_anchor;
                            for (size_t k = 0; k < source.size(); ++k) {
                                const BoundingBox &coarse_box = component_boxes[k];
                                if ((coarse_box.max.array() <= anchor_box.min.array()).any() ||
                                    (anchor_box.max.array() <= coarse_box.min.array()).any()) continue;
                                const bool inside = coarse_box.contains(anchor_box), enclosing = anchor_box.contains(coarse_box);
                                const auto axis_contact = [&] {
                                    if (!axis_anchor) axis_anchor = orthogonal_wall_contour(anchor);
                                    if (!*axis_anchor) return false;
                                    if (orthogonal[k] < 0) orthogonal[k] = orthogonal_wall_contour(source[k]) ? 1 : 0;
                                    return orthogonal[k] != 0;
                                };
                                if (!inside && !enclosing && !axis_contact()) continue;
                                const bool same = coarse_box.min == anchor_box.min && coarse_box.max == anchor_box.max &&
                                                  expolygons_match(source[k], anchor);
                                const ExPolygon *candidate = &source[k];
                                ExPolygons crossing;
                                if (!same) {
                                    if (!stable) {
                                        stable = true;
                                        for (size_t i = other.band.bottom_layer; i <= last && *stable; ++i)
                                            *stable = existing_component(anchor, receiver.original[i]) && existing_component(anchor, receiver.effective[i]);
                                    }
                                    if (!*stable) continue;
                                    const ExPolygons coarse{source[k]}, receiver_area{anchor};
                                    if (inside && wall_remainder_already_assigned(anchor, {&coarse})) {
                                        candidate = &anchor;
                                    } else if (!enclosing || !wall_remainder_already_assigned(source[k], {&receiver_area})) {
                                        // Axis-aligned integer edges intersect on the same integer grid. Reuse
                                        // the single exact contact only if it is contained by both inputs.
                                        if (!axis_contact()) continue;
                                        crossing = intersection_ex(coarse, receiver_area);
                                        if (crossing.size() != 1 || !valid_footprint(crossing) ||
                                            !wall_remainder_already_assigned(crossing.front(), {&coarse}) ||
                                            !wall_remainder_already_assigned(crossing.front(), {&receiver_area})) continue;
                                        candidate = &crossing.front();
                                    }
                                }
                                const ExPolygon &part = *candidate;
                                if (part.area() * SCALING_FACTOR * SCALING_FACTOR < minimum) continue;
                                const ExPolygons island{part};
                                if (shrink_ex(island, float(model_geometry_tolerance)).empty()) continue;
                                bool owned = true;
                                for (size_t i = other.band.bottom_layer; i <= last && owned; ++i) {
                                    cancel();
                                    const auto exclusive = [&](size_t donor) {
                                        const auto held = exclusive_wall_contact(plan, transfers_at(i), other.region, donor, i, island, cancel);
                                        return wall_remainder_already_assigned(part, {&held});
                                    };
                                    owned = exclusive(event.region);
                                    for (size_t t = 0; t < plan.regions.size() && owned; ++t)
                                        if (t != event.region && t != other.region && !plan.regions[t].effective[i].empty() &&
                                            fill_domains_share_interior(island, plan.regions[t].effective[i])) owned = exclusive(t);
                                    if (!owned) break;
                                    if (published) {
                                        std::vector<const ExPolygons *> actual;
                                        for (const ModelWallPatch *wall : walls_at[i])
                                            if (wall->region == other.region && wall->band.bottom_layer == other.band.bottom_layer &&
                                                wall->band.top_layer == last) actual.push_back(&wall->area);
                                        owned = wall_remainder_already_assigned(part, actual);
                                    } else {
                                        owned = !fill_domains_share_interior(island, occupied[i]) &&
                                                !fill_domains_share_interior(island, foreign(other.region)[i]) &&
                                                (neighbor_only.empty() || !fill_domains_share_interior(island, neighbor_only[i]));
                                    }
                                }
                                if (!owned) continue;
                                auto pos = std::find_if(claims.begin(), claims.end(), [&](const auto &c) {
                                    return c.source == k && expolygons_match(c.area, part);
                                });
                                if (pos == claims.end()) {
                                    claims.push_back({k, part, std::vector<size_t>(slab.top + 1 - bottom, event.region)});
                                    pos = std::prev(claims.end());
                                }
                                for (size_t i = std::max(bottom, other.band.bottom_layer); i <= last; ++i) {
                                    size_t &assigned = pos->owners[i - bottom];
                                    if (assigned == event.region) assigned = other.region;
                                    else if (assigned != other.region) assigned = invalid_index;
                                }
                            }
                        }
                    }
            }
            std::map<std::pair<size_t, size_t>, ExPolygons> local_bands;
            ExPolygons available;
            if (!claims.empty() && split_wall_claims(plan, event.region, bottom, slab.top, source, claims, occupied,
                                                    neighbor_only, foreign(event.region), unsupported, local_bands,
                                                    available, cancel)) {
                for (auto &[span, area] : local_bands)
                    publish_patch(event.region, span.first, span.second, std::move(area), slab.area);
                source = std::move(available);
                if (source.empty()) continue;
            }
            const auto add_layer_blockers = [&](ExPolygons &mask, size_t i) {
                add_area(mask, occupied[i]);
                add_area(mask, unsupported[i - bottom]);
                if (!neighbor_only.empty())
                    add_area(mask, neighbor_only[i]);
                add_area(mask, foreign(event.region)[i]);
            };
            ExPolygons assigned;
            std::vector<std::pair<size_t, ExPolygons>> pieces;
            size_t thin_bottom = slab.top + 1;
            for (size_t b = bottom; b <= slab.top; ++b) {
                cancel();
                const LayerBand band = band_at(plan.grid, b, slab.top);
                if (band.span.height > range.maximum + EPSILON) continue;
                if (band.span.height < range.minimum - EPSILON) { thin_bottom = b; break; }
                ExPolygons blockers;
                for (size_t i = b; i < slab.top; ++i)
                    add_layer_blockers(blockers, i);

                ExPolygons clear = unassigned_wall_area(wall_difference(source, blockers), assigned);
                if (clear.empty()) continue;
                if (!event.first && blockers.empty() && !assigned.empty()) {
                    // The last lower cell releases this part of the anchor.
                    // Its original mask fixes the winding of a folded short-wall edge.
                    std::optional<ExPolygons> released;
                    for (ExPolygon &piece : clear) {
                        if (!piece.holes.empty() || piece.area() != 0.) continue;
                        if (!released) {
                            released.emplace();
                            add_layer_blockers(*released, b - 1);
                        }
                        auto fixed = resolve_released_wall_fold(piece, source, *released, assigned);
                        if (fixed && std::none_of(clear.begin(), clear.end(), [&](const ExPolygon &other) {
                            return &other != &piece && wall_occupancy_conflicts({*fixed}, {other});
                        }))
                            piece = std::move(*fixed);
                    }
                }
                append(assigned, clear);
                pieces.emplace_back(b, std::move(clear));
                if (blockers.empty()) break;
            }
            if (thin_bottom <= slab.top) {
                ExPolygons remaining = unassigned_wall_area(source, assigned);
                if (!remaining.empty()) {
                    const bool floating = thin_bottom > 0 && !printable_model_pieces(
                        diff_ex(remaining, object_slices[thin_bottom - 1]), region.nozzle.diameter).empty();
                    plan.residuals.push_back({event.region, band_at(plan.grid, thin_bottom, slab.top),
                        std::move(remaining), ModelResidualKind::TooThin, floating});
                }
            }
            for (auto &piece : pieces)
                publish_patch(event.region, piece.first, slab.top, std::move(piece.second), slab.area, piece.first > pieces.front().first);
        }
    };
    // Only the first slab reads the top-layer occupancy before this event
    // publishes anything. Sample it early if no preceding event in the batch
    // can reach that layer. Refined rounds can have lazy occupancy and reuse
    // whole events, so they sample on demand. Ownership stays serial.
    constexpr size_t batch_size = 64;
    Clock::duration slab_preparation{};
    if (progress && !events.empty()) progress(round, 0, events.size());
    for (size_t begin = 0; begin < events.size(); begin += batch_size) {
        const size_t end = std::min(begin + batch_size, events.size());
        const auto started_batch = Clock::now();
        std::vector<std::optional<Sample>> samples(end - begin);
        if (previous.events.empty()) {
            size_t next_free = 0;
            for (size_t e = begin; e < end; ++e) {
                const auto &event = events[e];
                if (event.fine) continue; // Already published.
                if (!event.first && event.band.top_layer >= next_free) samples[e - begin].emplace();
                next_free = std::max(next_free, event.band.top_layer + 1);
            }
        }
        tbb::parallel_for(begin, end, [&](size_t e) {
            prepare_slabs(e);
            if (auto &sample = samples[e - begin])
                sample_source(events[e], event_slabs[e].front(), *sample);
        });
        slab_preparation += Clock::now() - started_batch;
        for (size_t e = begin; e < end; ++e) {
            cancel();
            const WallEvent &event = events[e];
            if (event.fine) continue;
            auto &out = outputs[e];
            out.first_patch = patches.size();
            out.first_residual = plan.residuals.size();
            independent = true;
            if (const auto *saved = previous.unchanged(e, events, events_ending, walls_at, seams.trimmed_mm2)) {
                ++reused;
                for (size_t k = saved->first_patch; k < saved->end_patch; ++k) {
                    auto &patch = patches.emplace_back(previous.patches[k]);
                    patch.id = PlanId(patches.size());
                    for (size_t i = patch.band.bottom_layer; i <= patch.band.top_layer; ++i)
                        walls_at[i].push_back(&patch);
                }
                for (size_t k = saved->first_residual; k < saved->end_residual; ++k)
                    plan.residuals.push_back(std::move(previous.residuals[k]));
            } else {
                // Rebuild the union only when another decision reads it. Reuse
                // still publishes every original wall in the same order.
                for (size_t i = event.band.bottom_layer; i <= event.band.top_layer; ++i)
                    for (size_t j = contributors[i].size(); j < walls_at[i].size(); ++j) {
                        cancel();
                        extend_occupancy(occupied[i], contributors[i], walls_at[i][j]->area);
                    }
                auto &sample = samples[e - begin];
                arbitrate_event(e, sample ? &*sample : nullptr);
            }
            out.end_patch = patches.size();
            out.end_residual = plan.residuals.size();
            out.independent = independent;
        }
        if (progress) progress(round, end, events.size());
    }

    const auto coarse_bands_done = Clock::now();
    if (refinements.empty()) {
        previous = {};
        reconcile_wall_islands(plan, patches, seams, cancel);
        plan.replace_wall_patches({std::make_move_iterator(patches.begin()), std::make_move_iterator(patches.end())});
    }
    const auto finished = Clock::now();
    size_t refined_bands = 0;
    for (const auto &region : refinements)
        refined_bands += region.second.size();
    const auto ms = [](Clock::time_point start, Clock::time_point end) {
        return std::chrono::duration<double, std::milli>(end - start).count();
    };
    BOOST_LOG_TRIVIAL(warning) << "[K3 wall arbitration] object=" << plan.evidence.object_id
        << " round=" << round << " events=" << events.size() << " patches=" << patches.size()
        << " explicit_orphans=" << plan.residuals.size() << " refined_bands=" << refined_bands
        << " setup_ms=" << ms(started, setup_done) << " reservations_ms=" << ms(setup_done, reservations_done)
        << " stable_islands_ms=" << ms(reservations_done, stable_islands_done)
        << " fixed_grid_ms=" << ms(stable_islands_done, fixed_grid_done)
        << " coarse_bands_ms=" << ms(fixed_grid_done, coarse_bands_done)
        << " coarse_preparation_ms=" << std::chrono::duration<double, std::milli>(slab_preparation).count()
        << " reconcile_publish_ms=" << ms(coarse_bands_done, finished)
        << " reused_coarse_events=" << reused;
    if (!refinements.empty()) {
        previous.events = std::move(events);
        previous.ending = std::move(events_ending);
        previous.outputs = std::move(outputs);
        previous.patches.swap(patches); // Preserves the addresses in walls_at.
        previous.owners = std::move(walls_at);
        previous.residuals = std::move(plan.residuals);
        previous.trimmed = std::move(seams.trimmed_mm2);
    }
    return std::nullopt;
}

} // namespace

static ValidationResult plan_wall_patches_for_object(ModelWallPlan &plan, const std::function<void()> &cancel,
    const std::vector<ExPolygons> &neighbor_slices, WallSeamRepair &seams, const WallRoundProgress &progress = {})
{
    // Refining a wall band changes reservations, but its source slices and placed neighbors stay fixed.
    const size_t count = plan.grid.print_z.size();
    std::vector<ExPolygons> object_slices(count);
    for (const auto &region : plan.regions)
        for (size_t i = 0; i < count; ++i) {
            cancel();
            add_area(object_slices[i], region.original[i]);
        }
    // Keep raw overlaps between objects visible to the final path audit. Only
    // prevent an upper silhouette from growing down into a neighbor's volume.
    std::vector<ExPolygons> neighbor_only;
    if (!neighbor_slices.empty()) {
        if (neighbor_slices.size() != count)
            return PlanError {PlanErrorCode::InvalidReference, "Neighbor slices do not match the model grid."};
        neighbor_only.resize(count);
        for (size_t i = 0; i < count; ++i) {
            cancel();
            if (!neighbor_slices[i].empty())
                neighbor_only[i] = diff_ex(neighbor_slices[i], object_slices[i]);
        }
    }

    WallRound previous;
    for (size_t round = 1; ; ++round) {
        WallBandRefinements refinements;
        if (auto error = plan_wall_patches_once(plan, cancel, object_slices, neighbor_only, refinements, seams, previous, round, progress)) return error;
        if (refinements.empty()) return std::nullopt;
        // Each retry strictly refines existing candidates. Rebuild physical
        // reservations; retain the coordinated colours and their provenance.
        for (auto &[r, replacements] : refinements) {
            auto &candidates = plan.regions[r].candidates;
            std::vector<LayerBand> refined;
            for (const LayerBand &band : candidates) {
                const auto it = replacements.find(band.bottom_layer);
                if (it == replacements.end())
                    refined.push_back(band);
                else
                    append(refined, std::move(it->second));
            }
            candidates = std::move(refined);
        }
    }
}

ValidationResult plan_wall_patches(ModelWallPlan &plan, const std::function<void()> &cancel,
                                  const std::vector<ExPolygons> &neighbor_slices)
{
    WallSeamRepair seams;
    return plan_wall_patches_for_object(plan, cancel, neighbor_slices, seams);
}

} // namespace ModelPlanning

ModelWallPlanningResult build_model_wall_plan(PrintObject &object, PlanStamp stamp,
                                              const std::function<void()> &throw_if_canceled)
{
    const auto cancel = [&]() {
        if (object.print()->canceled()) throw CanceledException();
        if (throw_if_canceled) throw_if_canceled();
    };
    if (auto error = ModelPlanning::validate_source_request(object, stamp, throw_if_canceled)) return *error;
    const ModelPlanning::PlacedModelSlices placed_slices(*object.print(), cancel);
    ModelWallPlan plan;
    plan.stamp = stamp;
    if (auto failure = ModelPlanning::capture_validated_source(object, plan, cancel)) return *failure;
    if (auto failure = candidates(object, plan, cancel)) return *failure;
    if (auto failure = ModelPlanning::coordinate_materials(plan, cancel)) return *failure;
    ModelPlanning::WallSeamRepair seams{&object};
    if (auto failure = ModelPlanning::plan_wall_patches_for_object(plan, cancel, placed_slices.neighbors(object, plan.grid, cancel), seams)) return *failure;
    if (auto failure = ModelPlanning::settle_initial_wall_geometry(plan, cancel)) return *failure;
    if (plan.residuals.empty()) {
        if (auto failure = ModelPlanning::publish_settled_model_geometry(plan, cancel)) return *failure;
    }
    if (auto failure = ModelPlanning::generate_walls(object, plan, cancel)) return *failure;
    cancel();
    if (auto failure = validate_model_wall_plan_source(object, plan)) return *failure;
    BOOST_LOG_TRIVIAL(info) << "[K3 model walls] object=" << plan.evidence.object_id
        << " regions=" << plan.regions.size() << " patches=" << plan.wall_patches().size()
        << " residual cells=" << plan.residuals.size()
        << " ownership changes=" << plan.dispositions.size();
    return std::move(plan);
}

ModelWallPlanningResult build_model_plan(PrintObject &object, PlanStamp stamp,
                                         const std::function<void()> &throw_if_canceled)
{
    if (auto error = ModelPlanning::validate_source_request(object, stamp, throw_if_canceled)) return *error;
    const ModelPlanning::PlacedModelSlices placed_slices(*object.print(), throw_if_canceled);
    return ModelPlanning::build_model_plan_from_validated_source(object, stamp, throw_if_canceled, placed_slices);
}

ModelWallPlanningResult ModelPlanning::build_model_plan_from_validated_source(PrintObject &object, PlanStamp stamp,
    const std::function<void()> &throw_if_canceled, const PlacedModelSlices &placed_slices)
{
    return build_model_plan_from_validated_source(object, stamp, throw_if_canceled, placed_slices,
        [&](int percent, const std::string &message) { object.print()->set_status(percent, message); });
}

ModelWallPlanningResult ModelPlanning::build_model_plan_from_validated_source(PrintObject &object, PlanStamp stamp,
    const std::function<void()> &throw_if_canceled, const PlacedModelSlices &placed_slices,
    const std::function<void(int, const std::string &)> &report_progress,
    const std::function<void(const ModelWallPlan &)> &walls_ready)
{
    const auto cancel = [&]() {
        if (object.print()->canceled()) throw CanceledException();
        if (throw_if_canceled) throw_if_canceled();
    };
    ModelWallPlan plan;
    plan.stamp = stamp;
    // These stages run before Print::export_gcode publishes its 80% status.
    // Report the real work instead of leaving the old toolpath-optimization label.
    using Clock = std::chrono::steady_clock;
    Clock::time_point last_update{};
    const auto report_count = [&](int percent, const char *format, size_t completed, size_t total, size_t round = 0) {
        if (total == 0) return;
        const auto now = Clock::now();
        if (completed != 0 && completed != total && now - last_update < std::chrono::milliseconds(400)) return;
        last_update = now;
        boost::format text(I18N::translate(format));
        text % completed % total;
        if (round) text % round;
        const auto message = text.str();
        report_progress(percent, message);
        BOOST_LOG_TRIVIAL(info) << "[K3 model progress] object=" << object.id().id << " " << message;
    };
    const auto wall_progress = [&](size_t round, size_t completed, size_t total) {
        report_count(75, L("Planning wall patches (round %3%): %1% / %2%"), completed, total, round);
    };
    const ModelCountProgress fill_progress = [&](const char *format, size_t completed, size_t total) {
        report_count(76, format, completed, total);
    };
    const auto run_stage = [&](const char *name, int percent, const char *message,
                               auto &&operation) -> ValidationResult {
        cancel();
        report_progress(percent, I18N::translate(message));
        const auto started = std::chrono::steady_clock::now();
        BOOST_LOG_TRIVIAL(warning) << "[K3 model stage] object=" << object.id().id
            << " stage=" << name << " state=begin";
        const auto report = [&](const char *state) {
            BOOST_LOG_TRIVIAL(warning) << "[K3 model stage] object=" << object.id().id
                << " stage=" << name << " state=" << state
                << " elapsed_ms=" << std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - started).count()
                << " walls=" << plan.wall_patches().size() << " fills=" << plan.fill_patches.size()
                << " suppressions=" << plan.fill_suppressions.size();
        };
        try {
            auto failure = operation();
            report(failure ? "failed" : "done");
            if (failure) ModelPlanning::write_model_diagnostics(object, plan, name, &*failure);
            return failure;
        } catch (...) {
            report("interrupted");
            throw;
        }
    };
    if (auto failure = run_stage("capture_source", 75, L("Reading wall contours"),
            [&] { return ModelPlanning::capture_validated_source(object, plan, cancel); })) return *failure;
    for (const auto &region : plan.regions)
        if (region.config.ironing_type.value != IroningType::NoIroning &&
            std::any_of(region.original.begin(), region.original.end(), [](const ExPolygons &area) { return !area.empty(); }))
            return PlanError {PlanErrorCode::UnsupportedMode, "Ironing needs its own detached task stage before model export."};
    if (auto failure = run_stage("wall_bands", 75, L("Planning wall bands"),
            [&] { return candidates(object, plan, cancel); })) return *failure;
    if (auto failure = run_stage("material_regions", 75, L("Assigning wall materials"),
            [&] { return ModelPlanning::coordinate_materials(plan, cancel); })) return *failure;
    WallSeamRepair seams{&object};
    if (auto failure = run_stage("wall_patches", 75, L("Planning wall patches"),
            [&] { return ModelPlanning::plan_wall_patches_for_object(plan, cancel, placed_slices.neighbors(object, plan.grid, cancel), seams, wall_progress); })) return *failure;
    if (auto failure = run_stage("wall_recovery", 75, L("Recovering wall patches"),
            [&] { return ModelPlanning::recover_model_residuals(plan, cancel, nullptr, seams); })) return *failure;
    if (auto failure = run_stage("wall_validation", 75, L("Checking wall geometry"),
            [&] { return ModelPlanning::validate_model_geometry(plan, true, cancel); })) return *failure;
    // Final geometry settles before native walls and fine-cell classification.
    if (auto failure = run_stage("publish_geometry", 75, L("Finalizing wall geometry"),
            [&] { return ModelPlanning::publish_settled_model_geometry(plan, cancel); })) return *failure;
    if (auto failure = run_stage("wall_paths", 75, L("Generating wall paths"),
            [&] { return ModelPlanning::generate_walls(object, plan, cancel); })) return *failure;
    // Only actual native paths can prove contact. Surface classification
    // and infill have not yet consumed the current wall plan.
    if (walls_ready) walls_ready(plan);
    try {
        if (auto failure = run_stage("fill_surfaces", 76, L("Classifying infill surfaces"),
                [&] { return ModelPlanning::classify_model_surfaces(object, plan, cancel); })) return *failure;
        ModelPlanning::FillPlanner planner(object, plan, cancel);
        if (auto failure = run_stage("fill_bands", 76, L("Planning infill bands"),
                [&] { return planner.run({}, fill_progress); })) return *failure;
        if (auto failure = run_stage("fill_validation", 76, L("Checking infill geometry"),
                [&] { return ModelPlanning::validate_model_fill_plan(plan, cancel, &object, fill_progress); })) return *failure;
        const auto generate_paths = [&]() -> ValidationResult {
            ModelPlanning::SparseFillFloors floors;
            auto missing = ModelPlanning::generate_infill(object, plan, cancel, &floors);
            if (!missing || floors.empty()) return missing;
            for (const auto &[region, layers] : floors)
                for (size_t layer : layers)
                    BOOST_LOG_TRIVIAL(info) << "[K3 sparse fill floor] object=" << object.id().id
                        << " region=" << region << " layer=" << layer << " z=" << plan.grid.print_z[layer];
            if (auto error = planner.run(floors)) return error;
            if (auto error = ModelPlanning::validate_model_fill_plan(plan, cancel, &object)) return error;
            return ModelPlanning::generate_infill(object, plan, cancel);
        };
        if (auto failure = run_stage("fill_paths", 77, L("Generating infill toolpath"), generate_paths)) return *failure;
    } catch (const FlowError &error) {
        return PlanError {PlanErrorCode::InvalidHeight, std::string("Model surface/bridge Flow: ") + error.what()};
    } catch (const InvalidArgument &error) {
        return PlanError {PlanErrorCode::InvalidBand, std::string("Model fill geometry: ") + error.what()};
    }
    cancel();
    if (auto failure = run_stage("model_source_validation", 77, L("Generating infill toolpath"),
            [&] { return validate_model_wall_plan_source(object, plan); })) return *failure;
    BOOST_LOG_TRIVIAL(info) << "[K3 model paths] object=" << plan.evidence.object_id
        << " walls=" << plan.wall_patches().size() << " fills=" << plan.fill_patches.size()
        << " model recoveries=" << plan.recoveries.size()
        << " fill recoveries=" << plan.fill_recoveries.size()
        << " fill suppressions=" << plan.fill_suppressions.size();
    return std::move(plan);
}

}} // namespace Slic3r::MultiDiameter
