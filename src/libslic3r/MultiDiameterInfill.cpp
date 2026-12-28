#include "MultiDiameterModel.hpp"

#include "ClipperUtils.hpp"
#include "Exception.hpp"
#include "Fill/Fill.hpp"
#include "Fill/FillConcentricInternal.hpp"
#include "Fill/FillRectilinear.hpp"
#include "Fill/Lightning/Generator.hpp"
#include "Fill/NarrowInfill.hpp"
#include "Layer.hpp"
#include "Print.hpp"
#include "VariableWidth.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <map>
#include <memory>
#include <boost/log/trivial.hpp>
#include <tbb/parallel_for.h>
#include <unordered_map>
#include <unordered_set>

namespace Slic3r::MultiDiameter::ModelPlanning {
namespace {

PlanError fill_error(const ModelWallPlan &plan, const ModelFillPatch &patch,
                     PlanErrorCode code, const char *message)
{
    PlanError result {code, message};
    result.task_id = patch.id;
    result.print_z = patch.band.span.top_z;
    result.filament_id = patch.nozzle.filament_id;
    if (patch.region < plan.regions.size())
        result.region = plan.regions[patch.region].source;
    return result;
}

FlowRole flow_role(const Surface &surface)
{
    return surface.is_top() ? frTopSolidInfill : surface.is_solid() ? frSolidInfill : frInfill;
}

InfillPattern native_pattern(const Surface &surface, const PrintRegionConfig &config, bool bridge)
{
    if (!surface.is_solid())
        return config.sparse_infill_pattern.value;
    if (surface.is_solid_infill())
        return config.internal_solid_infill_pattern.value;
    if (surface.is_external() && !bridge)
        return surface.is_top() ? config.top_surface_pattern.value : config.bottom_surface_pattern.value;
    return config.top_surface_pattern.value == ipMonotonic || config.top_surface_pattern.value == ipMonotonicLine ?
        ipMonotonic : ipRectilinear;
}

bool valid_flow(const Flow &flow)
{
    return std::isfinite(flow.width()) && std::isfinite(flow.height()) &&
           std::isfinite(flow.spacing()) && flow.height() > 0.f && flow.spacing() > 0.f &&
           flow.width() >= flow.height() && std::isfinite(flow.mm3_per_mm()) && flow.mm3_per_mm() > 0.;
}

bool apply_thin_bridge_flow(Flow &flow, double height, double ratio)
{
    const double width = flow.mm3_per_mm() * ratio / height + height * (1. - 0.25 * PI);
    if (!std::isfinite(width) || width < height || width > std::numeric_limits<float>::max())
        return false;
    flow = flow.with_width(float(width));
    return true;
}

bool valid_paths(const ExtrusionEntity &entity, double height, bool round_bridge, size_t &path_count)
{
    if (const auto *path = dynamic_cast<const ExtrusionPath *>(&entity)) {
        if (!std::isfinite(path->height) || !std::isfinite(path->width) ||
            !std::isfinite(path->mm3_per_mm) || path->height <= 0.f || path->width <= 0.f ||
            path->mm3_per_mm <= 0. ||
            !path->polyline.is_valid() || std::abs(path->height - height) > EPSILON)
            return false;
        if (round_bridge && (!is_bridge(path->role()) || std::abs(path->width - height) > EPSILON))
            return false;
        ++path_count;
        const double area = round_bridge ? path->width * path->width * 0.25 * PI :
            path->height * (path->width - path->height * (1. - 0.25 * PI));
        return area > 0. && std::abs(path->mm3_per_mm - area) <= std::max(1e-6, area * 1e-4);
    }
    if (const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(&entity)) {
        for (const ExtrusionEntity *child : collection->entities)
            if (!child || !valid_paths(*child, height, round_bridge, path_count))
                return false;
    } else if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(&entity)) {
        for (const ExtrusionPath &path : loop->paths)
            if (!valid_paths(path, height, round_bridge, path_count))
                return false;
    } else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath *>(&entity)) {
        for (const ExtrusionPath &path : multi->paths)
            if (!valid_paths(path, height, round_bridge, path_count))
                return false;
    } else {
        return false;
    }
    return true;
}

// Geometry context remains detached from object.layers(). All fine layers and
// regions exist before any group is emitted, including the neighbor/void data.
struct FillLayer final : Layer {
    FillLayer(PrintObject &object, size_t id, double actual_height, double print_z, double slice_z)
        : Layer(id, &object, actual_height, print_z, slice_z)
    {}
    ~FillLayer() override = default;
};

struct ResolvedFill {
    Flow flow;
    float sparse_spacing = 0.f;
    float sparse_line_width = 0.f;
    InfillPattern pattern = ipRectilinear;
    ModelFillCrossSection cross_section = ModelFillCrossSection::Ordinary;
};

struct NativeFillGroup {
    std::vector<size_t> members;
};

bool same_native_group(const ModelFillPatch &a, const ResolvedFill &af,
                       const ModelFillPatch &b, const ResolvedFill &bf)
{
    return a.region == b.region && a.fill_band_id == b.fill_band_id &&
        a.band.bottom_layer == b.band.bottom_layer && a.band.top_layer == b.band.top_layer &&
        a.band.span.bottom_z == b.band.span.bottom_z && a.band.span.top_z == b.band.span.top_z &&
        a.band.span.height == b.band.span.height && a.bed_contact == b.bed_contact &&
        a.nozzle.filament_id == b.nozzle.filament_id && a.nozzle.physical_nozzle_id == b.nozzle.physical_nozzle_id &&
        a.nozzle.diameter == b.nozzle.diameter && a.height_policy == b.height_policy &&
        a.recovery_index == b.recovery_index && a.allow_round_bridge == b.allow_round_bridge &&
        a.bridge_policy_reason == b.bridge_policy_reason &&
        a.surface.surface_type == b.surface.surface_type && a.surface.bridge_angle == b.surface.bridge_angle &&
        af.pattern == bf.pattern && af.cross_section == bf.cross_section && af.flow == bf.flow &&
        af.flow.spacing() == bf.flow.spacing() && af.sparse_spacing == bf.sparse_spacing &&
        af.sparse_line_width == bf.sparse_line_width;
}

std::vector<std::unique_ptr<FillLayer>> make_fill_context(PrintObject &object, const ModelWallPlan &plan,
                                                        const std::function<void()> &cancel)
{
    const size_t count = plan.grid.print_z.size();
    std::vector<std::unique_ptr<FillLayer>> layers;
    const auto &geometry = settled_model_geometry(plan);
    layers.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        if (cancel) cancel();
        const double bottom_z = i == 0 ? plan.grid.bottom_z : plan.grid.print_z[i - 1];
        layers.push_back(std::make_unique<FillLayer>(object, i, plan.grid.print_z[i] - bottom_z,
                                                    plan.grid.print_z[i], plan.slice_z[i]));
        for (size_t r = 0; r < plan.regions.size(); ++r) {
            const PrintRegion &target = object.printing_region(plan.regions[r].source.region_id);
            LayerRegion *region = layers.back()->add_region(&target);
            region->raw_slices = geometry[r][i];
            region->slices.set(region->raw_slices, stInternal);
            region->fill_surfaces = plan.fine_surfaces[r][i].surfaces;
            region->fill_no_overlap_expolygons = plan.fine_surfaces[r][i].no_overlap;
            for (const Surface &surface : region->fill_surfaces.surfaces)
                if (surface.surface_type != stInternalVoid) region->fill_expolygons.push_back(surface.expolygon);
        }
    }
    // All enclosing geometry is the same canonical derived view used by
    // surface classification and plan validation, never a mutable owner table.
    for (size_t i = 0; i < count; ++i) {
        if (cancel) cancel();
        FillLayer &layer = *layers[i];
        layer.lower_layer = i == 0 ? nullptr : layers[i - 1].get();
        layer.upper_layer = i + 1 == count ? nullptr : layers[i + 1].get();
        layer.make_slices();
    }
    return layers;
}

} // namespace

bool supports_native_fill_pattern(const PrintRegionConfig &config, InfillPattern pattern, bool sparse)
{
    // Bridge analysis builds trees only for direct sparse patterns. A solid
    // surface or a LockedZag component cannot borrow another region's tree.
    if (sparse && (pattern == ipAdaptiveCubic || pattern == ipSupportCubic || pattern == ipLightning))
        return true;
    const auto needs_data = [](InfillPattern type) {
        return type == ipAdaptiveCubic || type == ipSupportCubic || type == ipLightning || type == ipField;
    };
    return !needs_data(pattern) && (pattern != ipLockedZag ||
        (!needs_data(config.locked_skin_infill_pattern.value) && !needs_data(config.locked_skeleton_infill_pattern.value)));
}

double solid_fill_probe_spacing(const PrintObject &object, const PrintRegion &region, const NozzleAssignment &nozzle,
                                SurfaceType type, double height, bool bed_contact)
{
    const Surface surface(type);
    if (!surface.is_solid() || !std::isfinite(height) || height <= 0. ||
        !std::isfinite(nozzle.diameter) || nozzle.diameter <= 0.)
        return 0.;
    const FlowRole role = flow_role(surface);
    const bool surface_bridge = !bed_contact && surface.is_bridge();
    const PrintRegionConfig &config = region.config();
    const InfillPattern pattern = native_pattern(surface, config, surface_bridge);
    if (region.extruder(role) == 0 || region.extruder(role) - 1 != nozzle.filament_id ||
        !supports_native_fill_pattern(config, pattern, false))
        return 0.;
    const bool bridge = surface_bridge || Fill::use_bridge_flow(pattern);
    const double ratio = bridge ? config.bridge_flow.value : 1.;
    if (!std::isfinite(ratio) || ratio <= 0.) return 0.;

    // Zero leaves printability unproved. A missing patch has no round-bridge
    // anchor decision yet, so require room for either possible extrusion.
    try {
        Flow flow = region.flow(object, role, height, bed_contact);
        if (!valid_flow(flow)) return 0.;
        if (bridge && (!apply_thin_bridge_flow(flow, height, ratio) || !valid_flow(flow))) return 0.;
        const bool thick = surface.is_internal_bridge() ?
            object.config().thick_internal_bridges.value : object.config().thick_bridges.value;
        const double diameter = std::sqrt(ratio) * nozzle.diameter;
        if (surface_bridge && thick && diameter >= height - EPSILON) {
            const Flow round = Flow::bridging_flow(float(diameter), float(nozzle.diameter));
            if (valid_flow(round)) return std::max(flow.spacing(), round.spacing());
        }
        return flow.spacing();
    } catch (const InvalidArgument &) {
        return 0.;
    } catch (const SlicingError &) {
        return 0.;
    }
}

