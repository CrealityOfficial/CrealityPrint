#include "MultiDiameterFillSurfaceCache.hpp"

#include "BridgeDetector.hpp"
#include "ClipperUtils.hpp"
#include "Geometry.hpp"
#include "Geometry/ConvexHull.hpp"
#include "Exception.hpp"
#include "Layer.hpp"
#include "Print.hpp"
#include "SupportMergePlan.hpp"

#include <algorithm>
#include <boost/log/trivial.hpp>
#include <array>
#include <cmath>
#include <limits>
#include <memory>
#include <map>
#include <set>
#include <tuple>
#include <utility>
#include <tbb/parallel_for.h>

namespace Slic3r {

// This constructor deliberately bypasses set_instances(), whose normal path
// invalidates live Print steps. The scratch owns its regions and layers; only
// immutable machine/model data and the normal print cancellation source remain
// shared. Empty configuration slots need not be instantiated by native stages.
PrintObject::PrintObject(const PrintObject &source, DetachedSurfaceTag,
                         const std::vector<size_t> &source_regions)
    : PrintObjectBaseWithState(source.m_print, const_cast<ModelObject *>(source.model_object()))
    , m_size(source.m_size)
    , m_max_z(source.m_max_z)
    , m_config(source.m_config)
    , m_trafo(source.m_trafo)
    , m_instances(source.m_instances)
    , m_center_offset(source.m_center_offset)
    , m_slicing_params(source.m_slicing_params)
    , m_detached_model_geometry(true)
    , m_id(source.m_id)
{
    is_belt = source.is_belt;
    auto regions = std::make_unique<PrintObjectRegions>();
    regions->all_regions.reserve(source_regions.size());
    for (size_t index : source_regions) {
        const PrintRegion &region = source.printing_region(index);
        regions->all_regions.emplace_back(std::make_unique<PrintRegion>(
            region.config(), region.config_hash(), int(regions->all_regions.size())));
    }
    regions->ref_cnt_inc();
    m_shared_regions = regions.release();
    for (PrintInstance &instance : m_instances)
        instance.print_object = this;
}

namespace MultiDiameter::ModelPlanning {
namespace {

void check_cancel(const std::function<void()> &cancel)
{
    if (cancel)
        cancel();
}

void add_area(ExPolygons &destination, const ExPolygons &area)
{
    if (!area.empty())
        destination = destination.empty() ? area : union_ex(destination, area);
}

ExPolygons fill_area(const SurfaceCollection &surfaces)
{
    Polygons polygons;
    for (const Surface &surface : surfaces.surfaces)
        if (surface.surface_type != stInternalVoid)
            polygons_append(polygons, to_polygons(surface.expolygon));
    return union_ex(polygons);
}

// Support an upper wall only at the floor where its native extrusion starts.
// Using every fine slice of a thick wall would request shells inside the wall itself.
void add_interlocking_wall_shells(PrintObject &scratch, const PrintObject &source, const ModelWallPlan &plan,
                                  const std::function<void()> &cancel)
{
    std::vector<std::vector<size_t>> patches_by_floor(scratch.layers().size());
    for (size_t i = 0; i < plan.wall_patches().size(); ++i) {
        const size_t bottom = plan.wall_patches()[i].band.bottom_layer;
        if (bottom > 0 && !plan.walls[i].perimeters.empty())
            patches_by_floor[bottom - 1].push_back(i);
    }

    for (size_t floor = 0; floor < patches_by_floor.size(); ++floor) {
        if (patches_by_floor[floor].empty())
            continue;
        std::map<coord_t, Polygons> walls_by_margin;
        for (size_t i : patches_by_floor[floor]) {
            check_cancel(cancel);
            const ModelWallPatch &patch = plan.wall_patches()[i];
            const PrintRegion &region = source.printing_region(plan.regions[patch.region].source.region_id);
            const Flow flow = region.flow(source, frExternalPerimeter, patch.band.span.height, patch.bed_contact,
                                          plan.outer_wall_width[patch.band.top_layer]);
            const coord_t margin = (flow.scaled_width() + flow.scaled_spacing()) / 2;
            append_deposited_footprint(plan.walls[i].perimeters, walls_by_margin[margin]);
        }
        Layer &lower = *scratch.get_layer(int(floor));
        std::vector<Polygons> shells(lower.region_count());
        for (const auto &[margin, paths] : walls_by_margin) {
            check_cancel(cancel);
            const ExPolygons wall_area = offset_ex(union_ex(paths), float(margin));
            for (size_t i = 0; i < shells.size(); ++i) {
                check_cancel(cancel);
                const LayerRegion &region = *lower.get_region(int(i));
                if (region.fill_expolygons.empty())
                    continue;
                const ExPolygons candidates = intersection_ex(wall_area, region.fill_expolygons);
                for (const ExPolygon &candidate : candidates) {
                    // Bambu's interlocking shell filter: at least 1 mm2, with 10% of the
                    // island surviving erosion by half the requested minimum width.
                    const double candidate_area = candidate.area();
                    if (candidate_area >= scale_(scale_(1.)) &&
                        area(offset_ex(candidate, -1.5f * float(margin))) >= 0.1 * candidate_area)
                        polygons_append(shells[i], to_polygons(candidate));
                }
            }
        }
        for (size_t i = 0; i < shells.size(); ++i) {
            check_cancel(cancel);
            if (shells[i].empty())
                continue;
            const ExPolygons required = union_ex(shells[i]);
            LayerRegion &region = *lower.get_region(int(i));
            SurfaceCollection classified;
            for (Surface &surface : region.fill_surfaces.surfaces) {
                if (surface.surface_type == stInternal) {
                    const ExPolygons original{surface.expolygon};
                    ExPolygons solid = intersection_ex(original, required);
                    if (!solid.empty()) {
                        classified.append(diff_ex(original, required), surface);
                        surface.surface_type = stInternalSolid;
                        classified.append(std::move(solid), surface);
                        continue;
                    }
                }
                classified.surfaces.push_back(std::move(surface));
            }
            region.fill_surfaces = std::move(classified);
        }
    }
}

double bottom_z(const LayerGrid &grid, size_t layer)
{
    return layer == 0 ? grid.bottom_z : grid.print_z[layer - 1];
}

// Preserve the accepted faces as a non-zero winding clip, as native
// group_fills does. Repeatedly unioning rounded cuts can close holes in a
// later mask even though no earlier face owns the material inside them.
void append_clipped(SurfaceCollection &output, const Surface &source,
                    ExPolygons clipped, ExPolygons &claims, const LayerBand &band)
{
    if (clipped.empty()) return;
    // Surface classification must preserve every unclaimed piece. Tolerant
    // comparisons are not a substitute for an explicit exclusion record.
    if (!claims.empty())
        clipped = diff_ex(clipped, claims);
    if (clipped.empty())
        return;
    Surface surface = source;
    surface.thickness = band.span.height;
    surface.thickness_layers = static_cast<unsigned short>(band.top_layer - band.bottom_layer + 1);
    if (!surface.is_bridge())
        surface.bridge_angle = -1.;
    output.append(clipped, surface);
    append(claims, std::move(clipped));
}

// Each native call below owns only one Flow. Resolve the boundaries between
// ALL roles here first, just as native group_fills() does before path generation.
// Keep semantic priority from classification: bed bottom, visible top, bridges,
// remaining solid, then sparse. Bridge angles retain descending native priority.
SurfaceCollection finalize_band_surfaces(SurfaceCollection candidates, const ModelFillBand &domain,
                                         const PrintObject &object, const PrintRegion &config_region,
                                         const std::function<void()> &cancel)
{
    const auto priority = [](const Surface &surface) {
        if (surface.surface_type == stBottom) return 0;
        if (surface.is_top()) return 1;
        if (surface.is_bridge()) return 2;
        return surface.is_solid() ? 3 : 4;
    };
    std::map<std::tuple<int, double, SurfaceType>, SurfaceCollection> groups;
    for (Surface &surface : candidates.surfaces) {
        check_cancel(cancel);
        if (!std::isfinite(surface.bridge_angle) || !std::isfinite(surface.thickness) ||
            std::abs(surface.thickness - domain.band.span.height) > EPSILON ||
            surface.thickness_layers != domain.band.top_layer - domain.band.bottom_layer + 1)
            throw InvalidArgument("Final fill partition has an invalid bridge angle or band thickness.");
        groups[{priority(surface), -surface.bridge_angle, surface.surface_type}].surfaces.push_back(std::move(surface));
    }
    SurfaceCollection result;
    ExPolygons claimed;
    std::vector<size_t> consumed_bridges;
    for (auto &entry : groups) {
        check_cancel(cancel);
        const Surface prototype = entry.second.surfaces.front();
        ExPolygons raw;
        for (Surface &surface : entry.second.surfaces)
            raw.push_back(std::move(surface.expolygon));
        // Reserve the source solid demand directly. Repeated clipping can leave
        // a sub-grid island in (available - claimed) that lies inside that demand.
        if (!prototype.is_solid() && !domain.solid_required.empty())
            raw = sparse_fill_outside_solid(raw, domain.solid_required);
        if (raw.empty()) continue;
        ExPolygons partition;
        if (!claimed.empty())
            partition = diff_ex(raw, claimed, ApplySafetyOffset::Yes);
        else if (raw.size() > 1)
            // Native union uses a safety expansion. Bound it to this material's
            // settled domain; it must not claim a neighboring material's area.
            partition = intersection_ex(union_safety_offset_ex(raw), domain.area);
        else
            partition = raw;
        if (prototype.surface_type == stInternalSolid) {
            // A bridge group's safety union can extend beyond the raw contours
            // in claimed. Solid infill must respect the bridge actually published.
            ExPolygons bridges;
            for (const Surface &published : result.surfaces)
                if (published.surface_type == stInternalBridge)
                    bridges.push_back(published.expolygon);
            const auto trim_published_bridges = [&](ExPolygons &pieces) {
                if (bridges.empty()) return;
                ExPolygons solid;
                for (ExPolygon &piece : pieces) {
                    check_cancel(cancel);
                    ExPolygons island;
                    island.emplace_back(std::move(piece));
                    if (geometry_has_overlap(island, bridges))
                        island = diff_ex(island, bridges, ApplySafetyOffset::Yes);
                    append(solid, std::move(island));
                }
                pieces = std::move(solid);
            };
            trim_published_bridges(partition);
            // Only repair a missing solid. The native clearance of a consumed
            // bridge can otherwise be taken twice from its solid neighbor.
            if (!consumed_bridges.empty() && !solid_fill_is_covered(domain.solid_required, result, partition)) {
                ExPolygons prior;
                for (size_t i = 0; i < claimed.size(); ++i)
                    if (!std::binary_search(consumed_bridges.begin(), consumed_bridges.end(), i))
                        prior.push_back(claimed[i]);
                partition = diff_ex(raw, prior, ApplySafetyOffset::Yes);
                trim_published_bridges(partition);
            }
        }
        // A safety difference can fold an internal-solid edge back across itself.
        // The signed area of that ring does not describe its material demand.
        if (prototype.surface_type == stInternalSolid && !valid_footprint(partition)) {
            ExPolygons kept;
            for (const ExPolygon &piece : partition)
                if (piece.is_valid() && piece.area() > 0.) kept.push_back(piece);

            bool resolved = true;
            for (const ExPolygon &piece : partition) {
                if (piece.is_valid() && piece.area() > 0.) continue;
                check_cancel(cancel);
                const ExPolygon hull(Geometry::convex_hull(to_points(piece)));
                // All possible lobes lie in the hull. Drop an invalid ring only
                // if other solid surfaces already cover it at native precision.
                if (hull.area() > 0. && solid_fill_is_covered({hull}, result, kept)) continue;
                auto positive = recover_wall_winding(piece, domain.solid_required);
                if (positive && geometry_is_covered(*positive, domain.area))
                    append(kept, std::move(*positive));
                else {
                    resolved = false;
                    break;
                }
            }
            if (resolved) partition = std::move(kept);
        }
        // Preserve native claims for every following bridge and sparse group.
        // Only a wholly consumed bridge island can cost the solid a second clearance.
        if (prototype.is_bridge() && !claimed.empty() && (raw.size() > 1 || partition.empty())) {
            for (size_t i = 0; i < raw.size(); ++i) {
                const BoundingBox bounds = get_extents(raw[i]);
                const ExPolygons source{raw[i]};
                const bool survives = std::any_of(partition.begin(), partition.end(), [&](const ExPolygon &published) {
                    if (!bounds.overlap(get_extents(published))) return false;
                    const ExPolygons footprint{published};
                    return !intersection_ex(source, footprint).empty() || fill_domains_share_interior(source, footprint);
                });
                if (!survives) consumed_bridges.push_back(claimed.size() + i);
            }
        }
        if (prototype.surface_type == stInternal && domain.includes_sparse && domain.includes_solid &&
            !domain.recovery_index && !domain.solid_required.empty() && !claimed.empty() && !partition.empty()) {
            const auto &band = domain.band;
            const bool bed = band.bottom_layer == 0 && std::abs(band.span.bottom_z) <= EPSILON;
            const double width = config_region.flow(object, frInfill, band.span.height, bed).scaled_width();
            remove_sparse_clip_artifacts(partition, raw, domain, result, width, cancel);
        }
        append(claimed, raw);
        result.append(std::move(partition), prototype);
    }
    return result;
}

} // namespace

// Difference against the accumulated raw masks may create an island that
// was never part of the sparse source. Recheck only that island against
// both the required solid and a solid actually published in this band.
void remove_sparse_clip_artifacts(ExPolygons &pieces, const ExPolygons &source,
                                  const ModelFillBand &domain, const SurfaceCollection &published,
                                  double width, const std::function<void()> &cancel)
{
    if (!std::isfinite(width) || width <= 0.) return;
    double removed = 0.;
    const auto duplicate = [&](const ExPolygon &part) {
        check_cancel(cancel);
        const double area = part.area();
        if (!part.holes.empty() || !(area > 0.) || removed + area > sub_bead_area_budget(width))
            return false;
        const auto box = get_extents(part);
        if (box.size().cast<double>().squaredNorm() >= width * width) return false;
        const ExPolygons piece{part};
        if (!valid_footprint(piece) || !offset_ex(piece, -float(model_geometry_tolerance)).empty() ||
            !geometry_is_covered(piece, domain.area) || geometry_is_covered(piece, source) ||
            !intersection_ex(piece, source).empty())
            return false;
        const auto already_solid = [&](const ExPolygons &mask) {
            return geometry_has_overlap(piece, mask) && fill_domains_share_interior(piece, mask) &&
                   sparse_fill_outside_solid(piece, mask).empty() && !geometry_has_overlap(source, mask);
        };
        if (!already_solid(domain.solid_required)) return false;
        for (const Surface &owner : published.surfaces) {
            check_cancel(cancel);
            if (owner.is_solid() && box.overlap(get_extents(owner.expolygon)) &&
                already_solid(ExPolygons{owner.expolygon})) {
                removed += area;
                return true;
            }
        }
        return false;
    };
    pieces.erase(std::remove_if(pieces.begin(), pieces.end(), duplicate), pieces.end());
}

// Friendship is restricted to this context rather than exposing native private
// stages or permitting callers to temporarily swap a live object's layer vector.
class SurfaceWorkspace {
public:
    SurfaceWorkspace(const PrintObject &source, const std::vector<size_t> &regions)
        : m_object(new PrintObject(source, PrintObject::DetachedSurfaceTag{}, regions))
    {}
    ~SurfaceWorkspace() { delete m_object; }
    SurfaceWorkspace(const SurfaceWorkspace &) = delete;
    SurfaceWorkspace &operator=(const SurfaceWorkspace &) = delete;

