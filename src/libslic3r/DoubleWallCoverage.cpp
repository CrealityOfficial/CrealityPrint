#include "DoubleWallCoverage.hpp"
#include "AABBTreeLines.hpp"
#include "ClipperUtils.hpp"
#include "DoubleWallValidation.hpp"
#include "ExtrusionEntityCollection.hpp"
#include "Layer.hpp"
#include "ModelObject.hpp"
#include "Print.hpp"
#include <algorithm>
#include <cmath>
#include <map>

namespace Slic3r {
namespace {
struct WallPaths {
    Polylines outer;
    std::vector<Linef> inner;
};
void append_lines_mm(const Polyline &polyline, std::vector<Linef> &lines)
{
    for (size_t i = 1; i < polyline.points.size(); ++i)
        if (polyline.points[i - 1] != polyline.points[i])
            lines.emplace_back(polyline.points[i - 1].cast<double>() * SCALING_FACTOR,
                               polyline.points[i].cast<double>() * SCALING_FACTOR);
}
void collect_wall_paths(const ExtrusionEntity &entity, int inherited_depth, WallPaths &out)
{
    const int depth = entity.inset_idx >= 0 ? entity.inset_idx : inherited_depth;
    if (const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(&entity)) {
        for (const ExtrusionEntity *child : collection->entities)
            collect_wall_paths(*child, depth, out);
        return;
    }
    // Overhang roles may differ from the containing loop's actual wall depth.
    if (!is_perimeter(entity.role()))
        return;
    const int wall_depth = depth >= 0 ? depth : (entity.role() == erExternalPerimeter ? 0 : 1);
    Polyline polyline = entity.as_polyline();
    if (wall_depth == 0)
        out.outer.emplace_back(std::move(polyline));
    else
        append_lines_mm(polyline, out.inner);
}

void stitch_open_outer_paths(Polylines &paths)
{
    // Classic thin walls are separate ExtrusionPaths at each width change.
    // Preserve their continuous length without joining gaps or choosing a
    // continuation at a branch. Existing loops remain independent.
    using Endpoint = std::pair<coord_t, coord_t>;
    const auto endpoint = [](const Point &point) { return Endpoint(point.x(), point.y()); };
    std::map<Endpoint, std::vector<size_t>> incident;
    for (size_t i = 0; i < paths.size(); ++i) {
        const Points &points = paths[i].points;
        if (points.size() < 2 || points.front() == points.back())
            continue;
        incident[endpoint(points.front())].push_back(i);
        incident[endpoint(points.back())].push_back(i);
    }

    Polylines stitched;
    stitched.reserve(paths.size());
    std::vector<bool> visited(paths.size(), false);
    const auto append_chain = [&](size_t first, bool reverse) {
        Polyline chain = std::move(paths[first]);
        visited[first] = true;
        if (reverse)
            chain.reverse();
        while (chain.points.size() > 1 && chain.points.front() != chain.points.back()) {
            const auto found = incident.find(endpoint(chain.points.back()));
            if (found == incident.end() || found->second.size() != 2)
                break;
            const auto next = std::find_if(found->second.begin(), found->second.end(),
                [&](size_t idx) { return !visited[idx]; });
            if (next == found->second.end())
                break;
            Polyline &continuation = paths[*next];
            if (continuation.points.back() == chain.points.back())
                continuation.reverse();
            chain.points.insert(chain.points.end(), continuation.points.begin() + 1, continuation.points.end());
            visited[*next] = true;
        }
        stitched.emplace_back(std::move(chain));
    };

    // Begin at chain ends; starting in the middle would leave one half as a
    // separate short run. Closed inputs do not enter the endpoint graph.
    for (size_t i = 0; i < paths.size(); ++i) {
        if (visited[i])
            continue;
        const Points &points = paths[i].points;
        if (points.size() < 2 || points.front() == points.back()) {
            append_chain(i, false);
        } else if (incident.at(endpoint(points.front())).size() != 2) {
            append_chain(i, false);
        } else if (incident.at(endpoint(points.back())).size() != 2) {
            append_chain(i, true);
        }
    }
    // Any remaining components are cycles of open paths.
    for (size_t i = 0; i < paths.size(); ++i)
        if (!visited[i])
            append_chain(i, false);
    paths = std::move(stitched);
}

double outer_inner_spacing(const LayerRegion &region)
{
    const PrintRegionConfig &config = region.region().config();
    const Flow outer = region.flow(frExternalPerimeter);
    const Flow inner = region.flow(frPerimeter);
    const bool precise = config.precise_outer_wall && config.wall_sequence == WallSequence::InnerOuter;
    double spacing = 0.5 * (precise ? outer.width() + inner.width() : outer.spacing() + inner.spacing());
    const double requested = config.wall_wall_overlap.value;
    if (std::isfinite(requested) && requested > 0.)
        spacing -= std::min({requested, 0.2, 0.5 * double(std::min(outer.spacing(), inner.spacing()))});
    return spacing;
}
} // namespace

bool has_unsupported_double_wall_sections(
    const ExtrusionEntityCollection &perimeters, const ExPolygons &material_domain,
    double outer_inner_spacing_mm, double minimum_run_mm, const std::function<void()> &cancel,
    const ExPolygons &ignored_regions)
{
    if (!std::isfinite(outer_inner_spacing_mm) || outer_inner_spacing_mm <= 0. ||
        !std::isfinite(minimum_run_mm) || minimum_run_mm <= 0. || material_domain.empty())
        return false;
    WallPaths paths;
    collect_wall_paths(perimeters, -1, paths);
    if (paths.outer.empty())
        return false;
    if (!ignored_regions.empty())
        paths.outer = diff_pl(paths.outer, ignored_regions);
    stitch_open_outer_paths(paths.outer);
    // A nearby inner wall across a void or on another island cannot back this
    // external wall. The segment between both paths must stay in the material.
    std::vector<Linef> boundaries;
    for (const ExPolygon &domain : material_domain) {
        append_lines_mm(domain.contour.split_at_first_point(), boundaries);
        for (const Polygon &hole : domain.holes)
            append_lines_mm(hole.split_at_first_point(), boundaries);
    }
    const auto boundary_tree = AABBTreeLines::build_aabb_tree_over_indexed_lines(boundaries);
    const auto inner_tree = AABBTreeLines::build_aabb_tree_over_indexed_lines(paths.inner);
    // Allow corner rounding without accepting an inner wall several beads away.
    // This geometry check deliberately does not use optical thickness scaling.
    const double max_distance = outer_inner_spacing_mm + std::max(0.05, 0.25 * outer_inner_spacing_mm);
    const double max_distance_squared = max_distance * max_distance;
    const double sample_step = std::min({0.25, 0.5 * outer_inner_spacing_mm, minimum_run_mm / 4.});
    size_t samples = 0;
    const auto backed_by_inner_wall = [&](const Vec2d &point) {
        if (paths.inner.empty())
            return false;
        const auto candidates = AABBTreeLines::all_lines_in_radius(
            paths.inner, inner_tree, point, max_distance_squared);
        for (size_t idx : candidates) {
            Vec2d nearest;
            const double distance_squared = line_alg::distance_to_squared(paths.inner[idx], point, &nearest);
            if (distance_squared < 1e-12)
                continue;
            if (AABBTreeLines::get_intersections_with_line<false, Vec2d>(
                    boundaries, boundary_tree, Linef(point, nearest)).empty())
                return true;
        }
        return false;
    };
    for (const Polyline &outer : paths.outer) {
        double missing_run = 0.;
        double missing_prefix = 0.;
        bool prefix = true;
        for (size_t i = 1; i < outer.points.size(); ++i) {
            const Vec2d a = outer.points[i - 1].cast<double>() * SCALING_FACTOR;
            const Vec2d delta = (outer.points[i] - outer.points[i - 1]).cast<double>() * SCALING_FACTOR;
            const double length = delta.norm();
            if (length <= 0.)
                continue;
            const size_t count = std::max<size_t>(1, size_t(std::ceil(length / sample_step)));
            const double segment_length = length / double(count);
            for (size_t j = 0; j < count; ++j) {
                if ((samples++ & 1023u) == 0 && cancel)
                    cancel();
                const Vec2d point = a + delta * ((double(j) + 0.5) / double(count));
                if (backed_by_inner_wall(point)) {
                    prefix = false;
                    missing_run = 0.;
                } else {
                    missing_run += segment_length;
                    if (prefix)
                        missing_prefix += segment_length;
                    if (missing_run + 1e-9 >= minimum_run_mm)
                        return true;
                }
            }
        }
        // Join a missing run across a closed-loop seam, never across islands.
        if (!prefix && outer.points.size() > 2 && outer.points.front() == outer.points.back() &&
            missing_run + missing_prefix + 1e-9 >= minimum_run_mm)
            return true;
    }
    return false;
}

std::vector<DoubleWallCoverageWarning> collect_double_wall_coverage_warnings(const Print &print)
{
    std::vector<DoubleWallCoverageWarning> warnings;
    const MixedFilamentManager &manager = print.mixed_filament_manager();
    const size_t physical_count = print.config().filament_diameter.size();
    if (!has_public_double_wall_filament(physical_count, manager))
        return warnings;
    const auto cancel = [&print] { if (print.canceled()) throw CanceledException(); };
    for (const PrintObject *object : print.objects()) {
        cancel();
        DoubleWallCoverageWarning warning;
        warning.object_id = object->model_object()->id();
        warning.object_name = object->model_object()->name;
        size_t layer_number = 0;
        for (const Layer *layer : object->layers()) {
            cancel();
            ++layer_number;
            bool affected = false;
            // Compatible regions share paths on just one member. Keep all of
            // their footprints when checking the recipe's material boundaries.
            std::map<unsigned int, LayerRegionPtrs> groups;
            for (LayerRegion *region : layer->regions()) {
                const unsigned int id = region->region().config().wall_filament.value;
                const MixedFilament *recipe = manager.mixed_filament_from_id(id, physical_count);
                if (recipe == nullptr || recipe->internal || !recipe->is_available(physical_count) ||
                    !recipe->has_inner_wall_overrides())
                    continue;
                groups[id].push_back(region);
            }
            for (const auto &group : groups) {
                ExPolygons domains;
                for (const LayerRegion *region : group.second) {
                    if (!region->raw_slices.empty())
                        append(domains, region->raw_slices);
                    else
                        append(domains, to_expolygons(region->slices.surfaces));
                }
                domains = union_ex(domains);
                for (const LayerRegion *region : group.second) {
                    if (region->perimeters.empty())
                        continue;
                    const PrintRegionConfig &config = region->region().config();
                    // Match the perimeter generator's first/last-layer rules.
                    // A local top surface is excluded by its recorded footprint,
                    // never by skipping the whole layer or enabling option alone.
                    if ((config.only_one_wall_first_layer && layer->id() == 0) ||
                        (config.only_one_wall_top && layer->upper_layer == nullptr))
                        continue;
                    if (has_unsupported_double_wall_sections(
                            region->perimeters, domains, outer_inner_spacing(*region), 1.0, cancel,
                            region->single_wall_top_regions))
                        affected = true;
                }
            }
            if (affected) {
                if (warning.affected_layers++ == 0) {
                    warning.first_layer = layer_number;
                    warning.first_print_z = layer->print_z;
                }
                warning.last_layer = layer_number;
                warning.last_print_z = layer->print_z;
            }
        }
        if (warning.affected_layers > 0)
            warnings.emplace_back(std::move(warning));
    }
    return warnings;
}
} // namespace Slic3r