bool solid_island_admits_bead(const ExPolygon &island, double spacing_mm)
{
    const double radius = scale_(0.5 * spacing_mm);
    if (!(spacing_mm > 0.) || !(island.area() >= PI * radius * radius)) return false;
    const ExPolygons centers = offset_ex(ExPolygons {island}, -float(radius));
    if (centers.empty()) return false;
    // A folded tip can produce an inset entirely outside its source. An eligible
    // center must also lie in the original material. A genuine inset usually
    // proves this with its first vertex; resolve boundary contact by winding.
    for (const ExPolygon &part : centers)
        if (island.contains(part.contour.points.front(), false)) return true;
    return fill_domains_share_interior(centers, {island});
}

bool bridge_fits_material(const Polylines &paths, double width_mm, const ExPolygons &material)
{
    if (paths.empty() || !std::isfinite(width_mm) || width_mm <= 0.)
        return false;
    const ExPolygons bead = union_ex(offset(paths, float(scale_(0.5 * width_mm)), jtRound,
                                             DefaultLineMiterLimit, ClipperLib::etOpenRound));
    return !bead.empty() && diff_ex(bead, material).empty();
}

// The centered scan may put an end cap into another material. Keep the
// native stroke direction and flow, and clip centers to the full bead radius.
static bool fit_narrow_bridge(ExtrusionEntityCollection &fills, const ExPolygon &island,
                              const ExPolygons &material, const Flow &flow)
{
    if (bridge_fits_material(fills.as_polylines(), flow.width(), material))
        return true;
    const ExPolygons centers = offset_ex(material, -float(scale_(flow.width() * 0.5)) -
                                         float(model_geometry_tolerance), jtRound, 0.25);
    if (centers.empty()) return false;
    ExtrusionPaths clipped;
    const ExtrusionEntityCollection strokes = fills.flatten();
    for (const ExtrusionEntity *entity : strokes.entities) {
        const auto *path = dynamic_cast<const ExtrusionPath *>(entity);
        if (!path || std::abs(path->width - flow.width()) > EPSILON) return false;
        for (Polyline &line : intersection_pl(Polylines{path->polyline}, centers)) {
            if (line.is_valid() && line.length() > 0. && !intersection_pl(Polylines{line}, island).empty())
                clipped.emplace_back(std::move(line), *path);
        }
    }
    ExtrusionEntityCollection candidate;
    candidate.append(std::move(clipped));
    size_t count = 0;
    if (!valid_paths(candidate, flow.height(), false, count) || count == 0 ||
        !bridge_fits_material(candidate.as_polylines(), flow.width(), material))
        return false;
    fills = std::move(candidate);
    return true;
}

static bool bounded_solid_core(const ExPolygons &remainder, const ExPolygon &island,
                               double spacing_mm, bool allow_short_line)
{
    if (!valid_footprint(remainder)) return false;
    const bool admits_bead = std::any_of(remainder.begin(), remainder.end(), [spacing_mm](const ExPolygon &piece) {
        return solid_island_admits_bead(piece, spacing_mm);
    });
    if (admits_bead) {
        // An island already mostly printed by neighboring or recovered beads
        // may lack one short stroke. All possible centers must fit within one pitch.
        if (!allow_short_line || 2. * area(remainder) > island.area()) return false;
        const ExPolygons centers = offset_ex(remainder, -float(scale_(0.5 * spacing_mm)));
        if (centers.empty() || !valid_footprint(centers) ||
            get_extents(centers).size().cast<double>().norm() * SCALING_FACTOR > spacing_mm)
            return false;
    }
    return true;
}

static std::optional<ExPolygons> wall_bounded_remainder(const ModelWallPlan &plan, const ModelFillPatch &patch,
    const ExPolygon &island, double spacing_mm, bool allow_short_line, const std::function<void()> &cancel)
{
    if (!std::isfinite(spacing_mm) || spacing_mm <= 0. || plan.wall_patches().size() != plan.walls.size())
        return std::nullopt;
    Polygons beads;
    for (size_t i = 0; i < plan.walls.size(); ++i) {
        if (cancel) cancel();
        const ModelWallPatch &wall = plan.wall_patches()[i];
        if (wall.region >= plan.regions.size() || plan.regions[wall.region].nozzle.filament_id != patch.nozzle.filament_id ||
            wall.band.bottom_layer > patch.band.bottom_layer ||
            wall.band.top_layer < patch.band.top_layer)
            continue;
        append_deposited_footprint(plan.walls[i].perimeters, beads);
        append_deposited_footprint(plan.walls[i].thin_fills, beads);
    }
    const ExPolygons footprint = union_ex(beads);
    const ExPolygons common = intersection_ex(ExPolygons{island}, footprint);
    if (common.empty() || !valid_footprint(common)) return std::nullopt;
    ExPolygons remainder = diff_ex(ExPolygons{island}, footprint);
    if (!bounded_solid_core(remainder, island, spacing_mm, allow_short_line)) return std::nullopt;
    return remainder;
}

bool bridge_island_filled_by_walls(const ModelWallPlan &plan, const ModelFillPatch &patch,
                                  const ExPolygon &island, double spacing_mm, const std::function<void()> &cancel)
{
    return wall_bounded_remainder(plan, patch, island, spacing_mm, false, cancel).has_value();
}

// Test only the room for a round bead. Missing support, a disabled filler or
// an empty toolpath cannot prove that a geometric gap is too narrow to print.
static bool has_solid_bead_space(const ExPolygons &area, double width_mm)
{
    return !offset_ex(area, -float(scale_(0.5 * width_mm)), jtRound, 0.25).empty();
}

bool record_solid_gap(const ModelFillPatch &patch, const ExPolygon &island, ExPolygons remainder,
                      double spacing_mm, bool allow_short_line, std::vector<ModelSolidInfillGap> &gaps)
{
    if (remainder.empty()) return true;
    if (!bounded_solid_core(remainder, island, spacing_mm, allow_short_line)) return false;

    // Express the missing area in squares of the actual line spacing. Also
    // bound its length so a long seam cannot pass as a small gap.
    const double area_mm2 = area(remainder) * SCALING_FACTOR * SCALING_FACTOR;
    const double bead_areas = area_mm2 / (spacing_mm * spacing_mm);
    const double span_mm = get_extents(remainder).size().maxCoeff() * SCALING_FACTOR;
    if (bead_areas > 2. || span_mm > 3. * spacing_mm)
        return false;

    // Charge every fine layer, including sub-width remnants. Native groups
    // may arrive out of height order.
    std::vector<double> layer_total(patch.band.top_layer - patch.band.bottom_layer + 1, bead_areas);
    for (const ModelSolidInfillGap &previous : gaps) {
        const bool adjacent = previous.band.top_layer + 1 == patch.band.bottom_layer ||
                              patch.band.top_layer + 1 == previous.band.bottom_layer;
        if (adjacent && !intersection_ex(previous.uncovered, remainder).empty()) {
            if (previous.region != patch.region || previous.filament_id != patch.nozzle.filament_id)
                return false;
            // A thin intersection can join two printable pockets. Test both full
            // remnants at a conservative lower bound on either layer's bead width.
            const double width = std::min({spacing_mm, previous.spacing_mm,
                FillConcentricInternal::minimum_bead_width(patch.nozzle.diameter)});
            if (has_solid_bead_space(previous.uncovered, width) || has_solid_bead_space(remainder, width))
                return false;
        }
        const size_t first = std::max(patch.band.bottom_layer, previous.band.bottom_layer);
        const size_t last  = std::min(patch.band.top_layer, previous.band.top_layer);
        if (first > last) continue;
        const double previous_bead_areas = area(previous.uncovered) * SCALING_FACTOR * SCALING_FACTOR /
                                           (previous.spacing_mm * previous.spacing_mm);
        for (size_t layer = first; layer <= last; ++layer)
            if ((layer_total[layer - patch.band.bottom_layer] += previous_bead_areas) > 8.)
                return false;
    }
    gaps.push_back({patch.id, patch.region, patch.nozzle.filament_id, patch.band, spacing_mm, std::move(remainder)});
    return true;
}

bool bridge_ends_supported(const Polylines &paths, double width_mm, const ExPolygons &lower_deposition)
{
    if (paths.empty() || lower_deposition.empty() || !std::isfinite(width_mm) || width_mm <= 0.)
        return false;
    const double radius = std::round(scale_(width_mm * 0.5));
    const Lines edges = to_lines(lower_deposition);
    const auto touches = [&](const Point &end) {
        for (const ExPolygon &area : lower_deposition)
            if (area.contains(end))
                return true;
        // A bead end may overlap the lower extrusion even when its center
        // falls just outside. Tangency alone has no contact area.
        return std::any_of(edges.begin(), edges.end(), [&](const Line &edge) {
            return edge.distance_to_squared(end) < radius * radius;
        });
    };
    return std::all_of(paths.begin(), paths.end(), [&](const Polyline &path) {
        return path.is_valid() && touches(path.first_point()) && touches(path.last_point());
    });
}

// A single-row core can survive the half-pitch inset but disappear in
// both rectilinear scans. Use its axis only to search for two real contacts.
// The guide itself is never eligible for output.
static std::optional<ExtrusionPath> bridge_search_axis(const ExPolygon &island, const Flow &flow,
                                                      double angle, bool internal)
{
    if (!std::isfinite(angle) || !valid_footprint({island}) || solid_island_admits_bead(island, 2. * flow.spacing()))
        return std::nullopt;
    const ExPolygons cores = offset_ex(island, -float(0.5 * flow.scaled_spacing()));
    if (cores.empty()) return std::nullopt;
    const auto core = std::max_element(cores.begin(), cores.end(),
        [](const ExPolygon &a, const ExPolygon &b) { return a.area() < b.area(); });
    if (core->area() <= 0.) return std::nullopt;
    Point center = core->contour.centroid();
    if (!core->contains(center)) center = core->contour.points.front();
    if (!island.contains(center)) return std::nullopt;
    const Point along(coord_t(std::lround(flow.scaled_width() * std::cos(angle))),
                      coord_t(std::lround(flow.scaled_width() * std::sin(angle))));
    const ExtrusionPath params(internal ? erInternalBridgeInfill : erBridgeInfill,
                               flow.mm3_per_mm(), flow.width(), flow.height());
    return ExtrusionPath(Polyline(Point(center - along), Point(center + along)), params);
}

