#include "MultiDiameterModel.hpp"

#include "ClipperUtils.hpp"
#include "Layer.hpp"
#include "PerimeterGenerator.hpp"
#include "Print.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <boost/log/trivial.hpp>
#include <tbb/parallel_for.h>

namespace Slic3r::MultiDiameter {

// Native chains can become disconnected when an overhang or a clipped
// island disappears. Keep each continuous run in its original order, as
// PerimeterGenerator does for open contours. Never extrude across a gap.
static bool split_disconnected_runs(ExtrusionEntityCollection &paths, size_t index,
                                    const ExtrusionPaths &parts, bool loop)
{
    if (parts.empty() || (parts.size() == 1 && !loop)) return false;
    bool broken = false;
    const Point *end = nullptr;
    for (const ExtrusionPath &part : parts) {
        if (part.polyline.points.size() < 2 || part.has_path3() || !part.polyline.fitting_result.empty()) return false;
        if (end && *end != part.first_point()) broken = true;
        end = &part.last_point();
    }
    if (!broken && (!loop || *end == parts.front().first_point())) return false;

    const auto source = paths.support_flush_source(index);
    ExtrusionEntityCollection runs;
    runs.no_sort = true;
    for (size_t first = 0; first < parts.size();) {
        size_t last = first + 1;
        while (last < parts.size() && parts[last - 1].last_point() == parts[last].first_point()) ++last;
        ExtrusionMultiPath run;
        run.paths.assign(parts.begin() + first, parts.begin() + last);
        if (std::all_of(run.paths.begin(), run.paths.end(),
                [](const ExtrusionPath &path) { return path.is_force_no_extrusion(); })) return false;
        run.set_reverse(); // Preserve traversal direction.
        run.set_customize_flag(paths.entities[index]->get_customize_flag());
        runs.append(std::move(run));
        first = last;
    }
    if (source != SupportFlushPathSource::Unknown) runs.set_support_flush_source(0, runs.size(), source);
    BOOST_LOG_TRIVIAL(info) << "[K3 native split] loop=" << loop << " paths=" << parts.size() << " runs=" << runs.size();
    paths.replace(index, runs);
    if (source != SupportFlushPathSource::Unknown) paths.set_support_flush_source(index, index + 1, source);
    return true;
}

size_t remove_native_empty_loops(ExtrusionEntityCollection &paths,
    const PrintRegionConfig &config, double nozzle_diameter, bool bed_contact,
    const std::function<void()> &cancel)
{
    const double clip_length = scale_(config.seam_gap.get_abs_value(nozzle_diameter));
    // Integer clipping can leave a path with identical endpoints and no
    // motion between them. Drop only planar point traces, never a closed
    // loop with distinct intermediate points, a fitted arc or a 3D move.
    const auto collapsed = [](const ExtrusionPath &path) {
        const auto &points = path.polyline.points;
        return !path.has_path3() && path.polyline.fitting_result.empty() && !points.empty() &&
               std::all_of(points.begin() + 1, points.end(), [&](const Point &p) { return p == points.front(); });
    };
    const auto clean = [&](ExtrusionPaths &parts) {
        parts.erase(std::remove_if(parts.begin(), parts.end(), collapsed), parts.end());
        return parts.empty();
    };
    size_t removed = 0;
    for (size_t i = 0; i < paths.entities.size();) {
        if (cancel) cancel();
        bool discard = false;
        if (auto *children = dynamic_cast<ExtrusionEntityCollection *>(paths.entities[i])) {
            removed += remove_native_empty_loops(*children, config, nozzle_diameter, bed_contact, cancel);
            discard = children->empty();
        } else if (auto *path = dynamic_cast<ExtrusionPath *>(paths.entities[i])) {
            discard = collapsed(*path);
        } else if (auto *multi = dynamic_cast<ExtrusionMultiPath *>(paths.entities[i])) {
            discard = clean(multi->paths);
            if (!discard) split_disconnected_runs(paths, i, multi->paths, false);
        } else if (auto *loop = dynamic_cast<ExtrusionLoop *>(paths.entities[i])) {
            discard = clean(loop->paths);
            if (discard) {
                paths.remove(i);
                continue;
            }
            if (!dynamic_cast<ExtrusionLoopSloped *>(loop) && split_disconnected_runs(paths, i, loop->paths, true)) {
                ++i;
                continue;
            }
            // Match the base scarf eligibility in GCode::extrude_loop. A possible
            // scarf is retained even if its later smoothness/overhang test may
            // disable it; those tests belong to native seam placement.
            const bool hole = (loop->loop_role() & elrHole) == elrHole;
            const auto scarf = config.seam_slope_type.value;
            const bool possible_scarf = !bed_contact &&
                ((scarf == SeamScarfType::External && !hole) || scarf == SeamScarfType::All) &&
                (loop->role() == erExternalPerimeter ||
                 (loop->role() == erPerimeter && config.seam_slope_inner_walls.value));
            const double length = loop->length();
            // Large loops cannot be consumed whole; avoid copying their paths.
            if (!possible_scarf && std::isfinite(clip_length) && clip_length > 0. && length <= clip_length) {
                ExtrusionPaths remaining;
                loop->clip_end(clip_length, &remaining);
                discard = remaining.empty();
                if (discard) {
                    ++removed;
                    BOOST_LOG_TRIVIAL(debug) << "[K3 native loop omitted] role=" << int(loop->role())
                        << " length_mm=" << length * SCALING_FACTOR
                        << " seam_gap_mm=" << clip_length * SCALING_FACTOR
                        << " reason=native_seam_gap_consumes_loop";
                }
            }
        }
        // remove() owns deletion. Keep collection flags, order and every
        // surviving entity unchanged: export still performs its one real clip.
        if (discard) paths.remove(i);
        else ++i;
    }
    return removed;
}

} // namespace Slic3r::MultiDiameter