    PrintObject &object() { return *m_object; }

    ModelFillTrees take_fill_trees()
    {
        auto &trees = m_object->m_adaptive_fill_octrees;
        return {std::move(trees.first), std::move(trees.second), std::move(m_object->m_lightning_generator)};
    }

    void classify(const PrintObject &source, const ModelWallPlan &plan, const std::function<void()> &cancel)
    {
        check_cancel(cancel);
        m_object->detect_surfaces_type();
        check_cancel(cancel);
        // This is the same native preparation between surface detection and
        // shell discovery, including the cross-region small-area decision.
        for (Layer *layer : m_object->layers()) {
            check_cancel(cancel);
            for (LayerRegion *region : layer->regions())
                region->prepare_fill_surfaces();
            ExPolygons sparse_components;
            if (layer->regions().size() > 1) {
                Polygons internal;
                for (const LayerRegion *region : layer->regions()) {
                    const double density = region->region().config().sparse_infill_density.value;
                    if (density > 0. && std::abs(density - 100.) >= EPSILON)
                        polygons_append(internal, to_polygons(region->fill_surfaces.filter_by_type(stInternal)));
                }
                sparse_components = closing_ex(internal, float(SCALED_EPSILON));
            }
            for (LayerRegion *region : layer->regions()) {
                check_cancel(cancel);
                region->classify_internal_fill_surfaces(sparse_components);
            }
        }
        m_object->discover_vertical_shells();
        check_cancel(cancel);
        m_object->discover_horizontal_shells();
        check_cancel(cancel);
        m_object->process_external_surfaces();
        check_cancel(cancel);
        if (plan.evidence.interlocking_wall_shells)
            add_interlocking_wall_shells(*m_object, source, plan, cancel);
        m_object->clip_fill_surfaces();
        check_cancel(cancel);
        m_object->bridge_over_infill();
        check_cancel(cancel);
        // No prepare_infill(), combine_infill(), step-state publication, or
        // legacy multi-diameter merging is allowed in this detached workspace.
    }

private:
    PrintObject *m_object;
};

ValidationResult classify_model_surfaces(const PrintObject &object, ModelWallPlan &plan,
                                         const std::function<void()> &cancel)
{
    check_cancel(cancel);
    if (auto failure = validate_model_wall_plan_source(object, plan))
        return failure;
    if (auto failure = validate_layer_grid(plan.grid))
        return failure;
    const size_t layer_count = plan.grid.print_z.size();
    if (plan.walls.size() != plan.wall_patches().size() || plan.slice_z.size() != layer_count ||
        plan.outer_wall_width.size() != layer_count || layer_count > size_t(std::numeric_limits<int>::max()))
        return PlanError{PlanErrorCode::InvalidReference, "Surface classification requires regenerated walls and a complete fine grid."};
    if (auto failure = validate_settled_model_geometry(plan)) return failure;
    const auto &settled = settled_model_geometry(plan);

    std::vector<std::vector<ModelFineSurfaces>> fine(plan.regions.size(), std::vector<ModelFineSurfaces>(layer_count));
    std::vector<size_t> live_regions;
    std::vector<size_t> source_regions;
    for (size_t region = 0; region < plan.regions.size(); ++region) {
        check_cancel(cancel);
        const ModelRegionGeometry &geometry = plan.regions[region];
        if (geometry.effective.size() != layer_count || geometry.source.region_id >= object.num_printing_regions())
            return PlanError{PlanErrorCode::InvalidReference, "Surface classification has an invalid effective region."};
        if (std::any_of(settled[region].begin(), settled[region].end(),
                        [](const ExPolygons &area) { return !area.empty(); })) {
            live_regions.push_back(region);
            source_regions.push_back(geometry.source.region_id);
        }
    }
    if (live_regions.empty()) {
        check_cancel(cancel);
        plan.fine_surfaces = std::move(fine);
        plan.fill_trees = {};
        return std::nullopt;
    }

    // Repeat the actual wall-derived available fill footprint through its band.
    // Native classification therefore sees all fine layers, including internal
    // shell/bridge demand which would disappear if only the band top survived.
    for (size_t index = 0; index < plan.wall_patches().size(); ++index) {
        check_cancel(cancel);
        const ModelWallPatch &patch = plan.wall_patches()[index];
        const ModelWallOutput &wall = plan.walls[index];
        if (patch.region >= fine.size() || patch.band.bottom_layer > patch.band.top_layer ||
            patch.band.top_layer >= layer_count || wall.patch_id != patch.id)
            return PlanError{PlanErrorCode::InvalidReference, "Surface classification found a stale wall patch binding."};
        const ExPolygons available = intersection_ex(fill_area(wall.fill_surfaces), patch.area);
        const ExPolygons no_overlap = intersection_ex(wall.fill_no_overlap, patch.area);
        for (size_t layer = patch.band.bottom_layer; layer <= patch.band.top_layer; ++layer) {
            check_cancel(cancel);
            fine[patch.region][layer].surfaces.append(available, stInternal);
            add_area(fine[patch.region][layer].no_overlap, no_overlap);
        }
    }

    SurfaceWorkspace workspace(object, source_regions);
    PrintObject &scratch = workspace.object();
    for (size_t layer = 0; layer < layer_count; ++layer) {
        check_cancel(cancel);
        Layer *current = scratch.add_layer(int(layer), plan.grid.print_z[layer] - bottom_z(plan.grid, layer),
                                           plan.grid.print_z[layer], plan.slice_z[layer], plan.outer_wall_width[layer]);
        if (layer > 0) {
            current->lower_layer = scratch.get_layer(int(layer - 1));
            current->lower_layer->upper_layer = current;
        }
        for (size_t local = 0; local < live_regions.size(); ++local) {
            const size_t region = live_regions[local];
            LayerRegion *target = current->add_region(&scratch.printing_region(local));
            target->slices.set(settled[region][layer], stInternal);
            target->raw_slices = settled[region][layer];
            target->fill_expolygons = union_ex(fill_area(fine[region][layer].surfaces));
            target->fill_surfaces.set(target->fill_expolygons, stInternal);
            target->fill_no_overlap_expolygons = fine[region][layer].no_overlap;
        }
        current->make_slices();
    }
    workspace.classify(object, plan, cancel);

    for (size_t local = 0; local < live_regions.size(); ++local) {
        const size_t region = live_regions[local];
        for (size_t layer = 0; layer < layer_count; ++layer) {
            check_cancel(cancel);
            const LayerRegion &classified = *scratch.get_layer(int(layer))->get_region(int(local));
            const ExPolygons available = fill_area(fine[region][layer].surfaces);
            SurfaceCollection clipped;
            for (const Surface &surface : classified.fill_surfaces.surfaces)
                clipped.append(intersection_ex(ExPolygons{surface.expolygon}, available), surface);
            fine[region][layer].surfaces = std::move(clipped);
            fine[region][layer].no_overlap = intersection_ex(fine[region][layer].no_overlap, available);
        }
    }
    check_cancel(cancel);
    // Keep the same object-space trees used for bridge anchors before the
    // per-nozzle bands are merged. Reclassification replaces the entire set.
    plan.fill_trees = workspace.take_fill_trees();
    plan.fine_surfaces = std::move(fine);
    return std::nullopt;
}

FillSurfaceCache::FillSurfaceCache(const ModelWallPlan &plan, const std::function<void()> &cancel)
    : m_plan(plan), m_covering_walls(plan.grid.print_z.size() + 1), m_wall_footprints(plan.walls.size())
{
    for (size_t i = 0; i < plan.wall_patches().size(); ++i) {
        check_cancel(cancel);
        const LayerBand &band = plan.wall_patches()[i].band;
        for (size_t layer = band.bottom_layer; layer <= band.top_layer && layer < m_covering_walls.size(); ++layer)
            m_covering_walls[layer].push_back(i);
        m_wall_tops.emplace(band.span.top_z, i);
    }
    for (size_t i = 0; i < plan.fill_bands.size(); ++i) {
        check_cancel(cancel);
        const ModelFillBand &domain = plan.fill_bands[i];
        m_fill_tops.emplace(domain.band.span.top_z, i);
        if (domain.includes_solid) {
            m_last_upper_domain[domain.band.top_layer + 1] = domain.id;
            m_last_floor_domain[domain.band.span.bottom_z] = domain.id;
        }
    }
}

const ExPolygons &FillSurfaceCache::upper_walls(size_t layer, const std::function<void()> &cancel)
{
    auto &entry = lookup(m_above, layer);
    std::call_once(entry.ready, [&] {
        ExPolygons above;
        for (size_t i : m_covering_walls.at(layer)) {
            check_cancel(cancel);
            add_area(above, m_plan.wall_patches()[i].area);
        }
        entry.polygons = std::move(above);
    });
    return entry.polygons;
}

const FillSurfaceCache::Footprint &FillSurfaceCache::wall_footprint(size_t index)
{
    auto &footprint = m_wall_footprints.at(index);
    std::call_once(footprint.ready, [&] {
        Polygons paths;
        append_deposited_footprint(m_plan.walls[index].perimeters, paths);
        append_deposited_footprint(m_plan.walls[index].thin_fills, paths);
        footprint.polygons = union_ex(paths);
        if (!footprint.polygons.empty()) footprint.bounds = get_extents(footprint.polygons);
    });
    return footprint;
}

FillSurfaceCache::Support &FillSurfaceCache::support_at(double z, const std::function<void()> &cancel)
{
    std::call_once(m_checked_walls, [&] {
        if (m_plan.walls.size() != m_plan.wall_patches().size())
            throw InvalidArgument("Final fill support requires the current wall outputs.");
        for (size_t i = 0; i < m_plan.walls.size(); ++i) {
            check_cancel(cancel);
            const auto &patch = m_plan.wall_patches()[i];
            if (m_plan.walls[i].patch_id != patch.id || patch.region >= m_plan.regions.size())
                throw InvalidArgument("Final fill support found a stale wall output.");
        }
    });
    // Heights within EPSILON were one support level in the original scan.
    // Sort the matches by source index to preserve integer clipping order.
    const auto ending_here = [z](const std::multimap<double, size_t> &tops) {
        std::vector<size_t> indices;
        for (auto it = tops.lower_bound(z - EPSILON); it != tops.end() && it->first <= z + EPSILON; ++it)
            if (std::abs(it->first - z) <= EPSILON) indices.push_back(it->second);
        std::sort(indices.begin(), indices.end());
        return indices;
    };
    Support &support = lookup(m_support, z);
    std::call_once(support.ready, [&] {
        ExPolygons floor;
        support.walls = ending_here(m_wall_tops);
        for (size_t i : support.walls) {
            check_cancel(cancel);
            add_area(floor, wall_footprint(i).polygons);
        }
        ExPolygons anchors = floor;
        for (size_t i : ending_here(m_fill_tops)) {
            check_cancel(cancel);
            add_area(floor, m_plan.fill_bands[i].area);
            add_area(anchors, m_plan.fill_bands[i].solid_required);
        }
        support.floor = std::move(floor);
        support.anchors = std::move(anchors);
    });
    return support;
}

const ExPolygons &FillSurfaceCache::material_walls(Support &support, unsigned filament, const std::function<void()> &cancel)
{
    auto &entry = lookup(support.material_walls, filament);
    std::call_once(entry.ready, [&] {
        ExPolygons area;
        for (size_t i : support.walls) {
            check_cancel(cancel);
            if (m_plan.regions[m_plan.wall_patches()[i].region].nozzle.filament_id == filament)
                add_area(area, wall_footprint(i).polygons);
        }
        entry.polygons = std::move(area);
    });
    return entry.polygons;
}

void FillSurfaceCache::finish_domain(const ModelFillBand &domain)
{
    if (!domain.includes_solid) return;
    const size_t above = domain.band.top_layer + 1;
    if (m_last_upper_domain.at(above) == domain.id) m_above.erase(above);
    const double z = domain.band.span.bottom_z;
    if (m_last_floor_domain.at(z) == domain.id) m_support.erase(z);
}

SurfaceCollection collect_band_surfaces(const PrintObject &object, const ModelWallPlan &plan,
                                       const ModelFillBand &domain, const std::function<void()> &cancel)
{
    FillSurfaceCache cache(plan, cancel);
    return collect_band_surfaces(object, plan, domain, cancel, cache);
}

SurfaceCollection collect_band_surfaces(const PrintObject &object, const ModelWallPlan &plan,
                                       const ModelFillBand &domain, const std::function<void()> &cancel,
                                       FillSurfaceCache &cache)
{
    const auto check_canceled = [&object, &cancel]() {
        check_cancel(cancel);
        if (object.print()->canceled()) throw CanceledException();
    };
    check_canceled();
    const size_t region = domain.region;
    const LayerBand &band = domain.band;
    if (region >= plan.regions.size() || region >= plan.fine_surfaces.size() ||
        band.bottom_layer > band.top_layer || band.top_layer >= plan.grid.print_z.size() ||
        plan.fine_surfaces[region].size() != plan.grid.print_z.size() ||
        band.top_layer - band.bottom_layer >= std::numeric_limits<unsigned short>::max() ||
        (!domain.includes_sparse && !domain.includes_solid))
        throw InvalidArgument("Invalid settled fill domain " + std::to_string(domain.id) +
                              " for region " + std::to_string(region) + ".");

    // Geometry has already settled against the final walls. Fine surfaces are
    // classification evidence, not independent owners allowed to cut it again.
    const ExPolygons &available = domain.area;
    if (domain.includes_sparse && domain.solid_required.empty()) {
        // A mixed band can also have no solid demand after partitioning.
        // Its settled islands are entirely sparse. Intersecting them with
        // themselves can erase a thin tip or even a whole recovery island.
        Surface sparse(stInternal);
        sparse.thickness = band.span.height;
        sparse.thickness_layers = static_cast<unsigned short>(band.top_layer - band.bottom_layer + 1);
        SurfaceCollection result;
        result.append(available, sparse);
        return result;
    }
    const PrintRegion &config_region = object.printing_region(plan.regions[region].source.region_id);
    ExPolygons object_bottom, top_area;
    if (domain.includes_solid) {
        if (band.bottom_layer == 0 && std::abs(plan.grid.bottom_z) <= EPSILON)
            for (const Surface &surface : plan.fine_surfaces[region][0].surfaces.surfaces)
                if (surface.surface_type == stBottom)
                    add_area(object_bottom, ExPolygons{surface.expolygon});
        for (const Surface &surface : plan.fine_surfaces[region][band.top_layer].surfaces.surfaces)
            if (surface.surface_type == stTop) add_area(top_area, ExPolygons{surface.expolygon});
        if (config_region.config().top_shell_layers.value > 0) {
            const ExPolygons &above = cache.upper_walls(band.top_layer + 1, check_canceled);
            ExPolygons exposed = diff_ex(domain.solid_required, above, ApplySafetyOffset::Yes);
            if (!exposed.empty()) {
                const float margin = float(config_region.flow(object, frTopSolidInfill,
                                                              band.span.height, false).scaled_width()) / 10.f;
                add_area(top_area, opening_ex(exposed, margin));
            }
        }
        object_bottom = intersection_ex(object_bottom, domain.solid_required);
        top_area = diff_ex(intersection_ex(top_area, domain.solid_required), object_bottom);
    }

    SurfaceCollection result;
    ExPolygons claims;
    // A single band can hold hundreds of islands. The intersections are
    // independent, but subtracting prior claims must follow source order.
    // Removing a distant ring from an overlapping mask can change Clipper's
    // integer intersections, including the order of ties on a scanline.
    const auto append_typed = [&](const ExPolygons &areas, SurfaceType type) {
        std::array<ExPolygons, 16> clipped;
        const Surface prototype(type);
        for (size_t begin = 0; begin < areas.size(); begin += clipped.size()) {
            const size_t end = std::min(begin + clipped.size(), areas.size());
            const auto clip = [&](size_t i) {
                check_canceled();
                clipped[i - begin] = intersection_ex(ExPolygons{areas[i]}, available);
            };
            if (end - begin < 4) {
                for (size_t i = begin; i < end; ++i) clip(i);
            } else {
                tbb::parallel_for(begin, end, clip);
            }
            for (size_t i = begin; i < end; ++i) {
                check_canceled();
                append_clipped(result, prototype, std::move(clipped[i - begin]), claims, band);
            }
        }
    };
    // One deposited slab represents all its fine layers: bed contact wins on
    // the first slab, and a visible top replaces a swallowed internal bridge.
    append_typed(object_bottom, stBottom);
    append_typed(top_area, stTop);
    if (domain.includes_solid) {
        std::vector<BoundingBox> solid_bounds;
        solid_bounds.reserve(domain.solid_required.size());
        for (const auto &area : domain.solid_required)
            solid_bounds.push_back(get_extents(area));
        for (size_t layer = band.bottom_layer; layer <= band.top_layer; ++layer)
            for (const Surface &surface : plan.fine_surfaces[region][layer].surfaces.surfaces) {
                check_canceled();
                if (!surface.is_bridge()) continue;
                const BoundingBox box = get_extents(surface.expolygon);
                if (std::none_of(solid_bounds.begin(), solid_bounds.end(),
                                 [&](const BoundingBox &solid) { return box.overlap(solid); })) continue;
                append_clipped(result, surface, intersection_ex(ExPolygons{surface.expolygon}, domain.solid_required),
                               claims, band);
            }
        // The planner already clipped these islands to the band. Repeating
        // the integer intersection can shorten a slanted tip. Only subtract
        // earlier claims (bed, top and bridges) in the original island order.
        const Surface solid(stInternalSolid);
        for (const ExPolygon &island : domain.solid_required) {
            check_canceled();
            append_clipped(result, solid, ExPolygons{island}, claims, band);
        }
    }
    // This complement is already clipped to the band and excludes every
    // higher priority face. Do not intersect and subtract the same masks again.
    Surface remainder(domain.includes_sparse ? stInternal : stInternalSolid);
    remainder.thickness = band.span.height;
    remainder.thickness_layers = static_cast<unsigned short>(band.top_layer - band.bottom_layer + 1);
    result.append(diff_ex(available, claims), remainder);

    // A future wall slab is not a floor. Re-evaluate newly exposed solid pieces
    // against final domains ending at this bottom, independent of visitation
    // order. Sparse domains prove a floor, while only solid domains anchor it.
    if (domain.includes_solid && band.span.bottom_z > EPSILON) {
        auto &support = cache.support_at(band.span.bottom_z, check_canceled);
        const bool has_bottom_bridge = std::any_of(result.surfaces.begin(), result.surfaces.end(),
            [](const Surface &surface) { return surface.surface_type == stBottomBridge; });
        const ExPolygons empty;
        const ExPolygons &same_material_wall_support = has_bottom_bridge ?
            cache.material_walls(support, domain.nozzle.filament_id, check_canceled) : empty;
        ExPolygons unsupported = diff_ex(domain.solid_required, support.floor, ApplySafetyOffset::Yes);
        // A bottom bridge seen on the fine grid may have a solid bed at the
        // deposited slab's floor. Partial spans and material interfaces keep
        // their native bridge flow and angle.
        for (Surface &surface : result.surfaces) {
            check_canceled();
            if (surface.surface_type == stBottomBridge && !same_material_wall_support.empty() &&
                diff_ex(ExPolygons{surface.expolygon}, same_material_wall_support).empty()) {
                surface.surface_type = stInternalSolid;
                surface.bridge_angle = -1.;
            }
            if (surface.is_bridge() || surface.surface_type == stTop)
                unsupported = diff_ex(unsupported, ExPolygons{surface.expolygon});
        }
        if (!unsupported.empty()) {
            SurfaceCollection supported;
            for (const Surface &surface : result.surfaces) {
                check_canceled();
                supported.append(diff_ex(ExPolygons{surface.expolygon}, unsupported), surface);
            }
            coord_t bridge_width;
            try {
                bridge_width = config_region.flow(object, frSolidInfill, band.span.height, false).scaled_width();
            } catch (const FlowError &error) {
                throw FlowError("Final-band bridge Flow for region " + std::to_string(region) +
                                " material " + std::to_string(domain.nozzle.filament_id) +
                                " at Z [" + std::to_string(band.span.bottom_z) + ", " +
                                std::to_string(band.span.top_z) + "]: " + error.what());
            }
            const double angle_override = Geometry::deg2rad(config_region.config().bridge_angle.value);
            for (const ExPolygon &piece : unsupported) {
                check_canceled();
                BridgeDetector detector(piece, support.anchors, bridge_width);
                Surface bridge(stBottomBridge, piece);
                bridge.thickness = band.span.height;
                bridge.thickness_layers = static_cast<unsigned short>(band.top_layer - band.bottom_layer + 1);
                if (detector.detect_angle(angle_override)) bridge.bridge_angle = detector.angle;
                supported.surfaces.emplace_back(std::move(bridge));
            }
            result = std::move(supported);
        }
    }
    check_canceled();
    return finalize_band_surfaces(std::move(result), domain, object, config_region, check_canceled);
}


// Build contact evidence from deposited beads, not a candidate support area.
void append_deposited_footprint(const ExtrusionEntity &entity, Polygons &out)
{
    if (const auto *path = dynamic_cast<const ExtrusionPath *>(&entity)) {
        if (!path->is_force_no_extrusion() && path->mm3_per_mm > 0.)
            path->polygons_covered_by_width(out, 0.f);
    } else if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(&entity)) {
        for (const ExtrusionPath &path : loop->paths)
            append_deposited_footprint(path, out);
    } else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath *>(&entity)) {
        for (const ExtrusionPath &path : multi->paths)
            append_deposited_footprint(path, out);
    } else if (const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(&entity)) {
        for (const ExtrusionEntity *child : collection->entities)
            if (child) append_deposited_footprint(*child, out);
    }
}