static bool place_anchored_bridge(ExtrusionEntityCollection &fills, const ExPolygon &island, const ExPolygons &material,
                                  const ExPolygons &lower, const Flow &flow, bool span_core = false)
{
    // Only recover an island too narrow to accommodate two adjacent bridge rows.
    if (!offset_ex(ExPolygons{island}, -float(flow.scaled_spacing())).empty()) return false;
    const float radius = float(0.5 * flow.scaled_width());
    const BoundingBox bounds = get_extents(island).inflated(2. * flow.scaled_width());
    const ExPolygons window{ExPolygon(bounds.polygon())};
    const ExPolygons local = intersection_ex(window, material);
    ExPolygons centers = intersection_ex(offset_ex(local, -radius - model_geometry_tolerance, jtRound, 0.25),
                                                offset_ex(island, radius, jtRound, 0.25));
    if (centers.empty()) return false;
    const ExPolygons floor = intersection_ex(window, lower);
    if (floor.empty()) return false;
    const ExPolygons contact = offset_ex(floor, radius - model_geometry_tolerance, jtRound, 0.25);
    const ExtrusionEntityCollection native = fills.flatten();
    ExtrusionPaths candidates;
    // Keep each native row parallel. Pick the longest in-island section between
    // two deposited contacts, allowing at most half a pitch of lateral motion.
    for (const ExtrusionEntity *entity : native.entities) {
        const auto *path = dynamic_cast<const ExtrusionPath *>(entity);
        if (!path || path->polyline.points.size() != 2 || std::abs(path->width - flow.width()) > EPSILON)
            return false;
        const Vec2d a = path->first_point().cast<double>(), b = path->last_point().cast<double>();
        if ((b - a).squaredNorm() <= 1.) return false;
        const Vec2d direction = (b - a).normalized(), lateral(-direction.y(), direction.x());
        double best_inside = 0.;
        std::optional<Polyline> best;
        for (double phase : {0., .25, -.25, .5, -.5}) {
            const Vec2d shift = lateral * (phase * flow.scaled_spacing());
            const Vec2d reach = direction * flow.scaled_width();
            const Vec2d start = a + shift - reach, end = b + shift + reach;
            const Polyline ray(Point(coord_t(std::lround(start.x())), coord_t(std::lround(start.y()))),
                               Point(coord_t(std::lround(end.x())), coord_t(std::lround(end.y()))));
            for (const Polyline &piece : intersection_pl(Polylines{ray}, centers)) {
                Points ends;
                for (const Polyline &part : intersection_pl(Polylines{piece}, contact)) {
                    ends.push_back(part.first_point());
                    ends.push_back(part.last_point());
                }
                if (ends.size() < 2) continue;
                const auto extremes = std::minmax_element(ends.begin(), ends.end(), [&](const Point &p, const Point &q) {
                    return (p - q).cast<double>().dot(direction) < 0.;
                });
                // With no native line, a single contact at one tip must not
                // masquerade as a bridge across the missing core.
                if (span_core) {
                    const Vec2d center = 0.5 * (a + b);
                    if ((extremes.first->cast<double>() - center).dot(direction) >= 0. ||
                        (extremes.second->cast<double>() - center).dot(direction) <= 0.)
                        continue;
                }
                Polyline stroke(*extremes.first, *extremes.second);
                const double inside = total_length(intersection_pl(stroke, island));
                if (inside <= std::max<double>(SCALED_EPSILON, best_inside) ||
                    !bridge_ends_supported({stroke}, flow.width(), floor)) continue;
                const ExPolygons bead = union_ex(offset(stroke, radius, jtRound, DefaultLineMiterLimit, ClipperLib::etOpenRound));
                if (bead.empty() || !geometry_is_covered(bead, local)) continue;
                best_inside = inside;
                best = std::move(stroke);
            }
        }
        if (!best) return false;
        if (native.entities.size() > 1) {
            const Polygons reserved = offset(*best, float(flow.scaled_spacing()) - model_geometry_tolerance,
                                             jtRound, DefaultLineMiterLimit, ClipperLib::etOpenRound);
            centers = diff_ex(centers, union_ex(reserved));
        }
        candidates.emplace_back(std::move(*best), *path);
    }
    if (candidates.empty()) return false;
    ExtrusionEntityCollection placed;
    placed.append(std::move(candidates));
    fills = std::move(placed);
    return true;
}

// The narrow-core retry may overlap a same-material perimeter. Its complete
// bead (including end caps) must stay in its material through the entire band.
static ExPolygons fill_material_domain(const ModelWallPlan &plan, const ModelFillPatch &patch, const ExPolygon &island,
                                       const Flow &flow, const ExtrusionEntityCollection *strokes = nullptr)
{
    const size_t filament = patch.nozzle.filament_id;
    if (plan.regions[patch.region].nozzle.filament_id != filament)
        return {island};
    const auto &layers = settled_model_geometry(plan)[patch.region];
    ExPolygons allowed = layers[patch.band.bottom_layer];
    for (size_t i = patch.band.bottom_layer + 1; i <= patch.band.top_layer; ++i)
        allowed = intersection_ex(allowed, layers[i]);
    // Repeated full-layer differences can multiply folded holes at each cut.
    // Limit the mask to the island, end caps and the whole anchor search.
    BoundingBox bounds;
    ExPolygons window, foreign;
    for (const ModelFillPatch &other : plan.fill_patches) {
        if (other.region != patch.region || other.nozzle.filament_id == filament ||
            other.band.bottom_layer > patch.band.top_layer || patch.band.bottom_layer > other.band.top_layer)
            continue;
        if (window.empty()) {
            bounds = get_extents(island);
            // A horizontal or vertical line has a zero-area bounding box.
            if (strokes)
                for (const Polyline &line : strokes->as_polylines())
                    for (const Point &point : line.points) bounds.merge(point);
            bounds.offset(2. * flow.scaled_width() + model_geometry_tolerance);
            window.emplace_back(bounds.polygon());
            allowed = intersection_ex(allowed, window);
            if (allowed.empty()) return {};
        }
        // Clip each face independently so a hole extending outside its parent
        // cannot cancel a neighboring material. Subtract that coverage once.
        if (bounds.overlap(get_extents(other.surface.expolygon)))
            append(foreign, intersection_ex(window, ExPolygons{other.surface.expolygon}));
    }
    if (!foreign.empty()) allowed = diff_ex(allowed, foreign);
    return allowed;
}

struct NarrowSolidGap {
    size_t carrier;
    ExPolygon island;
    ExPolygons no_overlap;
    double angle;
    bool narrow_concentric;
    bool native_top_returned_empty;
};

static bool uses_narrow_concentric(const PrintObject &object, const Layer &layer, const ExPolygon &island)
{
    if (!object.config().detect_narrow_internal_solid_infill.value ||
        object.config().gap_fill_target.value != gftEverywhere)
        return false;
    ExPolygons lower;
    if (layer.lower_layer)
        for (const LayerRegion *region : layer.lower_layer->regions())
            append(lower, to_expolygons(region->fill_surfaces.filter_by_types({stInternal, stInternalVoid})));
    return classify_narrow_infill(island, lower) == NarrowInfillType::Concentric;
}

static void append_round_beads(const ExtrusionEntity &entity, Polygons &footprints, const BoundingBox *box = nullptr)
{
    if (const auto *path = dynamic_cast<const ExtrusionPath *>(&entity)) {
        if (path->is_force_no_extrusion() || path->mm3_per_mm <= 0.) return;
        const float radius = float(scale_(0.5 * path->width));
        if (box) {
            const BoundingBox bounds = box->inflated(radius + model_geometry_tolerance);
            if (!path->polyline.bounding_box().overlap(bounds)) return;
            const Polylines nearby = intersection_pl(Polylines{path->polyline}, Polygons{bounds.polygon()});
            polygons_append(footprints, offset(nearby, radius, jtRound, DefaultLineMiterLimit, ClipperLib::etOpenRound));
        } else {
            polygons_append(footprints, offset(path->polyline, radius, jtRound, DefaultLineMiterLimit, ClipperLib::etOpenRound));
        }
    } else if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(&entity)) {
        for (const auto &path : loop->paths) append_round_beads(path, footprints, box);
    } else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath *>(&entity)) {
        for (const auto &path : multi->paths) append_round_beads(path, footprints, box);
    } else if (const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(&entity)) {
        for (const auto *child : collection->entities) if (child) append_round_beads(*child, footprints, box);
    }
}

static std::optional<ExtrusionPath> recover_narrow_solid(const PrintObject &object, const ModelWallPlan &plan,
    const NarrowSolidGap &gap, const Flow &flow, const std::vector<ModelFillOutput> &outputs,
    const std::function<void()> &cancel)
{
    const ModelFillPatch &patch = plan.fill_patches[gap.carrier];
    if (plan.walls.size() != plan.wall_patches().size()) return std::nullopt;
    // Occupancy and the supporting floor can only shrink the allowed mask.
    // Avoid rebuilding their full footprints when the mask alone cannot fit a bead.
    const double min_width = FillConcentricInternal::minimum_bead_width(patch.nozzle.diameter);
    if (!has_solid_bead_space(gap.no_overlap, min_width)) return std::nullopt;
    // The mask is already clipped to this island. Retain ownership throughout the slab.
    ExPolygons available = intersection_ex(gap.no_overlap, fill_material_domain(plan, patch, gap.island, flow));
    available = intersection_ex(available, {gap.island});
    Polygons occupied, floor;
    auto collect = [&](const LayerBand &band, const ExtrusionEntityCollection &paths) {
        if (band.bottom_layer <= patch.band.top_layer && patch.band.bottom_layer <= band.top_layer)
            append_round_beads(paths, occupied);
        else if (!patch.bed_contact && band.top_layer + 1 == patch.band.bottom_layer)
            append_deposited_footprint(paths, floor);
    };
    for (size_t i = 0; i < plan.walls.size(); ++i) {
        if (cancel) cancel();
        collect(plan.wall_patches()[i].band, plan.walls[i].perimeters);
        collect(plan.wall_patches()[i].band, plan.walls[i].thin_fills);
    }
    for (size_t i = 0; i < outputs.size(); ++i) {
        if (cancel) cancel();
        collect(plan.fill_patches[i].band, outputs[i].fills);
    }
    available = diff_ex(available, union_ex(occupied));
    if (available.empty()) return std::nullopt;
    const ExPolygons support = union_ex(floor);
    const PrintRegionConfig &config = object.printing_region(plan.regions[patch.region].source.region_id).config();
    const double min_length = scale_(config.filter_out_gap_fill.value);
    FillConcentricInternal filler;
    const ExtrusionPaths candidates = filler.narrow_gap_lines(patch.surface, available, flow, object.config(), config);
    for (const ExtrusionPath &candidate : candidates) {
        if (cancel) cancel();
        if (candidate.width < min_width || candidate.mm3_per_mm <= 0.) continue;
        const float radius = float(scale_(0.5 * candidate.width));
        const ExPolygons centers = offset_ex(available, -radius - float(model_geometry_tolerance), jtRound, 0.25);
        for (Polyline &line : intersection_pl(Polylines{candidate.polyline}, centers)) {
            if (!line.is_valid() || line.length() <= 0. || line.length() < min_length) continue;
            ExPolygons bead = union_ex(offset(line, radius, jtRound, DefaultLineMiterLimit, ClipperLib::etOpenRound));
            if (bead.empty() || !diff_ex(bead, available).empty() ||
                (!patch.bed_contact && !diff_ex(bead, support).empty())) continue;
            // A larger unfilled domain must still fail; one bead must exhaust all space for another.
            if (!offset_ex(diff_ex(available, bead), -float(scale_(0.5 * min_width))).empty()) continue;
            return ExtrusionPath(std::move(line), candidate);
        }
    }
    return std::nullopt;
}