namespace Slic3r::MultiDiameter::ModelPlanning {
namespace {

PlanError patch_error(const ModelWallPlan &plan, const ModelWallPatch &patch,
                      PlanErrorCode code, const char *message)
{
    PlanError result {code, message};
    result.task_id = patch.id;
    result.print_z = patch.band.span.top_z;
    if (patch.region < plan.regions.size()) {
        result.region = plan.regions[patch.region].source;
        result.filament_id = plan.regions[patch.region].nozzle.filament_id;
    }
    return result;
}

// Native fuzzy-skin and compatible-wall discovery read LayerRegion configuration
// and slices. Give them detached views of the planned footprints, never live
// fine-layer slices. No generator operation needs a Layer through these views.
struct RegionView final : LayerRegion {
    RegionView(const PrintRegion &region, const ExPolygons &area) : LayerRegion(nullptr, &region)
    {
        slices.set(area, stInternal);
    }
};

bool same_interval(const ModelWallPatch &a, const ModelWallPatch &b)
{
    return a.band.bottom_layer == b.band.bottom_layer && a.band.top_layer == b.band.top_layer &&
           std::abs(a.band.span.height - b.band.span.height) <= EPSILON &&
           a.bed_contact == b.bed_contact && a.height_policy == b.height_policy;
}

bool share_wall_config(const PrintRegion &a, const PrintRegion &b)
{
    if (!Layer::is_perimeter_compatible(a, b))
        return false;
    // The legacy predicate omits some Flow, fuzzy-skin and wall-generation
    // settings. Be conservative here: only infill density may differ. As in
    // Layer::make_perimeters(), the densest member supplies gap-fill settings.
    const auto differences = a.config().diff(b.config());
    return std::all_of(differences.begin(), differences.end(), [](const std::string &key) {
        return key == "sparse_infill_density";
    });
}

bool share_walls(const PrintObject &object, const ModelWallPlan &plan,
                 const ModelWallPatch &a, const ModelWallPatch &b)
{
    if (!same_interval(a, b))
        return false;
    const ModelRegionGeometry &ra = plan.regions[a.region];
    const ModelRegionGeometry &rb = plan.regions[b.region];
    return ra.nozzle.filament_id == rb.nozzle.filament_id &&
           ra.nozzle.physical_nozzle_id == rb.nozzle.physical_nozzle_id &&
           std::abs(ra.nozzle.diameter - rb.nozzle.diameter) <= EPSILON &&
           share_wall_config(object.printing_region(ra.source.region_id),
                             object.printing_region(rb.source.region_id));
}

bool valid_native_output(const ExtrusionEntity &entity, double height)
{
    if (const auto *path = dynamic_cast<const ExtrusionPath *>(&entity)) {
        return std::isfinite(path->height) && path->height > 0. &&
               std::isfinite(path->width) && path->width > 0. &&
               std::isfinite(path->mm3_per_mm) && path->mm3_per_mm > 0. &&
               std::abs(path->height - height) <= EPSILON;
    }
    if (const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(&entity)) {
        for (const auto *child : collection->entities)
            if (!child || !valid_native_output(*child, height)) return false;
    } else if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(&entity)) {
        for (const auto &path : loop->paths)
            if (!valid_native_output(path, height)) return false;
    } else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath *>(&entity)) {
        for (const auto &path : multi->paths)
            if (!valid_native_output(path, height)) return false;
    } else {
        return false;
    }
    return true;
}