namespace {

struct SupportFootprint {
    PlanId id;
    ExPolygons area;
};
using SupportFootprints = std::map<double, std::vector<SupportFootprint>>;

SupportFootprints support_footprints(const SupportMergePlan &support,
                                     const std::function<void()> &cancel)
{
    SupportFootprints result;
    for (const SupportTask &task : support.tasks) {
        check_cancel(cancel);
        Polygons beads;
        append_deposited_footprint(task.paths, beads);
        if (!beads.empty())
            result[task.span.top_z].push_back({task.id, union_ex(beads)});
    }
    return result;
}

ModelSupportContact contact_evidence(const ModelFillPatch &patch, const SupportFootprints &footprints,
                                     const std::function<void()> &cancel)
{
    ModelSupportContact result;
    result.fill_patch_id = patch.id;
    const ExPolygons area {patch.surface.expolygon};
    ExPolygons covered;
    for (auto layer = footprints.lower_bound(patch.band.span.bottom_z - EPSILON);
         layer != footprints.end() && layer->first <= patch.band.span.bottom_z + EPSILON; ++layer) {
        for (const SupportFootprint &footprint : layer->second) {
            check_cancel(cancel);
            ExPolygons overlap = intersection_ex(area, footprint.area);
            if (overlap.empty()) continue;
            result.support_task_ids.push_back(footprint.id);
            add_area(covered, overlap);
        }
    }
    result.fully_supported = !covered.empty() && diff_ex(area, covered).empty();
    return result;
}

ValidationResult contact_error(const ModelWallPlan &model, const ModelFillPatch &patch,
                               const char *message)
{
    PlanError result {PlanErrorCode::InvalidReference, message};
    result.task_id = patch.id;
    result.print_z = patch.band.span.top_z;
    result.filament_id = patch.nozzle.filament_id;
    if (patch.region < model.regions.size())
        result.region = model.regions[patch.region].source;
    return result;
}

ValidationResult validate_contact_records(const ModelWallPlan &model, const SupportFootprints &footprints,
    const std::function<void()> &cancel)
{
    std::map<PlanId, size_t> patches;
    for (size_t i = 0; i < model.fill_patches.size(); ++i)
        if (!patches.emplace(model.fill_patches[i].id, i).second)
            return PlanError {PlanErrorCode::DuplicateId, "Model/support contact fill identities are not unique."};
    std::set<PlanId> seen;
    for (const ModelSupportContact &contact : model.support_contacts) {
        check_cancel(cancel);
        const auto found = patches.find(contact.fill_patch_id);
        if (found == patches.end() || !seen.insert(contact.fill_patch_id).second)
            return PlanError {PlanErrorCode::InvalidReference, "Model/support contact has a missing or duplicate fill source."};
        const ModelFillPatch &patch = model.fill_patches[found->second];
        const ModelFillOutput &output = model.fills[found->second];
        const ModelSupportContact actual = contact_evidence(patch, footprints, cancel);
        if (contact.support_task_ids.empty() || contact.support_task_ids != actual.support_task_ids ||
            contact.fully_supported != actual.fully_supported)
            return contact_error(model, patch, "Model support contact is not proved by the current deposited support paths.");
        if (patch.bed_contact || patch.allow_round_bridge || output.patch_id != patch.id ||
            std::abs(output.actual_height - patch.band.span.height) > EPSILON)
            return contact_error(model, patch, "Supported model fill must retain its fixed band height and native source.");
        if (contact.fully_supported) {
            if (patch.surface.surface_type != stBottom || output.cross_section != ModelFillCrossSection::Ordinary)
                return contact_error(model, patch, "Fully supported model bottom must use ordinary fixed-height extrusion.");
        } else if (patch.surface.surface_type != stBottomBridge ||
                   output.cross_section != ModelFillCrossSection::ThinBridge) {
            return contact_error(model, patch, "Partially supported model bottom must preserve fixed-height bridge flow.");
        }
    }
    return std::nullopt;
}

ValidationResult validate_support_contacts(const ModelWallPlan &model, const SupportMergePlan &support,
    const SupportFootprints *footprints, const std::function<void()> &cancel)
{
    check_cancel(cancel);
    if (model.stamp.owner_id != support.stamp.owner_id ||
        model.stamp.revision != support.stamp.revision || model.evidence.object_id != support.object_id)
        return PlanError {PlanErrorCode::StalePlan, "Model/support contact owners or revisions differ."};
    if (model.support_contacts.empty()) return std::nullopt;
    if (model.fills.size() != model.fill_patches.size())
        return PlanError {PlanErrorCode::InvalidReference, "Model/support contact output is incomplete."};

    if (footprints)
        return validate_contact_records(model, *footprints, cancel);
    return validate_contact_records(model, support_footprints(support, cancel), cancel);
}

} // namespace