// A normal solid bead may extend laterally past the supporting bead below.
// Its centerline must remain on deposited support throughout its length.
static ExPolygons local_solid_centers(const ExPolygons &available, float radius, const ExPolygons *center_support)
{
    ExPolygons centers = offset_ex(available, -radius - float(model_geometry_tolerance), jtRound, 0.25);
    return center_support ? intersection_ex(centers, *center_support) : centers;
}

// Clip the centerline for its actual extrusion width, including both round caps.
// Accepted pieces immediately reserve their deposited area for later candidates.
static void append_local_solid_path(const ExtrusionPath &candidate, double min_length,
                                    ExPolygons &available, ExtrusionPaths &paths, const ExPolygons *center_support)
{
    const float radius = float(scale_(0.5 * candidate.width));
    const ExPolygons centers = local_solid_centers(available, radius, center_support);
    for (Polyline &line : intersection_pl(Polylines{candidate.polyline}, centers)) {
        if (!line.is_valid() || line.length() <= SCALED_EPSILON || line.length() < min_length) continue;
        ExPolygons bead = union_ex(offset(line, radius, jtRound, DefaultLineMiterLimit, ClipperLib::etOpenRound));
        if (bead.empty() || !valid_footprint(bead) || !diff_ex(bead, available).empty()) continue;
        paths.emplace_back(std::move(line), candidate);
        available = diff_ex(available, bead);
    }
}

static void append_centered_solid_lines(const Flow &flow, ExtrusionRole role, double line_angle, double min_length,
                                       ExPolygons &remaining, ExtrusionPaths &paths, const std::function<void()> &cancel,
                                       const ExPolygons *center_support)
{
    const ExPolygons cores = local_solid_centers(remaining, float(0.5 * flow.scaled_width()), center_support);
    const ExtrusionPath bead(role, flow.mm3_per_mm(), flow.width(), flow.height());
    // The native grid missed this island. Recenter a parallel raster independently
    // on each connected core. Keep the existing direction and space the round
    // beads far enough apart to leave every accepted path untouched.
    for (const ExPolygon &core : cores) {
        if (cancel) cancel();
        const Point origin = get_extents(core).center();
        ExPolygon aligned = core;
        aligned.rotate(-line_angle, origin);
        const BoundingBox box = get_extents(aligned);
        const int64_t span = int64_t(box.max.y()) - box.min.y();
        const int64_t pitch = int64_t(flow.scaled_width()) + 2 * model_geometry_tolerance;
        const int64_t first_y = int64_t(box.min.y()) + (span % pitch) / 2;
        for (int64_t y = first_y; y <= box.max.y(); y += pitch) {
            if (cancel) cancel();
            const Polyline ray(Point(box.min.x(), coord_t(y)), Point(box.max.x(), coord_t(y)));
            for (Polyline &line : intersection_pl(ray, aligned)) {
                line.rotate(line_angle, origin);
                append_local_solid_path(ExtrusionPath(std::move(line), bead), min_length, remaining, paths, center_support);
            }
        }
    }
}

static bool supports_local_solid_fill(const ModelFillPatch &patch)
{
    const SurfaceType type = patch.surface.surface_type;
    return type == stTop || type == stInternalSolid || (type == stBottom && patch.bed_contact);
}

ExtrusionPaths recover_ordinary_solid(const ModelFillPatch &patch, const Flow &flow, const ExPolygons &available,
                                      const ExPolygons &gap_mask, double line_angle, bool allow_gap_fill,
                                      double min_gap_length_mm, const std::function<void()> &cancel,
                                      const ExPolygons *center_support)
{
    ExtrusionPaths paths;
    if (!supports_local_solid_fill(patch) || !valid_flow(flow) || !std::isfinite(line_angle) || available.empty() || !valid_footprint(available) ||
        (center_support && (center_support->empty() || !valid_footprint(*center_support))))
        return paths;
    ExPolygons remaining = available;
    const float margin = float(model_geometry_tolerance);
    ExtrusionRole role = erSolidInfill;
    if (patch.surface.is_top()) role = erTopSolidInfill;
    else if (patch.surface.is_bottom()) role = erBottomSurface;
    append_centered_solid_lines(flow, role, line_angle, 0., remaining, paths, cancel, center_support);
    if (!allow_gap_fill || gap_mask.empty() || !valid_footprint(gap_mask) ||
        !std::isfinite(min_gap_length_mm) || min_gap_length_mm < 0.)
        return paths;

    remaining = intersection_ex(remaining, gap_mask);
    const double min_width = std::max<double>(flow.height(), FillConcentricInternal::minimum_bead_width(patch.nozzle.diameter));
    if (min_width >= flow.width() || remaining.empty()) return paths;
    const ExPolygons gaps = remaining;
    for (const ExPolygon &gap : gaps) {
        if (cancel) cancel();
        ThickPolylines axes;
        gap.medial_axis(scale_(min_width), flow.scaled_width(), &axes);
        // The medial axis measures geometric width. The native variable-width
        // converter expects spacing and restores the rounded extrusion cross section.
        const double to_spacing = scale_(flow.height() * (1. - 0.25 * PI));
        for (ThickPolyline &axis : axes)
            for (auto &w : axis.width)
                w = std::clamp<double>(w - 4. * margin, scale_(min_width), flow.scaled_width()) - to_spacing;
        ExtrusionEntityCollection extrusion;
        variable_width(axes, erGapFill, flow, std::nullopt, extrusion.entities);
        for (const ExtrusionEntity *entity : extrusion.entities) {
            if (cancel) cancel();
            if (const auto *path = dynamic_cast<const ExtrusionPath *>(entity)) {
                append_local_solid_path(*path, scale_(min_gap_length_mm), remaining, paths, center_support);
            } else if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(entity)) {
                for (const ExtrusionPath &path : loop->paths)
                    append_local_solid_path(path, scale_(min_gap_length_mm), remaining, paths, center_support);
            }
        }
    }
    // A short, wide pocket may have no surviving medial axis even though it
    // contains a complete printable bead at the configured minimum line length.
    append_centered_solid_lines(flow.with_width(float(min_width)), erGapFill, line_angle,
                                scale_(min_gap_length_mm), remaining, paths, cancel, center_support);
    return paths;
}

// Other groups may deposit perimeter or skin paths across this island. Use their
// actual bead footprints once all native fills exist, before publishing the plan.
static ValidationResult finish_ordinary_solid(const PrintObject &object, const ModelWallPlan &plan,
    const NarrowSolidGap &gap, const Flow &flow, std::vector<ModelFillOutput> &outputs,
    std::vector<ModelSolidInfillGap> &omissions, std::vector<ModelSolidInfillGap> &native_omissions,
    const std::function<void()> &cancel)
{
    const ModelFillPatch &patch = plan.fill_patches[gap.carrier];
    const BoundingBox bounds = get_extents(gap.island);
    const size_t filament = patch.nozzle.filament_id;
    Polygons occupied, support;
    std::vector<Polygons> same_by_layer(patch.band.top_layer - patch.band.bottom_layer + 1);
    auto collect = [&](const LayerBand &band, size_t material, const ExtrusionEntityCollection &paths) {
        if (paths.empty()) return;
        if (!patch.bed_contact && band.top_layer + 1 == patch.band.bottom_layer) {
            append_round_beads(paths, support, &bounds);
        } else if (band.bottom_layer <= patch.band.top_layer && patch.band.bottom_layer <= band.top_layer) {
            Polygons beads;
            append_round_beads(paths, beads, &bounds);
            if (material == filament && !beads.empty())
                for (size_t i = std::max(band.bottom_layer, patch.band.bottom_layer);
                     i <= std::min(band.top_layer, patch.band.top_layer); ++i)
                    polygons_append(same_by_layer[i - patch.band.bottom_layer], beads);
            polygons_append(occupied, std::move(beads));
        }
    };
    if (plan.walls.size() != plan.wall_patches().size())
        return fill_error(plan, patch, PlanErrorCode::InvalidReference, "Local solid fill has incomplete wall outputs.");
    for (size_t i = 0; i < plan.walls.size(); ++i) {
        if (cancel) cancel();
        const auto &wall = plan.wall_patches()[i];
        const auto material = plan.regions[wall.region].nozzle.filament_id;
        collect(wall.band, material, plan.walls[i].perimeters);
        collect(wall.band, material, plan.walls[i].thin_fills);
    }
    for (size_t i = 0; i < outputs.size(); ++i) {
        if (cancel) cancel();
        collect(plan.fill_patches[i].band, plan.fill_patches[i].nozzle.filament_id, outputs[i].fills);
    }
    ExPolygons covered{gap.island};
    for (const Polygons &beads : same_by_layer)
        covered = intersection_ex(covered, union_ex(beads));
    ExPolygons remaining = diff_ex({gap.island}, covered);
    if (remaining.empty()) return std::nullopt;

    ExPolygons available = intersection_ex({gap.island}, fill_material_domain(plan, patch, gap.island, flow));
    available = diff_ex(available, union_ex(occupied));
    const ExPolygons center_support = union_ex(support);
    const auto target = object.config().gap_fill_target.value;
    const auto &config = object.printing_region(plan.regions[patch.region].source.region_id).config();
    ExtrusionPaths local = recover_ordinary_solid(patch, flow, available, gap.no_overlap, gap.angle,
        target == gftEverywhere || (target == gftTopBottom && (patch.surface.is_top() || patch.surface.is_bottom())), config.filter_out_gap_fill.value,
        cancel, patch.bed_contact ? nullptr : &center_support);
    Polygons new_beads;
    size_t path_count = 0;
    for (const auto &line : local) {
        if (!valid_paths(line, patch.band.span.height, false, path_count))
            return fill_error(plan, patch, PlanErrorCode::InvalidHeight, "Invalid local solid extrusion.");
        append_round_beads(line, new_beads);
    }
    remaining = diff_ex(remaining, union_ex(new_beads));
    const double unit = SCALING_FACTOR * SCALING_FACTOR;
    BOOST_LOG_TRIVIAL(info) << "[K3 local solid fill] object=" << object.id().id << " carrier=" << patch.id
        << " region=" << patch.region << " filament=" << filament + 1 << " z=" << patch.band.span.top_z
        << " island_mm2=" << gap.island.area() * unit << " existing_mm2=" << area(covered) * unit
        << " available_mm2=" << area(available) * unit << " mask_mm2=" << area(gap.no_overlap) * unit
        << " local_paths=" << path_count << " remaining_mm2=" << area(remaining) * unit;
    // Same-material coverage and free space are different. Another nozzle
    // may already occupy all printable space. Check both line widths on the
    // actual free mask, independently of floor availability and gap settings.
    const auto no_room = [&] {
        // Partial same-material coverage does not create free space.
        if (!local.empty() || !valid_footprint(available)) return false;
        if (has_solid_bead_space(available, flow.width())) return false;
        const double min_width = std::max<double>(flow.height(), FillConcentricInternal::minimum_bead_width(patch.nozzle.diameter));
        return min_width >= flow.width() || gap.no_overlap.empty() ||
               !has_solid_bead_space(intersection_ex(available, gap.no_overlap), min_width);
    };
    if (gap.native_top_returned_empty || no_room()) {
        if (!remaining.empty()) {
            if (!valid_footprint(remaining))
                return fill_error(plan, patch, PlanErrorCode::ObjectGeometryConflict, "Invalid uncovered solid surface.");
            const BoundingBox box = get_extents(remaining);
            BOOST_LOG_TRIVIAL(info) << (gap.native_top_returned_empty ? "[K3 native monotonic top]" : "[K3 occupied solid]")
                << " object=" << object.id().id
                << " carrier=" << patch.id << " filament=" << filament + 1 << " z=" << patch.band.span.top_z
                << " xy_min_mm=" << unscale<double>(box.min.x()) << "," << unscale<double>(box.min.y())
                << " xy_max_mm=" << unscale<double>(box.max.x()) << "," << unscale<double>(box.max.y())
                << " local_paths=" << path_count << " remaining_mm2=" << area(remaining) * unit;
            native_omissions.push_back({patch.id, patch.region, filament, patch.band, flow.spacing(), std::move(remaining)});
        }
    } else if ((covered.empty() && local.empty()) ||
               !record_solid_gap(patch, gap.island, std::move(remaining), flow.spacing(),
                                 !local.empty(), omissions)) {
        return fill_error(plan, patch, PlanErrorCode::MissingPath,
            "Ordinary solid fill left an uncovered island after local path generation.");
    }
    outputs[gap.carrier].fills.append(std::move(local));
    return std::nullopt;
}