using WallBucket = std::tuple<size_t, size_t, unsigned, unsigned, bool, ModelHeightPolicy>;

WallBucket wall_bucket(const ModelWallPlan &plan, const ModelWallPatch &patch)
{
    const NozzleAssignment &nozzle = plan.regions[patch.region].nozzle;
    return {patch.band.bottom_layer, patch.band.top_layer, nozzle.filament_id,
            nozzle.physical_nozzle_id, patch.bed_contact, patch.height_policy};
}

// Lower support may only come from a patch already ending at the requested
// floor. A future thick patch crossing that Z is not available as support.
// Upper silhouettes are planned occupancy for top-wall classification only.
struct PatchOccupancy {
    struct Coverage {
        std::vector<const ExPolygons *> areas;
        std::once_flag once;
        ExPolygons merged;

        const ExPolygons &get()
        {
            std::call_once(once, [this] { merged = merged_wall_coverage(areas); });
            return merged;
        }
    };

    std::vector<Coverage> ending;
    std::vector<Coverage> covering;

    explicit PatchOccupancy(size_t layers) : ending(layers), covering(layers) {}
};

} // namespace

ValidationResult generate_walls(const PrintObject &object, ModelWallPlan &plan,
                               const std::function<void()> &cancel)
{
    const auto check_cancel = [&cancel]() {
        if (cancel)
            cancel();
    };
    check_cancel();
    if (auto failure = validate_model_wall_plan_source(object, plan))
        return failure;
    const PrintConfig &print_config = object.print()->config();
    if (print_config.spiral_mode.value)
        return PlanError {PlanErrorCode::UnsupportedMode, "Detached wall bands do not support spiral mode."};
    if (auto failure = validate_layer_grid(plan.grid))
        return failure;
    if (plan.slice_z.size() != plan.grid.print_z.size() ||
        plan.outer_wall_width.size() != plan.grid.print_z.size())
        return PlanError {PlanErrorCode::InvalidGrid, "Wall generation metadata does not match its source grid."};

    PatchOccupancy occupancy(plan.grid.print_z.size());
    // Grid validation above established unique alignment of every hard boundary.
    // Store boundary indices once rather than rescanning the grid for each patch.
    std::vector<size_t> hard_cuts;
    for (const HardBoundary &boundary : plan.grid.hard_boundaries) {
        if (std::abs(boundary.print_z - plan.grid.bottom_z) <= EPSILON)
            hard_cuts.push_back(0);
        else
            hard_cuts.push_back(size_t(std::lower_bound(plan.grid.print_z.begin(), plan.grid.print_z.end(),
                boundary.print_z - EPSILON) - plan.grid.print_z.begin()) + 1);
    }
    std::sort(hard_cuts.begin(), hard_cuts.end());
    hard_cuts.erase(std::unique(hard_cuts.begin(), hard_cuts.end()), hard_cuts.end());
    std::unordered_set<PlanId> ids;
    std::vector<unsigned char> validated_regions(plan.regions.size(), 0);
    std::map<WallBucket, std::vector<size_t>> buckets;
    std::vector<std::vector<size_t>> patches_by_top_layer(plan.grid.print_z.size());
    for (size_t index = 0; index < plan.wall_patches().size(); ++index) {
        check_cancel();
        const ModelWallPatch &patch = plan.wall_patches()[index];
        if (patch.id == 0 || !ids.insert(patch.id).second)
            return patch_error(plan, patch, PlanErrorCode::DuplicateId, "Wall patch IDs must be nonzero and unique.");
        if (patch.region >= plan.regions.size())
            return patch_error(plan, patch, PlanErrorCode::InvalidReference, "Wall patch has no effective region.");
        const ModelRegionGeometry &region = plan.regions[patch.region];
        if (!validated_regions[patch.region]) {
            if (region.source.object_id != object.id().id || region.source.region_id >= object.num_printing_regions())
                return patch_error(plan, patch, PlanErrorCode::InvalidReference, "Wall region does not belong to this object.");
            if (auto failure = validate_nozzle_assignment(print_config, region.nozzle))
                return failure;
            const PrintRegion &target = object.printing_region(region.source.region_id);
            if (!target.config().diff(region.config).empty() ||
                target.config().wall_filament.value <= 0 ||
                unsigned(target.config().wall_filament.value - 1) != region.nozzle.filament_id)
                return patch_error(plan, patch, PlanErrorCode::InvalidMapping, "Wall configuration differs from its effective material owner.");
            validated_regions[patch.region] = 1;
        }
        if (auto failure = validate_patch_height(plan, patch))
            return failure;
        if (patch.band.bottom_layer > patch.band.top_layer || patch.band.top_layer >= plan.grid.print_z.size())
            return patch_error(plan, patch, PlanErrorCode::InvalidBand, "Wall band indices are outside the source grid.");
        if (auto failure = validate_z_span(patch.band.span))
            return failure;
        const double bottom_z = patch.band.bottom_layer == 0 ? plan.grid.bottom_z :
            plan.grid.print_z[patch.band.bottom_layer - 1];
        const double top_z = plan.grid.print_z[patch.band.top_layer];
        const double height = top_z - bottom_z;
        if (std::abs(patch.band.span.bottom_z - bottom_z) > EPSILON ||
            std::abs(patch.band.span.top_z - top_z) > EPSILON ||
            std::abs(patch.band.span.height - height) > EPSILON ||
            height < region.nozzle.heights.minimum - EPSILON ||
            height > (patch.height_policy == ModelHeightPolicy::Normal ?
                      region.nozzle.heights.maximum : region.nozzle.diameter) + EPSILON)
            return patch_error(plan, patch, PlanErrorCode::InvalidHeight, "Wall band Z or thickness differs from its normal grid window.");
        const auto hard_cut = std::upper_bound(hard_cuts.begin(), hard_cuts.end(), patch.band.bottom_layer);
        if (hard_cut != hard_cuts.end() && *hard_cut <= patch.band.top_layer)
            return patch_error(plan, patch, PlanErrorCode::HardBoundaryCrossed, "Wall band crosses a hard configuration boundary.");
        if (patch.band.top_layer > size_t(std::numeric_limits<int>::max()) || patch.area.empty() ||
            (patch.bed_contact && std::abs(patch.band.span.bottom_z) > EPSILON))
            return patch_error(plan, patch, PlanErrorCode::InvalidBand, "Wall patch has an invalid footprint, layer or bed contact.");
        occupancy.ending[patch.band.top_layer].areas.push_back(&patch.area);
        for (size_t layer = patch.band.bottom_layer; layer <= patch.band.top_layer; ++layer)
            occupancy.covering[layer].areas.push_back(&patch.area);
        buckets[wall_bucket(plan, patch)].push_back(index);
        patches_by_top_layer[patch.band.top_layer].push_back(index);
    }

    std::vector<ModelWallOutput> outputs(plan.wall_patches().size());
    std::vector<unsigned char> generated(plan.wall_patches().size(), 0);
    const auto generate_group = [&](size_t first) -> ValidationResult {
        const ModelWallPatch &patch = plan.wall_patches()[first];
        try {
            std::vector<size_t> group {first};
            generated[first] = 1;
            for (size_t other : std::as_const(buckets).at(wall_bucket(plan, patch))) {
                if (other % 256 == 0)
                    check_cancel();
                if (!generated[other] && share_walls(object, plan, patch, plan.wall_patches()[other])) {
                    group.push_back(other);
                    generated[other] = 1;
                }
            }

            size_t config_member = first;
            std::vector<const ExPolygons *> sources;
            sources.reserve(group.size());
            std::vector<std::unique_ptr<RegionView>> views;
            LayerRegionPtrs compatible_regions;
            for (size_t member : group) {
                const ModelWallPatch &part = plan.wall_patches()[member];
                const ModelRegionGeometry &region = plan.regions[part.region];
                if (region.config.sparse_infill_density.value >
                    plan.regions[plan.wall_patches()[config_member].region].config.sparse_infill_density.value)
                    config_member = member;
                sources.push_back(&part.area);
                views.emplace_back(std::make_unique<RegionView>(object.printing_region(region.source.region_id), part.area));
                compatible_regions.push_back(views.back().get());
                outputs[member].patch_id = part.id;
                outputs[member].wall_carrier_patch_id = patch.id;
            }

            const ModelRegionGeometry &region = plan.regions[plan.wall_patches()[config_member].region];
            const PrintRegion &target = object.printing_region(region.source.region_id);
            PrintRegionConfig config = target.config();
            if (has_nozzle_type_parameters(print_config) && multi_nozzle_diameter_mode_enabled(print_config))
                config.wall_loops.value = multi_nozzle_wall_loops(print_config, region.nozzle.diameter, config.wall_loops.value);
            SurfaceCollection source;
            source.set(merged_wall_coverage(sources), stInternal);
            ModelWallOutput &carrier = outputs[first];
            const double height = patch.band.span.height;
            const size_t top = patch.band.top_layer;
            const auto wall_flow = [&](FlowRole role) {
                return target.flow(object, role, height, patch.bed_contact, plan.outer_wall_width[top]);
            };
            const Flow perimeter_flow = wall_flow(frPerimeter);
            const Flow external_flow = wall_flow(frExternalPerimeter);
            const auto ordinary_wall_flow = [height](const Flow &flow) {
                return std::isfinite(flow.width()) && std::isfinite(flow.height()) &&
                       flow.width() >= height - EPSILON && flow.width() > 0. &&
                       std::abs(flow.height() - height) <= EPSILON &&
                       std::isfinite(flow.mm3_per_mm()) && flow.mm3_per_mm() > 0.;
            };
            if (!ordinary_wall_flow(perimeter_flow) || !ordinary_wall_flow(external_flow))
                return patch_error(plan, patch, PlanErrorCode::InvalidHeight,
                    "Effective wall width and Flow cannot represent the planned wall thickness.");
            PerimeterGenerator generator(&source, &compatible_regions, height, plan.slice_z[top], perimeter_flow,
                                         &config, &object.config(), &print_config, false,
                                         &carrier.perimeters, &carrier.thin_fills, &carrier.fill_surfaces,
                                         &carrier.fill_no_overlap, &carrier.loop_nodes);
            generator.layer_id = int(top);
            generator.bed_contact_override = patch.bed_contact;
            generator.nozzle_diameter_override = region.nozzle.diameter;
            generator.ext_perimeter_flow = external_flow;
            generator.solid_infill_flow = wall_flow(frSolidInfill);

            // Every detached wall must cover its complete band, including a
            // single-grid D recovery. Rounded infill bridges have a separate
            // explicit clearance/anchor policy; walls retain their actual height.
            const bool needs_overhang_flow = !patch.bed_contact && config.detect_overhang_wall.value;
            if (needs_overhang_flow && (!std::isfinite(config.bridge_flow.value) || config.bridge_flow.value <= 0.))
                return patch_error(plan, patch, PlanErrorCode::InvalidHeight, "Wall bridge flow ratio must be finite and positive.");
            if (!needs_overhang_flow) {
                generator.overhang_flow = perimeter_flow;
            } else {
                // with_flow_ratio() preserves spacing by changing height, and may
                // even switch to a round cross-section. A thick wall cannot do that:
                // keep its band height and express the requested volume as width.
                const double area = perimeter_flow.mm3_per_mm() * config.bridge_flow.value;
                const double width = area / height + height * (1. - 0.25 * PI);
                if (!std::isfinite(width) || width < height - EPSILON ||
                    width > std::numeric_limits<float>::max())
                    return patch_error(plan, patch, PlanErrorCode::InvalidHeight,
                        "Overhang flow cannot form an ordinary cross-section at the planned wall height.");
                generator.overhang_flow = perimeter_flow.with_width(float(width));
            }
            ExPolygons empty_lower;
            if (!patch.bed_contact)
                generator.lower_slices = patch.band.bottom_layer == 0 ? &empty_lower :
                    &occupancy.ending[patch.band.bottom_layer - 1].get();
            if (top + 1 < plan.grid.print_z.size()) {
                const ExPolygons &upper = occupancy.covering[top + 1].get();
                if (!upper.empty())
                    generator.upper_slices = &upper;
            }

            check_cancel();
            if (object.config().wall_generator.value == PerimeterGeneratorType::Arachne)
                generator.process_arachne(true);
            else
                generator.process_classic();
            check_cancel();
            if (!valid_native_output(carrier.perimeters, height) ||
                !valid_native_output(carrier.thin_fills, height))
                return patch_error(plan, patch, PlanErrorCode::InvalidHeight,
                    "Generated wall paths have invalid Flow or differ from their planned thickness.");

            const size_t omitted_loops = remove_native_empty_loops(carrier.perimeters,
                config, region.nozzle.diameter, patch.bed_contact, cancel) +
                remove_native_empty_loops(carrier.thin_fills,
                    config, region.nozzle.diameter, patch.bed_contact, cancel);
            if (omitted_loops)
                BOOST_LOG_TRIVIAL(warning) << "[K3 native empty loops] object=" << object.id().id
                    << " source=wall carrier=" << patch.id << " region=" << patch.region
                    << " material=" << region.nozzle.filament_id + 1 << " z=" << patch.band.span.top_z
                    << " height=" << height << " removed=" << omitted_loops
                    << " seam_gap_mm=" << config.seam_gap.get_abs_value(region.nozzle.diameter)
                    << " action=no_execution_entity reason=native_seam_gap_consumes_loop";

            // One native wall/gap-fill collection owns a compatible union. Its fill
            // boundaries remain per effective region for later shell/infill planning.
            if (group.size() > 1) {
                SurfaceCollection fill = std::move(carrier.fill_surfaces);
                ExPolygons no_overlap = std::move(carrier.fill_no_overlap);
                for (size_t member : group) {
                    check_cancel();
                    const ExPolygons &area = plan.wall_patches()[member].area;
                    for (const Surface &surface : fill.surfaces)
                        outputs[member].fill_surfaces.append(
                            intersection_ex(ExPolygons {surface.expolygon}, area), surface);
                    outputs[member].fill_no_overlap = intersection_ex(no_overlap, area);
                }
            }
        } catch (const FlowError &error) {
            PlanError failure = patch_error(plan, patch, PlanErrorCode::InvalidHeight,
                "Cannot construct Flow for the planned wall patch: ");
            failure.message += error.what();
            return failure;
        }
        return std::nullopt;
    };
    // A compatible group shares a top layer. Each task owns that layer's
    // patch slots and visits them in the original carrier-selection order.
    std::vector<ValidationResult> failures(plan.wall_patches().size());
    tbb::parallel_for(tbb::blocked_range<size_t>(0, patches_by_top_layer.size()),
        [&](const tbb::blocked_range<size_t> &range) {
            for (size_t layer = range.begin(); layer != range.end(); ++layer) {
                for (size_t first : patches_by_top_layer[layer]) {
                    check_cancel();
                    if (generated[first]) continue;
                    failures[first] = generate_group(first);
                    if (failures[first]) break;
                }
            }
        });
    check_cancel();
    for (auto &failure : failures)
        if (failure) return std::move(failure);
    // Commit only a complete detached result. No live Layer or source fill
    // surface was changed, and an empty native output does not certify coverage.
    plan.walls = std::move(outputs);
    return std::nullopt;
}

} // namespace Slic3r::MultiDiameter::ModelPlanning