ValidationResult validate_model_support_contacts(const ModelWallPlan &model,
    const SupportMergePlan &support, const std::function<void()> &cancel)
{
    return validate_support_contacts(model, support, nullptr, cancel);
}

ValidationResult apply_support_contacts(PrintObject &object, ModelWallPlan &model,
    const SupportMergePlan &support, const std::function<void()> &cancel)
{
    check_cancel(cancel);
    if (auto error = validate_model_wall_plan_source(object, model)) return error;
    if (model.stamp.owner_id != support.stamp.owner_id ||
        model.stamp.revision != support.stamp.revision || model.evidence.object_id != support.object_id)
        return PlanError {PlanErrorCode::StalePlan, "Cannot finalize model fills from an unrelated support plan."};
    if (!model.support_contacts.empty())
        return validate_model_support_contacts(model, support, cancel);
    // Positive contact gaps still need the original bridge extrusion. Do not
    // grant ordinary bottom flow just because a support candidate exists below.
    if (!object.has_support() || std::abs(object.config().support_top_z_distance.value) > EPSILON ||
        support.tasks.empty())
        return std::nullopt;

    const SupportFootprints footprints = support_footprints(support, cancel);
    bool rebuild = false;
    for (ModelFillPatch &patch : model.fill_patches) {
        check_cancel(cancel);
        if (patch.bed_contact || patch.surface.surface_type != stBottomBridge)
            continue;
        ModelSupportContact contact = contact_evidence(patch, footprints, cancel);
        if (contact.support_task_ids.empty()) continue;
        rebuild |= patch.allow_round_bridge || contact.fully_supported;
        patch.allow_round_bridge = false;
        if (contact.fully_supported) {
            patch.surface.surface_type = stBottom;
            patch.surface.bridge_angle = -1.;
            patch.bridge_policy_reason = "Ordinary bottom on proved zero-gap deposited support.";
        } else {
            // Do not cut a model fill into one tiny patch per support line. Keep
            // bridge flow across unsupported gaps, but its bead must not extend
            // below this band into the already planned zero-gap support.
            patch.bridge_policy_reason = "Partial zero-gap deposited support requires fixed-height bridge flow.";
        }
        model.support_contacts.push_back(std::move(contact));
    }
    if (rebuild) {
        if (auto error = generate_infill(object, model, cancel)) {
            error->message = "Model/support contact fill regeneration: " + error->message;
            return error;
        }
        if (auto error = validate_model_fill_plan(model, cancel, &object)) return error;
    }
    // Regenerating model infill leaves the deposited support paths unchanged.
    return validate_support_contacts(model, support, &footprints, cancel);
}

} // namespace MultiDiameter::ModelPlanning
} // namespace Slic3r