// A band can expose an internal solid when the independent sparse fill below
// ends on a different fine layer. Only request a floor at this particular
// stroke if the fine source contains both roles at the same XY position.
static bool internal_solid_over_sparse(const ModelWallPlan &plan, const ModelFillPatch &patch,
                                       const Polylines &lines)
{
    if (patch.surface.surface_type != stBottomBridge || patch.band.bottom_layer == 0) return false;
    const size_t floor = patch.band.bottom_layer - 1;
    const auto &fine = plan.fine_surfaces[patch.region];
    const bool crosses_floor = std::any_of(plan.fill_bands.begin(), plan.fill_bands.end(), [&](const ModelFillBand &band) {
        return band.region == patch.region && !band.includes_solid && band.wall_patch_id == 0 &&
               (band.nozzle.filament_id != patch.nozzle.filament_id || plan.regions[patch.region].config.infill_combination.value) &&
               band.band.bottom_layer <= floor && floor < band.band.top_layer;
    });
    if (!crosses_floor) return false;
    Polylines over_sparse;
    for (const Surface &source : fine[floor].surfaces.surfaces)
        if (source.surface_type == stInternal)
            append(over_sparse, intersection_pl(lines, source.expolygon));
    if (over_sparse.empty()) return false;
    for (size_t i = patch.band.bottom_layer; i <= patch.band.top_layer; ++i)
        for (const Surface &source : fine[i].surfaces.surfaces)
            if (source.surface_type == stInternalSolid && !intersection_pl(over_sparse, source.expolygon).empty())
                return true;
    return false;
}

// Retry only a complete, isolated patch. A merged island cannot be assigned
// a different cross-section without also changing its neighboring patches.
static size_t missing_round_bridge_member(const NativeFillGroup &group, const ModelWallPlan &plan,
                                          const ExPolygon &island, const Flow &flow)
{
    const ModelFillPatch &patch = plan.fill_patches[group.members.front()];
    if (!patch.surface.is_internal_bridge() || patch.band.bottom_layer == 0 ||
        flow.height() <= patch.band.span.height + EPSILON ||
        solid_island_admits_bead(island, 2. * flow.spacing()))
        return invalid_index;

    if (group.members.size() == 1) return group.members.front();
    for (size_t member : group.members) {
        const ExPolygon &area = plan.fill_patches[member].surface.expolygon;
        if (diff_ex({island}, {area}).empty() && diff_ex({area}, {island}).empty())
            return member;
    }
    return invalid_index;
}

// Keep the existing paths on a round member if the original carrier itself
// needs a thin retry. Only the missed members will be generated again.
static void detach_missing_bridges(const NativeFillGroup &group, const std::vector<size_t> &missing,
                                   std::vector<ModelFillOutput> &outputs)
{
    const size_t first = group.members.front();
    const auto retained = [&](size_t i) { return std::find(missing.begin(), missing.end(), i) == missing.end(); };
    if (retained(first)) return;
    const auto next = std::find_if(group.members.begin(), group.members.end(), retained);
    if (next == group.members.end()) return;
    outputs[*next].fills = std::move(outputs[first].fills);
    for (size_t member : group.members)
        outputs[member].fill_carrier_patch_id = outputs[*next].patch_id;
}

// Reuse native thin flow, centered scans and the deposited-anchor checks.
// This runs after parallel generation so that no worker sees a partial regroup.
template<class GenerateGroup, class GroupResult>
static ValidationResult retry_missing_round_bridges(PrintObject &object, const ModelWallPlan &plan,
    const NativeFillGroup &group, GroupResult &result, std::vector<ResolvedFill> &resolved,
    std::vector<ModelFillOutput> &outputs, const GenerateGroup &generate_group)
{
    detach_missing_bridges(group, result.missing_round, outputs);
    for (size_t member : result.missing_round) {
        const ModelFillPatch &patch = plan.fill_patches[member];
        const auto &region = plan.regions[patch.region];
        const PrintRegion &target = object.printing_region(region.source.region_id);
        const double height = patch.band.span.height;
        Flow flow = target.flow(object, frSolidInfill, height, false);
        if (!valid_flow(flow) || !apply_thin_bridge_flow(flow, height, target.config().bridge_flow.value) || !valid_flow(flow))
            return fill_error(plan, patch, PlanErrorCode::InvalidHeight, "Invalid thin internal bridge retry flow.");
        resolved[member] = {flow, flow.spacing(), flow.width(), resolved[member].pattern, ModelFillCrossSection::ThinBridge};
        GroupResult retry;
        if (auto error = generate_group(NativeFillGroup{{member}}, retry))
            return error;
        if (retry.bridge_retries.empty()) {
            auto &fills = outputs[member].fills;
            if (intersection_pl(fills.as_polylines(), patch.surface.expolygon).empty())
                return fill_error(plan, patch, PlanErrorCode::ObjectGeometryConflict, "Thin internal bridge retry missed its island.");
            result.bridge_retries.push_back({member, patch.surface.expolygon, std::move(fills), false});
        } else {
            append(result.bridge_retries, std::move(retry.bridge_retries));
        }
    }
    return std::nullopt;
}

ValidationResult generate_infill(PrintObject &object, ModelWallPlan &plan,
                                 const std::function<void()> &cancel)
{
    return generate_infill(object, plan, cancel, nullptr);
}

ValidationResult generate_infill(PrintObject &object, ModelWallPlan &plan,
    const std::function<void()> &cancel, SparseFillFloors *missing_floors)
{
    using Clock = std::chrono::steady_clock;
    const auto started = Clock::now();
    const auto check_cancel = [&cancel]() {
        if (cancel)
            cancel();
    };
    check_cancel();
    if (auto failure = validate_model_wall_plan_source(object, plan))
        return failure;
    if (auto failure = validate_layer_grid(plan.grid))
        return failure;
    if (plan.slice_z.size() != plan.grid.print_z.size())
        return PlanError {PlanErrorCode::InvalidGrid, "Fill source sampling does not match its grid."};

    const PrintConfig &print_config = object.print()->config();
    const size_t count = plan.grid.print_z.size();
    if (plan.fine_surfaces.size() != plan.regions.size())
        return PlanError {PlanErrorCode::InvalidGrid, "Native fill has no complete region context."};
    for (size_t r = 0; r < plan.regions.size(); ++r) {
        if (plan.fine_surfaces[r].size() != count ||
            plan.regions[r].source.object_id != object.id().id ||
            plan.regions[r].source.region_id >= object.num_printing_regions())
            return PlanError {PlanErrorCode::InvalidGrid, "Native fill context does not match its object/grid."};
    }
    for (const ModelWallPatch &patch : plan.wall_patches())
        if (patch.region >= plan.regions.size() || patch.band.bottom_layer > patch.band.top_layer ||
            patch.band.top_layer >= count)
            return PlanError {PlanErrorCode::InvalidReference, "Native fill has an invalid settled wall domain."};
    std::unordered_map<PlanId, const ModelFillBand *> domains;
    for (const ModelFillBand &domain : plan.fill_bands)
        if (domain.id == 0 || !domains.emplace(domain.id, &domain).second)
            return PlanError {PlanErrorCode::DuplicateId, "Native fill domain IDs must be nonzero and unique."};
    std::vector<ModelFillOutput> outputs(plan.fill_patches.size());
    std::vector<ResolvedFill> resolved(plan.fill_patches.size());
    std::vector<NativeFillGroup> groups;
    std::vector<std::vector<size_t>> groups_by_layer(count);
    std::map<std::pair<size_t, size_t>, std::vector<size_t>> groups_by_layer_region;
    std::unordered_set<PlanId> ids;
    for (size_t patch_index = 0; patch_index < plan.fill_patches.size(); ++patch_index) {
        check_cancel();
        const ModelFillPatch &patch = plan.fill_patches[patch_index];
        if (patch.id == 0 || !ids.insert(patch.id).second)
            return fill_error(plan, patch, PlanErrorCode::DuplicateId, "Fill task IDs must be nonzero and unique.");
        if (patch.region >= plan.regions.size())
            return fill_error(plan, patch, PlanErrorCode::InvalidReference, "Fill task has no effective region.");
        const auto domain = domains.find(patch.fill_band_id);
        if (domain == domains.end() || domain->second->region != patch.region ||
            domain->second->band.bottom_layer != patch.band.bottom_layer ||
            domain->second->band.top_layer != patch.band.top_layer ||
            domain->second->nozzle.filament_id != patch.nozzle.filament_id)
            return fill_error(plan, patch, PlanErrorCode::InvalidReference, "Native fill task lost its settled material domain.");
        const ModelRegionGeometry &region = plan.regions[patch.region];
        if (region.source.object_id != object.id().id || region.source.region_id >= object.num_printing_regions())
            return fill_error(plan, patch, PlanErrorCode::InvalidReference, "Fill region does not belong to this object.");
        if (auto failure = validate_fill_patch_height(plan, patch))
            return failure;
        if (patch.band.top_layer >= plan.slice_z.size() || patch.surface.expolygon.empty() ||
            patch.surface.area() <= 0. ||
            patch.surface.surface_type == stInternalVoid || patch.surface.surface_type == stPerimeter ||
            patch.surface.surface_type < stTop || patch.surface.surface_type >= stCount)
            return fill_error(plan, patch, PlanErrorCode::InvalidReference, "Fill task has no printable typed surface.");
        if (patch.bed_contact != (patch.band.bottom_layer == 0 && std::abs(plan.grid.bottom_z) <= EPSILON))
            return fill_error(plan, patch, PlanErrorCode::InvalidBand, "Fill bed contact differs from its actual floor.");
        if (region.effective.size() != plan.grid.print_z.size() || region.active.size() != plan.grid.print_z.size())
            return fill_error(plan, patch, PlanErrorCode::InvalidGrid, "Fill region geometry does not match its source grid.");
        for (size_t i = patch.band.bottom_layer; i <= patch.band.top_layer; ++i) {
            check_cancel();
            if (!region.active[i])
                return fill_error(plan, patch, PlanErrorCode::InvalidReference, "Fill task crosses an inactive material region.");
        }
        const PrintRegion &target = object.printing_region(region.source.region_id);
        if (!target.config().diff(region.config).empty())
            return fill_error(plan, patch, PlanErrorCode::StalePlan, "Fill region configuration changed after planning.");
        const FlowRole role = flow_role(patch.surface);
        if (target.extruder(role) == 0 || target.extruder(role) - 1 != patch.nozzle.filament_id)
            return fill_error(plan, patch, PlanErrorCode::InvalidMapping, "Fill task does not use its role's material.");
        if (auto failure = validate_nozzle_assignment(print_config, patch.nozzle)) {
            failure->task_id = patch.id;
            failure->region = region.source;
            failure->print_z = patch.band.span.top_z;
            failure->filament_id = patch.nozzle.filament_id;
            return failure;
        }

        try {
            const PrintRegionConfig &config = target.config();
            const bool surface_bridge = !patch.bed_contact && patch.surface.is_bridge();
            const InfillPattern pattern = native_pattern(patch.surface, config, surface_bridge);
            if (!supports_native_fill_pattern(config, pattern, role == frInfill))
                return fill_error(plan, patch, PlanErrorCode::UnsupportedMode,
                    "This fill pattern requires object-wide data unavailable in the detached fill plan.");
            if ((pattern == ipAdaptiveCubic && !plan.fill_trees.adaptive) ||
                (pattern == ipSupportCubic && !plan.fill_trees.support))
                return fill_error(plan, patch, PlanErrorCode::InvalidReference,
                    "The sparse cubic fill task has no matching octree from bridge analysis.");
            if (pattern == ipLightning && (!plan.fill_trees.lightning || plan.fill_trees.lightning->layer_count() != count))
                return fill_error(plan, patch, PlanErrorCode::InvalidReference,
                    "The lightning fill task has no matching fine-layer trees from bridge analysis.");

            const bool bridge = surface_bridge || Fill::use_bridge_flow(pattern);
            const double ratio = bridge ? config.bridge_flow.value : 1.;
            if (!std::isfinite(ratio) || ratio <= 0.)
                return fill_error(plan, patch, PlanErrorCode::InvalidHeight, "Bridge flow ratio must be finite and positive.");
            const bool thick = patch.surface.is_internal_bridge() ?
                object.config().thick_internal_bridges.value : object.config().thick_bridges.value;
            const double diameter = std::sqrt(ratio) * patch.nozzle.diameter;
            const bool round_bridge = surface_bridge && thick && patch.allow_round_bridge &&
                                      diameter >= patch.band.span.height - EPSILON;
            // The planner owns the below-band envelope/anchor check. Preserve
            // actual round height independently of the required band coverage.
            Flow flow = round_bridge ? Flow::bridging_flow(float(diameter), float(patch.nozzle.diameter)) :
                target.flow(object, role, patch.band.span.height, patch.bed_contact);
            if (!valid_flow(flow))
                return fill_error(plan, patch, PlanErrorCode::InvalidHeight,
                    "Fill width and Flow cannot represent the planned band thickness.");
            ModelFillCrossSection cross_section = round_bridge ? ModelFillCrossSection::RoundBridge :
                                                                ModelFillCrossSection::Ordinary;
            if (bridge && !round_bridge) {
                if (!apply_thin_bridge_flow(flow, patch.band.span.height, ratio))
                    return fill_error(plan, patch, PlanErrorCode::InvalidHeight,
                        "Thin bridge flow cannot preserve the planned fill thickness.");
                cross_section = ModelFillCrossSection::ThinBridge;
            }
            if (!valid_flow(flow))
                return fill_error(plan, patch, PlanErrorCode::InvalidHeight, "Resolved fill Flow is invalid.");

            // Sparse lines stay aligned across bands using the nominal XY dimensions.
            // Extrusion uses the validated flow at the actual band height.
            const Flow sparse_reference = patch.surface.is_solid() ? flow :
                target.flow(object, frInfill, object.config().layer_height, false);
            const float sparse_spacing = sparse_reference.spacing();
            const float sparse_line_width = sparse_reference.width();
            if (!std::isfinite(sparse_spacing) || sparse_spacing <= 0.f ||
                !std::isfinite(sparse_line_width) || sparse_line_width <= 0.f)
                return fill_error(plan, patch, PlanErrorCode::InvalidHeight,
                    "Nominal sparse fill spacing and line width must be finite and positive.");
            resolved[patch_index] = {flow, sparse_spacing, sparse_line_width, pattern, cross_section};
            auto &candidates = groups_by_layer_region[{patch.band.top_layer, patch.region}];
            size_t group_index = invalid_index;
            for (size_t candidate : candidates) {
                const size_t first = groups[candidate].members.front();
                if (same_native_group(plan.fill_patches[first], resolved[first], patch, resolved[patch_index])) {
                    group_index = candidate;
                    break;
                }
            }
            if (group_index == invalid_index) {
                group_index = groups.size();
                groups.emplace_back();
                candidates.push_back(group_index);
                groups_by_layer[patch.band.top_layer].push_back(group_index);
            }
            groups[group_index].members.push_back(patch_index);
        } catch (const FlowError &error) {
            PlanError failure = fill_error(plan, patch, PlanErrorCode::InvalidHeight, "Cannot construct fill Flow: ");
            failure.message += error.what();
            return failure;
        } catch (const InvalidArgument &error) {
            PlanError failure = fill_error(plan, patch, PlanErrorCode::InvalidHeight, "Native fill rejected its actual Flow: ");
            failure.message += error.what();
            return failure;
        }
    }

    if (auto failure = validate_settled_model_geometry(plan)) return failure;
    const auto context_started = Clock::now();
    auto context = make_fill_context(object, plan, cancel);
    // Native groups need not arrive bottom-up. Check retry anchors once all
    // normal paths exist, before publishing any output to the plan.
    struct BridgeRetry {
        size_t carrier;
        ExPolygon island;
        ExtrusionEntityCollection fills;
        bool narrow_scan;
        std::optional<ExtrusionPath> search_axis;
    };
    struct GroupResult {
        std::vector<BridgeRetry> bridge_retries;
        std::vector<size_t> missing_round;
        std::vector<NarrowSolidGap> solid_gaps;
        ValidationResult failure;
        bool empty_sparse = false;
        bool empty_solid = false;
    };
    std::vector<GroupResult> results(groups.size());
    const auto generate_group = [&](const NativeFillGroup &group, GroupResult &result) -> ValidationResult {
        check_cancel();
        const size_t first = group.members.front();
        const ModelFillPatch &patch = plan.fill_patches[first];
        const ResolvedFill &parameters = resolved[first];
        const Flow &flow = parameters.flow;
        for (size_t member : group.members) {
            ModelFillOutput &output = outputs[member];
            output.patch_id = plan.fill_patches[member].id;
            output.fill_carrier_patch_id = patch.id;
            output.actual_height = flow.height();
            output.cross_section = parameters.cross_section;
        }
        try {
            FillLayer layer(object, patch.band.top_layer, flow.height(), patch.band.span.top_z,
                            plan.slice_z[patch.band.top_layer]);
            const FillLayer &reference = *context[patch.band.top_layer];
            layer.lower_layer = patch.band.bottom_layer == 0 ? nullptr : context[patch.band.bottom_layer - 1].get();
            layer.upper_layer = patch.band.top_layer + 1 == count ? nullptr : context[patch.band.top_layer + 1].get();
            layer.lslices = reference.lslices;
            layer.lslices_bboxes = reference.lslices_bboxes;
            for (size_t r = 0; r < plan.regions.size(); ++r) {
                const LayerRegion &source = *reference.get_region(int(r));
                LayerRegion *target = layer.add_region(&source.region());
                target->slices = source.slices;
                target->raw_slices = source.raw_slices;
                // Other printable roles belong to other Flow groups. Only
                // authored voids are context, never another role as fake void.
                for (const Surface &surface : source.fill_surfaces.surfaces)
                    if (surface.surface_type == stInternalVoid) target->fill_surfaces.surfaces.push_back(surface);
            }
            LayerRegion *scratch = layer.get_region(int(patch.region));
            ExPolygons group_area, no_overlap;
            for (size_t member : group.members) {
                const ModelFillPatch &item = plan.fill_patches[member];
                Surface surface = item.surface;
                surface.thickness = flow.height();
                surface.thickness_layers = static_cast<unsigned short>(std::min<size_t>(
                    item.band.top_layer - item.band.bottom_layer + 1, std::numeric_limits<unsigned short>::max()));
                scratch->fill_surfaces.surfaces.push_back(std::move(surface));
                group_area.push_back(item.surface.expolygon);
                no_overlap.insert(no_overlap.end(), item.no_overlap.begin(), item.no_overlap.end());
            }
            if (group_area.size() > 1) group_area = union_ex(group_area);
            scratch->fill_expolygons = group_area;
            scratch->fill_no_overlap_expolygons = no_overlap.size() > 1 ? union_ex(no_overlap) : std::move(no_overlap);
            ExPolygons empty_monotonic_tops, failed_surfaces;
            NativeFillContext native;
            native.failed_surfaces = &failed_surfaces;
            native.empty_monotonic_tops = &empty_monotonic_tops;
            native.flow = flow;
            native.bed_contact = patch.bed_contact;
            native.surfaces_partitioned = true;
            native.sparse_spacing = parameters.sparse_spacing;
            native.sparse_line_width = parameters.sparse_line_width;
            native.throw_if_canceled = cancel;
            const auto make_fills = [&] {
                // The scratch layer ID is the original fine-grid band top, also used for bridge anchors.
                layer.make_fills(plan.fill_trees.adaptive.get(), plan.fill_trees.support.get(),
                                 object.center_offset(), plan.fill_trees.lightning.get(), &native);
            };
            make_fills();
            check_cancel();
            for (size_t r = 0; r < layer.region_count(); ++r)
                if (r != patch.region && !layer.get_region(int(r))->fills.entities.empty())
                    return fill_error(plan, patch, PlanErrorCode::InvalidReference,
                        "Native fill generated paths in a context-only material region.");
            const auto &path_config = plan.regions[patch.region].config;
            const size_t omitted_loops = remove_native_empty_loops(scratch->fills,
                path_config, patch.nozzle.diameter, patch.bed_contact, cancel);
            if (omitted_loops)
                BOOST_LOG_TRIVIAL(warning) << "[K3 native empty loops] object=" << object.id().id
                    << " source=fill carrier=" << patch.id << " region=" << patch.region
                    << " material=" << patch.nozzle.filament_id + 1 << " z=" << patch.band.span.top_z
                    << " height=" << flow.height() << " removed=" << omitted_loops
                    << " seam_gap_mm=" << path_config.seam_gap.get_abs_value(patch.nozzle.diameter)
                    << " action=no_execution_entity reason=native_seam_gap_consumes_loop";
            size_t path_count = 0;
            if (!valid_paths(scratch->fills, flow.height(), parameters.cross_section == ModelFillCrossSection::RoundBridge, path_count))
                return fill_error(plan, patch, PlanErrorCode::InvalidHeight,
                    "Native fill paths differ from their actual cross-section or volume.");
            if (!failed_surfaces.empty()) {
                // A successful sibling must never mask a missing printable
                // region. Only a complete, still-empty solid island can use
                // the ordinary local solid/bridge recovery below.
                const Polylines paths = scratch->fills.as_polylines();
                const double width = scale_(std::min(flow.spacing(), flow.width()));
                double skipped = 0.;
                for (const ExPolygon &face : failed_surfaces) {
                    check_cancel();
                    if (!face.is_valid() || !(face.area() > 0.)) throw InfillFailedException();
                    const bool whole_solid = patch.surface.is_solid() &&
                        std::any_of(group_area.begin(), group_area.end(), [&](const ExPolygon &island) {
                            return expolygons_match(island, face);
                        }) && solid_island_admits_bead(face, flow.spacing()) && intersection_pl(paths, face).empty();
                    if (!whole_solid) {
                        skipped += face.area();
                        if (!face.holes.empty() || !(skipped <= sub_bead_area_budget(width)) ||
                            get_extents(face).size().cast<double>().squaredNorm() >= width * width)
                            throw InfillFailedException();
                    }
                    BOOST_LOG_TRIVIAL(warning) << "[K3 native fill] failed surface object=" << object.id().id
                        << " carrier=" << patch.id << " region=" << patch.region << " z=" << patch.band.span.top_z
                        << " area_mm2=" << face.area() * SCALING_FACTOR * SCALING_FACTOR
                        << " action=" << (whole_solid ? "check_solid_island" : "sub_bead");
                }
            }
            outputs[first].fills = std::move(scratch->fills);
            if (patch.surface.is_solid()) {
                // Test connected printable islands after native grouping. A
                // sparse pattern need not cross every requested island; a solid
                // island that can admit a bead must not silently lose all paths.
                Polylines paths;
                outputs[first].fills.collect_polylines(paths);
                for (const ExPolygon &island : group_area) {
                    check_cancel();
                    if (solid_island_admits_bead(island, flow.spacing()) && intersection_pl(paths, island).empty()) {
                        // A single narrow internal bridge may fall between scan lines.
                        // For a round bead change only the phase, never its pitch or flow.
                        const bool round_bridge = parameters.cross_section == ModelFillCrossSection::RoundBridge &&
                            patch.surface.is_internal_bridge() && group.members.size() == 1 &&
                            group_area.size() == 1 && path_count == 0;
                        if (patch.surface.is_bridge() && patch.band.bottom_layer > 0 &&
                            (round_bridge || parameters.cross_section == ModelFillCrossSection::ThinBridge) &&
                            FillRectilinear::supports_centered_bridge(parameters.pattern)) {
                            // Keep the native parameters and void context. Only this
                            // missing island participates in the second scan.
                            Surfaces &surfaces = scratch->fill_surfaces.surfaces;
                            Surface retry_surface(surfaces.back(), island);
                            surfaces.erase(std::remove_if(surfaces.begin(), surfaces.end(), [](const Surface &s) {
                                return s.surface_type != stInternalVoid;
                            }), surfaces.end());
                            surfaces.push_back(std::move(retry_surface));
                            scratch->fill_expolygons = {island};
                            using BridgeScan = NativeFillContext::BridgeScan;
                            bool recovered = false;
                            // The normal offset filter can discard the last positive
                            // core. Keep it only on a missed island, with the same pitch
                            // and flow. Check the bead and both anchors before publishing.
                            for (BridgeScan scan : {BridgeScan::Centered, BridgeScan::CenteredNarrow}) {
                                native.bridge_scan = scan;
                                make_fills();
                                check_cancel();
                                size_t retry_paths = 0;
                                if (!valid_paths(scratch->fills, flow.height(), round_bridge, retry_paths))
                                    return fill_error(plan, patch, PlanErrorCode::InvalidHeight,
                                        "Retried bridge paths differ from their actual cross-section or volume.");
                                const Polylines lines = scratch->fills.as_polylines();
                                if (!retry_paths || intersection_pl(lines, island).empty())
                                    continue;
                                result.bridge_retries.push_back(BridgeRetry {
                                    first, island, std::move(scratch->fills), scan == BridgeScan::CenteredNarrow, {}});
                                path_count += retry_paths;
                                recovered = true;
                                break;
                            }
                            if (recovered)
                                continue;
                            if (!round_bridge) {
                                const auto &config = scratch->region().config();
                                const size_t thickness = patch.band.top_layer - patch.band.bottom_layer + 1;
                                const double angle = patch.surface.bridge_angle >= 0. ? patch.surface.bridge_angle :
                                    Geometry::deg2rad(config.solid_infill_direction.value) +
                                    (config.rotate_solid_infill_direction.value && (patch.band.top_layer / thickness) % 2 ? PI * 0.5 : 0.);
                                if (auto axis = bridge_search_axis(island, flow, angle, patch.surface.is_internal_bridge())) {
                                    result.bridge_retries.push_back(BridgeRetry{first, island, {}, true, std::move(axis)});
                                    continue;
                                }
                            }
                        }
                        if (parameters.cross_section == ModelFillCrossSection::RoundBridge) {
                            const size_t member = missing_round_bridge_member(group, plan, island, flow);
                            if (member != invalid_index) {
                                result.missing_round.push_back(member);
                                continue;
                            }
                        }
                        if (parameters.cross_section == ModelFillCrossSection::Ordinary && supports_local_solid_fill(patch)) {
                            const auto &config = scratch->region().config();
                            const bool rotate = config.rotate_solid_infill_direction.value &&
                                !(patch.surface.is_top() && object.config().zaa_lock_top_surface_fill_direction.value &&
                                  object.zaa_layer_uses_offset_plane(layer));
                            const auto thickness = scratch->fill_surfaces.surfaces.back().thickness_layers;
                            const double angle = Geometry::deg2rad(config.solid_infill_direction.value) +
                                (rotate && (patch.band.top_layer / thickness) % 2 ? PI * 0.5 : 0.);
                            const bool narrow = patch.surface.surface_type == stInternalSolid &&
                                plan.regions[patch.region].nozzle.filament_id == patch.nozzle.filament_id &&
                                uses_narrow_concentric(object, layer, island);
                            result.solid_gaps.push_back(NarrowSolidGap{first, island,
                                intersection_ex(scratch->fill_no_overlap_expolygons, {island}), angle, narrow,
                                !empty_monotonic_tops.empty() && diff_ex({island}, empty_monotonic_tops).empty()});
                            continue;
                        }
                        BOOST_LOG_TRIVIAL(error) << "[K3 native fill] missing solid island object=" << object.id().id
                            << " carrier=" << patch.id << " members=" << group.members.size()
                            << " region=" << patch.region << " filament=" << patch.nozzle.filament_id + 1
                            << " z=" << patch.band.span.top_z << " height=" << flow.height()
                            << " type=" << int(patch.surface.surface_type) << " pattern=" << int(parameters.pattern)
                            << " area_mm2=" << island.area() * SCALING_FACTOR * SCALING_FACTOR;
                        return fill_error(plan, patch, PlanErrorCode::ObjectGeometryConflict,
                            "Native solid fill left a printable grouped island without a path.");
                    }
                }
                result.empty_solid = path_count == 0 && result.solid_gaps.empty();
            } else if (path_count == 0) {
                result.empty_sparse = true;
            }
        } catch (const FlowError &error) {
            PlanError failure = fill_error(plan, patch, PlanErrorCode::InvalidHeight, "Cannot construct grouped fill Flow: ");
            failure.message += error.what();
            return failure;
        } catch (const InvalidArgument &error) {
            PlanError failure = fill_error(plan, patch, PlanErrorCode::InvalidHeight, "Native grouped fill rejected its actual Flow: ");
            failure.message += error.what();
            return failure;
        } catch (const InfillFailedException &error) {
            BOOST_LOG_TRIVIAL(error) << "[K3 native fill] pattern failed object=" << object.id().id
                << " carrier=" << patch.id << " members=" << group.members.size()
                << " region=" << patch.region << " z=" << patch.band.span.top_z
                << " height=" << flow.height() << " pattern=" << int(parameters.pattern) << " detail=" << error.what();
            PlanError failure = fill_error(plan, patch, PlanErrorCode::ObjectGeometryConflict, "Native grouped fill failed: ");
            failure.message += error.what();
            return failure;
        }
        return std::nullopt;
    };

    // Each group owns its scratch layer and output slots. Neighbor geometry
    // in the completed context stays read-only during native path generation.
    const auto native_started = Clock::now();
    tbb::parallel_for(tbb::blocked_range<size_t>(0, count), [&](const tbb::blocked_range<size_t> &range) {
        for (size_t layer = range.begin(); layer != range.end(); ++layer) {
            check_cancel();
            for (size_t i : groups_by_layer[layer]) {
                results[i].failure = generate_group(groups[i], results[i]);
                if (results[i].failure) break;
            }
        }
    });
    const auto recovery_started = Clock::now();
    // Restore original group order within each bottom layer. Later recoveries
    // may use an earlier bridge as deposited support or consume a shared gap budget.
    std::multimap<size_t, BridgeRetry> bridge_retries;
    std::multimap<size_t, NarrowSolidGap> solid_gaps;
    std::vector<ModelSolidInfillGap> omitted_solid_infill, native_omissions;
    size_t empty_sparse_groups = 0, empty_solid_groups = 0;
    for (size_t i = 0; i < groups.size(); ++i) {
        check_cancel();
        GroupResult &result = results[i];
        if (result.failure) return std::move(result.failure);
        if (!result.missing_round.empty()) {
            if (auto failure = retry_missing_round_bridges(object, plan, groups[i], result, resolved, outputs, generate_group))
                return failure;
        }
        const size_t bottom = plan.fill_patches[groups[i].members.front()].band.bottom_layer;
        for (auto &retry : result.bridge_retries) bridge_retries.emplace(bottom, std::move(retry));
        for (auto &gap : result.solid_gaps) solid_gaps.emplace(bottom, std::move(gap));
        empty_sparse_groups += result.empty_sparse;
        empty_solid_groups += result.empty_solid;
    }
    SparseFillFloors requested;
    ValidationResult first_missing_anchor;
    size_t support_layer = invalid_index;
    ExPolygons lower_deposition;
    for (auto &[bottom_layer, retry] : bridge_retries) {
        check_cancel();
        const ModelFillPatch &patch = plan.fill_patches[retry.carrier];
        if (support_layer != bottom_layer - 1) {
            support_layer = bottom_layer - 1;
            Polygons footprints;
            if (plan.walls.size() != plan.wall_patches().size())
                return fill_error(plan, patch, PlanErrorCode::InvalidReference, "Bridge anchor check has incomplete wall outputs.");
            for (size_t i = 0; i < plan.walls.size(); ++i) {
                check_cancel();
                if (plan.wall_patches()[i].band.top_layer != support_layer) continue;
                append_deposited_footprint(plan.walls[i].perimeters, footprints);
                append_deposited_footprint(plan.walls[i].thin_fills, footprints);
            }
            for (size_t i = 0; i < outputs.size(); ++i) {
                check_cancel();
                if (plan.fill_patches[i].band.top_layer == support_layer)
                    append_deposited_footprint(outputs[i].fills, footprints);
            }
            lower_deposition = union_ex(footprints);
        }
        const size_t carrier = retry.carrier;
        const auto anchored = [&, &pending = retry] {
            return bridge_ends_supported(pending.fills.as_polylines(), resolved[carrier].flow.width(), lower_deposition);
        };
        bool supported = anchored();
        if (resolved[carrier].cross_section == ModelFillCrossSection::RoundBridge) {
            const Flow &round = resolved[carrier].flow;
            const bool fits = bridge_fits_material(retry.fills.as_polylines(), round.width(),
                                                   fill_material_domain(plan, patch, retry.island, round, &retry.fills));
            // An unpublishable centered bead must not preclude the existing
            // thin fallback. Only isolated round bridges reach this check.
            if (!fits || !supported) {
                const NativeFillGroup single{{carrier}};
                if (missing_round_bridge_member(single, plan, retry.island, round) != invalid_index) {
                    GroupResult thin;
                    thin.missing_round.push_back(carrier);
                    if (auto error = retry_missing_round_bridges(object, plan, single, thin, resolved, outputs, generate_group))
                        return error;
                    if (thin.bridge_retries.size() != 1)
                        return fill_error(plan, patch, PlanErrorCode::ObjectGeometryConflict,
                            "Expected one pending thin bridge for the isolated island.");
                    retry = std::move(thin.bridge_retries.front());
                    supported = anchored();
                } else if (!fits) {
                    return fill_error(plan, patch, PlanErrorCode::ObjectGeometryConflict,
                        "Centered round bridge crosses its material boundary.");
                }
            }
        }
        const Flow &flow = resolved[carrier].flow;
        if (resolved[carrier].cross_section == ModelFillCrossSection::ThinBridge && (retry.narrow_scan || !supported)) {
            const ExPolygons material = fill_material_domain(plan, patch, retry.island, flow, &retry.fills);
            if (retry.narrow_scan && supported) {
                supported = fit_narrow_bridge(retry.fills, retry.island, material, flow) &&
                            bridge_ends_supported(retry.fills.as_polylines(), flow.width(), lower_deposition);
            }
            if (retry.search_axis) {
                ExtrusionEntityCollection trial;
                trial.append(*retry.search_axis);
                size_t count = 0;
                supported = place_anchored_bridge(trial, retry.island, material, lower_deposition, flow, true) &&
                            valid_paths(trial, flow.height(), false, count) && count == 1 &&
                            bridge_fits_material(trial.as_polylines(), flow.width(), material);
                if (supported) retry.fills = std::move(trial);
            } else if (!supported)
                supported = place_anchored_bridge(retry.fills, retry.island, material, lower_deposition, flow);
        }
        if (!supported) {
            if (bridge_island_filled_by_walls(plan, patch, retry.island, resolved[retry.carrier].flow.spacing(), cancel)) {
                BOOST_LOG_TRIVIAL(info) << "[K3 native fill] bridge island covered by walls object=" << object.id().id
                    << " carrier=" << patch.id << " z=" << patch.band.span.top_z;
                continue;
            }
            const Polylines lines = retry.search_axis ?
                intersection_pl(retry.search_axis->polyline, retry.island) : retry.fills.as_polylines();
            if (missing_floors && internal_solid_over_sparse(plan, patch, lines)) {
                requested[patch.region].insert(bottom_layer - 1);
                if (!first_missing_anchor)
                    first_missing_anchor = fill_error(plan, patch, PlanErrorCode::ObjectGeometryConflict,
                        "The sparse band below the internal solid ends at a different height.");
                continue;
            }
            // The native scan left this single-row island empty. A supplemental
            // line needs both material clearance and deposited endpoints. If
            // neither fitting nor moving it worked, keep the original result
            // for this island without publishing a floating line.
            if (resolved[carrier].cross_section == ModelFillCrossSection::ThinBridge &&
                !solid_island_admits_bead(retry.island, 2. * flow.spacing()) &&
                valid_footprint({retry.island})) {
                if (retry.search_axis || lines.size() == 1) {
                    native_omissions.push_back({patch.id, patch.region, patch.nozzle.filament_id,
                                                patch.band, flow.spacing(), {retry.island}});
                    BOOST_LOG_TRIVIAL(info) << "[K3 native fill] omitted unplaceable bridge line object=" << object.id().id
                        << " carrier=" << patch.id << " z=" << patch.band.span.top_z
                        << " length_mm=" << (retry.search_axis ? 0. : unscale_(lines.front().length()))
                        << " island_mm2=" << retry.island.area() * SCALING_FACTOR * SCALING_FACTOR;
                    continue;
                }
            }
            BOOST_LOG_TRIVIAL(error) << "[K3 native fill] centered bridge lacks end support object=" << object.id().id
                << " carrier=" << patch.id << " z=" << patch.band.span.top_z;
            return fill_error(plan, patch, PlanErrorCode::ObjectGeometryConflict,
                "Retried bridge fill has no deposited support at one or both ends.");
        }
        outputs[retry.carrier].fills.append(std::move(retry.fills.entities));
        BOOST_LOG_TRIVIAL(info) << "[K3 native fill] centered bridge anchored object=" << object.id().id
            << " carrier=" << patch.id << " z=" << patch.band.span.top_z << " from_axis=" << bool(retry.search_axis);
    }
    const auto log_native_fill = [&](const char *tag) {
        BOOST_LOG_TRIVIAL(info) << tag << " object=" << object.id().id
            << " patches=" << plan.fill_patches.size() << " native_groups=" << groups.size()
            << " context_layers=" << context.size() << " empty_sparse_groups=" << empty_sparse_groups
            << " empty_subwidth_solid_groups=" << empty_solid_groups
            << " prepare_ms=" << std::chrono::duration<double, std::milli>(context_started - started).count()
            << " context_ms=" << std::chrono::duration<double, std::milli>(native_started - context_started).count()
            << " native_layers_ms=" << std::chrono::duration<double, std::milli>(recovery_started - native_started).count()
            << " recovery_ms=" << std::chrono::duration<double, std::milli>(Clock::now() - recovery_started).count();
    };
    if (first_missing_anchor) {
        log_native_fill("[K3 native fill replan]");
        *missing_floors = std::move(requested);
        return first_missing_anchor;
    }
    for (const auto &entry : solid_gaps) {
        check_cancel();
        const NarrowSolidGap &gap = entry.second;
        const ModelFillPatch &patch = plan.fill_patches[gap.carrier];
        const Flow &flow = resolved[gap.carrier].flow;
        if (gap.narrow_concentric && !gap.no_overlap.empty()) {
            auto line = recover_narrow_solid(object, plan, gap, flow, outputs, cancel);
            if (line) {
                size_t count = 0;
                if (!valid_paths(*line, patch.band.span.height, false, count))
                    return fill_error(plan, patch, PlanErrorCode::InvalidHeight, "Invalid narrow solid extrusion.");
                outputs[gap.carrier].fills.append(std::move(*line));
                continue;
            }
        }
        if (auto failure = finish_ordinary_solid(object, plan, gap, flow, outputs,
                omitted_solid_infill, native_omissions, cancel))
            return failure;
    }
    log_native_fill("[K3 native fill]");
    check_cancel();
    plan.fills = std::move(outputs);
    append(omitted_solid_infill, std::move(native_omissions));
    plan.omitted_solid_infill = std::move(omitted_solid_infill);
    return std::nullopt;
}

} // namespace Slic3r::MultiDiameter::ModelPlanning
