#include "AdhesionPlan.hpp"
#include "Brim.hpp"
#include "ClipperUtils.hpp"
#include "Flow.hpp"
#include "GCode/PrintExecutionInput.hpp"
#include "MultiDiameterPathClearance.hpp"
#include "Geometry.hpp"
#include "Geometry/ConvexHull.hpp"
#include "MultiDiameterModel.hpp"
#include "Print.hpp"
#include "SupportMergePlan.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <tuple>
#include <boost/log/trivial.hpp>

namespace Slic3r::MultiDiameter {
namespace {
void check_cancel(const std::function<void()> &cancel) { if (cancel) cancel(); }
PlanError error(const PrintObject &source, PlanErrorCode code, const std::string &message,
    const AdhesionTask *task = nullptr)
{
    PlanError result{code, "Adhesion object " + std::to_string(source.id().id) + ": " + message};
    result.region = RegionRef{source.id().id, invalid_index};
    if (task) {
        result.task_id = task->id;
        result.print_z = task->span.top_z;
        result.filament_id = task->nozzle.filament_id;
    }
    return result;
}
struct Deposit {
    NozzleAssignment nozzle;
    ZSpan span;
    bool bed_contact = false;
    size_t region = invalid_index;
    ExPolygons coverage;
    const ExtrusionEntityCollection *paths = nullptr;
    const ExtrusionEntityCollection *secondary_paths = nullptr;
    const PrintObject *source = nullptr;
    const ModelWallPlan *model = nullptr;
    DepositionCrossSection section = DepositionCrossSection::Ordinary;
    double actual_height = 0.;
};
struct BedGroup {
    NozzleAssignment nozzle;
    ZSpan span;
    size_t region = invalid_index;
    ExPolygons footprint;
};
struct Sources {
    std::vector<Deposit> deposits;
    std::vector<BedGroup> model_bed;
    ExPolygons occupied_bed;
};
std::vector<double> skirt_levels(const Print &print, const Sources &sources);
void add_bed_group(Sources &sources, const NozzleAssignment &nozzle, const ZSpan &span,
    size_t region, const ExPolygons &area)
{
    auto found = std::find_if(sources.model_bed.begin(), sources.model_bed.end(), [&](const auto &group) {
        return group.nozzle.filament_id == nozzle.filament_id && group.region == region &&
            std::abs(group.span.top_z - span.top_z) <= EPSILON;
    });
    if (found == sources.model_bed.end()) sources.model_bed.push_back({nozzle, span, region, area});
    else expolygons_append(found->footprint, area);
}
ValidationResult collect_sources(const PrintObject &source, const ModelWallPlan &model,
    const SupportMergePlan &support, Sources &result, const std::function<void()> &cancel)
{
    std::map<PlanId, const ModelWallOutput *> walls;
    std::map<PlanId, const ModelFillOutput *> fills;
    for (const auto &output : model.walls) walls.emplace(output.patch_id, &output);
    for (const auto &output : model.fills) fills.emplace(output.patch_id, &output);
    for (const auto &patch : model.wall_patches()) {
        check_cancel(cancel);
        if (patch.region >= model.regions.size())
            return error(source, PlanErrorCode::InvalidReference, "model brim source has no material region");
        const auto own = walls.find(patch.id);
        if (own == walls.end()) continue;
        const auto carrier = walls.find(own->second->wall_carrier_patch_id);
        const ModelWallOutput *output = carrier == walls.end() ? own->second : carrier->second;
        if (output->perimeters.empty() && output->thin_fills.empty()) continue;
        const auto &nozzle = model.regions[patch.region].nozzle;
        if (patch.bed_contact) add_bed_group(result, nozzle, patch.band.span, patch.region, patch.area);
        // A native wall group may have multiple geometry members but one path owner.
        if (output->patch_id != patch.id) continue;
        result.deposits.push_back({nozzle, patch.band.span, patch.bed_contact,
            patch.region, {}, &output->perimeters, &output->thin_fills});
    }
    for (const auto &patch : model.fill_patches) {
        check_cancel(cancel);
        const auto own = fills.find(patch.id);
        if (own == fills.end()) continue;
        const auto carrier = fills.find(own->second->fill_carrier_patch_id);
        const ModelFillOutput *output = carrier == fills.end() ? own->second : carrier->second;
        if (output->fills.empty()) continue;
        if (patch.bed_contact)
            add_bed_group(result, patch.nozzle, patch.band.span, patch.region, ExPolygons{patch.surface.expolygon});
        if (output->patch_id != patch.id) continue;
        result.deposits.push_back({patch.nozzle, patch.band.span, patch.bed_contact,
            patch.region, {}, &output->fills});
        result.deposits.back().section = output->cross_section;
        result.deposits.back().actual_height = output->actual_height;
    }
    for (auto &group : result.model_bed) {
        group.footprint = union_ex(group.footprint);
        expolygons_append(result.occupied_bed, group.footprint);
    }
    for (const auto &task : support.tasks) {
        check_cancel(cancel);
        if (task.paths.empty()) continue;
        result.deposits.push_back({task.nozzle, task.span, task.bed_contact, invalid_index, {}, &task.paths});
        result.deposits.back().section = task.cross_section;
        result.deposits.back().actual_height = task.actual_height;
    }
    // Bound expensive stroke unions by the same actual-Z horizon as the skirt.
    // Brim-only/no-skirt jobs never tessellate every upper layer again.
    const auto zs = skirt_levels(*source.print(), result);
    double horizon = zs.empty() ? 0. : zs.back();
    if (source.config().brim_type != btNoBrim)
        for (const auto &group : result.model_bed) horizon = std::max(horizon, group.span.top_z);
    for (auto &deposit : result.deposits) {
        deposit.source = &source;
        deposit.model = &model;
        check_cancel(cancel);
        if (!deposit.bed_contact && deposit.span.bottom_z >= horizon - EPSILON) continue;
        Polygons coverage = deposit.paths->polygons_covered_by_width();
        if (deposit.secondary_paths) polygons_append(coverage, deposit.secondary_paths->polygons_covered_by_width());
        deposit.coverage = union_ex(coverage);
        if (deposit.bed_contact && deposit.region == invalid_index)
            expolygons_append(result.occupied_bed, deposit.coverage);
    }
    result.occupied_bed = union_ex(result.occupied_bed);
    return std::nullopt;
}
std::vector<double> skirt_levels(const Print &print, const Sources &sources)
{
    if (!print.has_skirt()) return {};
    std::vector<double> zs;
    for (const auto &deposit : sources.deposits) zs.push_back(deposit.span.top_z);
    std::sort(zs.begin(), zs.end());
    zs.erase(std::unique(zs.begin(), zs.end(), [](double a, double b) { return std::abs(a - b) <= EPSILON; }), zs.end());
    const size_t count = print.config().draft_shield.value == dsEnabled ? zs.size() : size_t(std::max(0, print.config().skirt_height.value));
    if (zs.size() > count) zs.resize(count);
    return zs;
}
std::variant<Flow, PlanError> adhesion_flow(const PrintObject &source, const ModelWallPlan &model,
    const NozzleAssignment &nozzle, size_t region, double height, bool brim)
{
    if (!std::isfinite(height) || height <= EPSILON || height > nozzle.diameter + EPSILON) {
        std::ostringstream message;
        message << (brim ? "brim bed band" : "skirt deposition interval") << " height " << height
                << " exceeds a positive printable thickness on material " << nozzle.filament_id + 1
                << " (nozzle " << nozzle.diameter << ")";
        return error(source, PlanErrorCode::InvalidHeight, message.str());
    }
    const Print &print = *source.print();
    try {
        const size_t slot = nozzle.physical_nozzle_id;
        ConfigOptionFloatOrPercent width = nozzle_variant_option(print.config().initial_layer_line_width, slot);
        if (width.value <= 0. && brim && region < model.regions.size())
            width = nozzle_variant_option(model.regions[region].config.inner_wall_line_width, slot);
        if (width.value <= 0.) width = nozzle_variant_option(source.config().line_width, slot);
        const bool multi = multi_nozzle_diameter_mode_enabled(print.full_print_config());
        FlowWidthConfig effective{frPerimeter, Flow::width_for_nozzle(width,
            multi ? primary_nozzle_diameter(print.full_print_config()) : nozzle.diameter, nozzle.diameter, multi),
            nozzle.diameter, "initial_layer_line_width"};
        Flow flow = effective.flow(float(height));
        if (!std::isfinite(flow.mm3_per_mm()) || flow.mm3_per_mm() <= 0. ||
            !std::isfinite(flow.spacing()) || flow.spacing() <= EPSILON)
            return error(source, PlanErrorCode::InvalidHeight, "resolved adhesion Flow is not printable");
        return flow;
    } catch (const std::exception &exception) {
        return error(source, PlanErrorCode::InvalidHeight, exception.what());
    }
}
void append_task(AdhesionPlan &plan, AdhesionTaskKind kind, const NozzleAssignment &nozzle,
    ZSpan span, ExtrusionEntityCollection paths)
{
    // Native brim/ear geometry can legitimately contain no printable centerline.
    if (paths.empty()) return;
    AdhesionTask task;
    task.id = PlanId(plan.tasks.size() + 1);
    task.kind = kind;
    task.nozzle = nozzle;
    task.span = span;
    task.actual_height = span.height;
    task.bed_contact = std::abs(span.bottom_z) <= EPSILON;
    task.area = union_ex(paths.polygons_covered_by_width());
    task.paths = std::move(paths);
    if (!task.area.empty()) plan.tasks.push_back(std::move(task));
}
struct SkirtLane {
    NozzleAssignment nozzle;
    float width = 0.f;
    Polygon centerline;
};
ValidationResult make_skirt(const PrintObject &source, const ModelWallPlan &model, const Sources &sources,
    AdhesionPlan &plan, const std::function<void()> &cancel, const ExPolygons *brim_coverage = nullptr)
{
    const Print &print = *source.print();
    const auto zs = skirt_levels(print, sources);
    if (zs.empty()) return std::nullopt;
    Points points;
    for (const auto &deposit : sources.deposits) {
        // A coarse bed band can be emitted above the last skirt Z but physically
        // occupies its whole span. Include its footprint in this same horizon.
        if (deposit.span.bottom_z >= zs.back() - EPSILON) continue;
        for (const auto &polygon : deposit.coverage)
            points.insert(points.end(), polygon.contour.points.begin(), polygon.contour.points.end());
    }
    for (const auto &task : plan.tasks)
        for (const auto &polygon : task.area)
            points.insert(points.end(), polygon.contour.points.begin(), polygon.contour.points.end());
    if (brim_coverage) for (const auto &polygon : *brim_coverage)
        points.insert(points.end(), polygon.contour.points.begin(), polygon.contour.points.end());
    if (points.size() < 3) return std::nullopt;
    Polygon hull = Geometry::convex_hull(points);
    if (hull.empty()) return std::nullopt;

    // Initialize only the real first emitted layer's materials, not unused slots
    // or a coarse material that first deposits later in the print.
    std::map<unsigned, const Deposit *> first_materials;
    for (const auto &deposit : sources.deposits)
        if (std::abs(deposit.span.top_z - zs.front()) <= EPSILON)
            first_materials.emplace(deposit.nozzle.filament_id, &deposit);
    if (first_materials.empty()) return error(source, PlanErrorCode::MissingPath, "skirt has no first-layer material");
    std::vector<const Deposit *> materials;
    for (const auto &[id, deposit] : first_materials) materials.push_back(deposit);
    const double minimum = std::max(0., print.config().min_skirt_length.value);
    if (minimum <= 0.) materials.resize(1);
    std::vector<SkirtLane> lanes;
    size_t material = 0;
    double extruded = 0.;
    double distance = scale_(print.config().skirt_distance.value);
    double previous_spacing = 0.;
    const size_t requested = size_t(std::max(print.config().draft_shield.value == dsDisabled ? 0 : 1,
        print.config().skirt_loops.value));
    while (lanes.size() < requested || material < materials.size()) {
        check_cancel(cancel);
        const size_t index = std::min(material, materials.size() - 1);
        const Deposit &owner = *materials[index];
        auto resolved = adhesion_flow(owner.source ? *owner.source : source,
            owner.model ? *owner.model : model, owner.nozzle, owner.region, zs.front(), false);
        if (auto issue = std::get_if<PlanError>(&resolved)) return *issue;
        const Flow &flow = std::get<Flow>(resolved);
        const double spacing = flow.scaled_spacing();
        distance += 0.5 * (previous_spacing + spacing);
        previous_spacing = spacing;
        Polygons loops = offset(hull, float(distance), ClipperLib::jtRound, float(scale_(0.1)));
        Geometry::simplify_polygons(loops, scale_(0.05), &loops);
        if (loops.empty()) break;
        lanes.push_back({owner.nozzle, flow.width(), std::move(loops.front())});
        // Same conversion as Extruder::e_per_mm(), without constructing an
        // Extruder (its constructor resets shared machine E state).
        const unsigned filament = owner.nozzle.filament_id;
        if (filament >= print.config().filament_diameter.size() || filament >= print.config().filament_flow_ratio.size())
            return error(source, PlanErrorCode::InvalidMapping, "skirt material lacks filament flow parameters");
        const double diameter = print.config().filament_diameter.values[filament];
        if (!std::isfinite(diameter) || diameter <= EPSILON)
            return error(source, PlanErrorCode::InvalidMapping, "skirt material has an invalid filament diameter");
        const double e_per_mm = flow.mm3_per_mm() * print.config().filament_flow_ratio.values[filament] /
            (0.25 * PI * diameter * diameter);
        if (!std::isfinite(e_per_mm) || e_per_mm <= 0.)
            return error(source, PlanErrorCode::InvalidMapping, "skirt material has no positive filament conversion");
        extruded += unscale<double>(lanes.back().centerline.length()) * e_per_mm;
        if (material < materials.size() && (minimum <= 0. || extruded >= minimum)) { ++material; extruded = 0.; }
    }
    double previous_z = 0.;
    for (const double z : zs) {
        check_cancel(cancel);
        const double height = z - previous_z;
        std::map<unsigned, size_t> groups;
        std::vector<AdhesionTask> layer;
        for (auto it = lanes.rbegin(); it != lanes.rend(); ++it) {
            if (height <= EPSILON || height > it->nozzle.diameter + EPSILON) {
                std::ostringstream message;
                message << "skirt interval Z [" << previous_z << ", " << z << "] is " << height
                        << " mm on material " << it->nozzle.filament_id + 1 << ", nozzle " << it->nozzle.diameter
                        << "; no extra skirt layer is inserted";
                return error(source, PlanErrorCode::InvalidHeight, message.str());
            }
            const Flow flow(it->width, float(height), float(it->nozzle.diameter));
            if (flow.spacing() <= EPSILON || !std::isfinite(flow.mm3_per_mm()) || flow.mm3_per_mm() <= 0.)
                return error(source, PlanErrorCode::InvalidHeight, "skirt's fixed width cannot extrude the actual Z interval");
            const auto [found, inserted] = groups.emplace(it->nozzle.filament_id, layer.size());
            if (inserted) { layer.emplace_back(); layer.back().nozzle = it->nozzle; }
            ExtrusionLoop loop(elrSkirt);
            loop.paths.emplace_back(erSkirt, flow.mm3_per_mm(), flow.width(), flow.height());
            loop.paths.back().polyline = it->centerline.split_at_first_point();
            layer[found->second].paths.append(std::move(loop));
        }
        for (auto &task : layer) {
            remove_native_empty_loops(task.paths, print.default_region_config(), task.nozzle.diameter,
                previous_z <= EPSILON, cancel);
            append_task(plan, AdhesionTaskKind::Skirt, task.nozzle, {previous_z, z, height}, std::move(task.paths));
        }
        previous_z = z;
    }
    return std::nullopt;
}
bool valid_paths(const ExtrusionEntity &entity, const AdhesionTask &task)
{
    if (const auto *path = dynamic_cast<const ExtrusionPath *>(&entity)) {
        if (path->polyline.size() < 2 || path->has_path3() || !path->polyline.fitting_result.empty() ||
            !std::isfinite(path->width) || path->width <= 0. || !std::isfinite(path->mm3_per_mm) || path->mm3_per_mm <= 0. ||
            !std::isfinite(path->height) || std::abs(path->height - task.actual_height) > EPSILON ||
            path->role() != (task.kind == AdhesionTaskKind::Skirt ? erSkirt : erBrim)) return false;
        const Flow flow(path->width, path->height, float(task.nozzle.diameter));
        return std::abs(path->mm3_per_mm - flow.mm3_per_mm()) <= 1e-5 * std::max(1., flow.mm3_per_mm());
    }
    if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(&entity))
        return !loop->paths.empty() && std::all_of(loop->paths.begin(), loop->paths.end(), [&](const auto &p) { return valid_paths(p, task); });
    if (const auto *multi = dynamic_cast<const ExtrusionMultiPath *>(&entity))
        return !multi->paths.empty() && std::all_of(multi->paths.begin(), multi->paths.end(), [&](const auto &p) { return valid_paths(p, task); });
    if (const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(&entity))
        return !collection->empty() && std::all_of(collection->entities.begin(), collection->entities.end(), [&](const auto *p) { return p && valid_paths(*p, task); });
    return false;
}
} // namespace

bool uses_adhesion_plan(const Print &print)
{
    return print.uses_multi_diameter_execution();
}

namespace {
struct PlacedSources {
    const AdhesionObjectSource *input = nullptr;
    size_t instance = 0;
    Point shift = Point::Zero();
    Sources local;
};
ExPolygons placed(const ExPolygons &polygons, const Point &shift)
{
    ExPolygons result = polygons;
    translate(result, shift);
    return result;
}
ValidationResult collect_plate(const std::vector<AdhesionObjectSource> &inputs, PlanStamp stamp,
    std::vector<PlacedSources> &instances, const std::function<void()> &cancel)
{
    if (inputs.empty()) return PlanError{PlanErrorCode::InvalidReference, "Plate adhesion has no objects"};
    std::set<size_t> object_ids;
    std::vector<Sources> sources(inputs.size());
    const Print *print = nullptr;
    double horizon = 0.;
    for (size_t i = 0; i < inputs.size(); ++i) {
        check_cancel(cancel);
        const auto &input = inputs[i];
        if (!input.source || !input.model || !input.support)
            return PlanError{PlanErrorCode::InvalidReference, "Plate adhesion has an incomplete source"};
        const auto &source = *input.source;
        if (!print) print = source.print();
        if (print != source.print() || !object_ids.insert(source.id().id).second || source.instances().empty() ||
            source.has_raft() || source.belt() || input.support->object_id != source.id().id)
            return error(source, PlanErrorCode::UnsupportedMode, "adhesion sources need unique placed non-raft objects on one plate");
        if (auto issue = validate_plan_stamp(input.model->stamp, stamp)) return issue;
        if (auto issue = validate_plan_stamp(input.support->stamp, stamp)) return issue;
        if (auto issue = validate_model_wall_plan_source(source, *input.model)) return issue;
        if (auto issue = collect_sources(source, *input.model, *input.support, sources[i], cancel)) return issue;
        const auto levels = skirt_levels(*print, sources[i]);
        if (!levels.empty()) horizon = std::max(horizon, levels.back());
        if (source.config().brim_type != btNoBrim)
            for (const auto &group : sources[i].model_bed) horizon = std::max(horizon, group.span.top_z);
        std::stable_sort(sources[i].model_bed.begin(), sources[i].model_bed.end(), [](const auto &a, const auto &b) {
            if (a.span.top_z != b.span.top_z) return a.span.top_z < b.span.top_z;
            if (a.nozzle.filament_id != b.nozzle.filament_id) return a.nozzle.filament_id < b.nozzle.filament_id;
            return a.region < b.region;
        });
    }
    // A different object can have a taller first band. Its brim/skirt must also
    // avoid this object's already occupied geometry throughout that Z interval.
    for (size_t i = 0; i < inputs.size(); ++i) {
        for (auto &deposit : sources[i].deposits) {
            check_cancel(cancel);
            if (!deposit.coverage.empty() || deposit.span.bottom_z >= horizon - EPSILON) continue;
            Polygons coverage = deposit.paths->polygons_covered_by_width();
            if (deposit.secondary_paths) polygons_append(coverage, deposit.secondary_paths->polygons_covered_by_width());
            deposit.coverage = union_ex(coverage);
        }
        for (size_t instance = 0; instance < inputs[i].source->instances().size(); ++instance)
            instances.push_back({&inputs[i], instance, inputs[i].source->instances()[instance].shift, sources[i]});
    }
    return std::nullopt;
}
const PlacedSources *find_instance(const std::vector<PlacedSources> &instances, size_t object, size_t instance)
{
    const auto found = std::find_if(instances.begin(), instances.end(), [&](const auto &entry) {
        return entry.input->source->id().id == object && entry.instance == instance;
    });
    return found == instances.end() ? nullptr : &*found;
}
ExPolygons plate_occupied(const std::vector<PlacedSources> &instances)
{
    ExPolygons result;
    for (const auto &instance : instances)
        expolygons_append(result, placed(instance.local.occupied_bed, instance.shift));
    return union_ex(result);
}
ExPolygons exclusion_below(const std::vector<PlacedSources> &instances,
    const ExPolygons &occupied, double z, const Point &local_origin)
{
    ExPolygons result = occupied;
    for (const auto &instance : instances)
        for (const auto &deposit : instance.local.deposits)
            if (!deposit.bed_contact && deposit.span.bottom_z < z - EPSILON)
                expolygons_append(result, placed(deposit.coverage, instance.shift));
    result = union_ex(result);
    translate(result, -local_origin);
    return result;
}
// An instance's own brim follows native attachment rules. A foreign brim
// must leave both the neighbor's configured gap and its actual extrusions
// clear, even when a coarse brim overlaps later fine layers in physical Z.
using BrimClearanceCache = std::map<std::tuple<size_t, double, float, float>, ExPolygons>;
constexpr double brim_arc_tolerance = 0.001; // mm of sagitta when stroking a round bead

void collect_brim_obstacles(const ExtrusionEntityCollection &collection, DepositionCrossSection section,
                            const Flow &brim, std::map<double, Polylines> &by_distance)
{
    std::vector<const ExtrusionEntity *> entities;
    collect_execution_entities(collection, entities);
    std::vector<const ExtrusionPath *> paths;
    for (const auto *entity : entities) {
        paths.clear();
        if (!collect_native_execution_paths(*entity, paths))
            throw SlicingError("Brim clearance requires a native planar extrusion.");
        for (const auto *path : paths) {
            if (path->is_force_no_extrusion() || path->polyline.size() < 2) continue;
            const double spacing = deposited_line_spacing(path->width, path->height, section);
            const double distance = minimum_center_distance(path->width, spacing, brim.width(), brim.spacing());
            by_distance[distance].push_back(path->polyline);
        }
    }
}

Polygons brim_obstacle_strokes(const std::map<double, Polylines> &lines, double gap,
                              const std::function<void()> &cancel)
{
    Polygons result;
    const double tolerance = scale_(brim_arc_tolerance);
    for (const auto &[distance, polylines] : lines) {
        check_cancel(cancel);
        // Round joins and ends correspond to the segment distance used during
        // export. Compensate the polygonal arc's sagitta and integer rounding.
        polygons_append(result, offset(polylines, float(scale_(distance + gap) + tolerance + 2),
                                       jtRound, tolerance, ClipperLib::etOpenRound));
    }
    return result;
}

ExPolygons foreign_brim_clearance(const std::vector<PlacedSources> &instances, const PlacedSources &owner,
                                 const Flow &brim, double top_z, const AdhesionPlan &plan, size_t prior_count,
                                 BrimClearanceCache &cache, const std::function<void()> &cancel)
{
    ExPolygons obstacles;
    for (const auto &instance : instances) {
        if (&instance == &owner) continue;
        check_cancel(cancel);
        const PrintObject &source = *instance.input->source;
        auto [found, inserted] = cache.try_emplace({source.id().id, top_z, brim.width(), brim.spacing()});
        if (inserted) {
            const double gap = source.config().brim_object_gap.value;
            std::map<double, Polylines> lines;
            for (const auto &deposit : instance.local.deposits) {
                if (deposited_bottom_z(deposit.span, deposit.section, deposit.actual_height) >= top_z - EPSILON) continue;
                collect_brim_obstacles(*deposit.paths, deposit.section, brim, lines);
                if (deposit.secondary_paths) collect_brim_obstacles(*deposit.secondary_paths, deposit.section, brim, lines);
            }
            auto mask = brim_obstacle_strokes(lines, gap, cancel);
            ExPolygons model_bed;
            for (const auto &group : instance.local.model_bed) expolygons_append(model_bed, group.footprint);
            const auto native = model_brim_exclusion(source, union_ex(model_bed), float(brim.scaled_spacing()));
            polygons_append(mask, offset(native, 0.5f * float(brim.scaled_spacing()), jtRound, scale_(brim_arc_tolerance)));
            found->second = union_ex(mask);
        }
        expolygons_append(obstacles, placed(found->second, instance.shift - owner.shift));
    }
    for (size_t i = 0; i < prior_count; ++i) {
        const auto &prior = plan.tasks[i];
        if (prior.kind == AdhesionTaskKind::Skirt ||
            (prior.source_object_id == owner.input->source->id().id && prior.instance_index == owner.instance))
            continue;
        const auto *placed_prior = find_instance(instances, prior.source_object_id, prior.instance_index);
        if (!placed_prior) continue; // Source membership is checked by the plan validator.
        std::map<double, Polylines> lines;
        collect_brim_obstacles(prior.paths, DepositionCrossSection::Ordinary, brim, lines);
        expolygons_append(obstacles, placed(union_ex(brim_obstacle_strokes(lines, 0., cancel)),
                                           placed_prior->shift - owner.shift));
    }
    return union_ex(obstacles);
}

Sources group_sources(const std::vector<PlacedSources> &instances, const std::vector<size_t> &members)
{
    Sources result;
    const Point origin = instances[members.front()].shift;
    for (size_t index : members) {
        const auto &instance = instances[index];
        for (const auto &deposit : instance.local.deposits) {
            result.deposits.push_back(deposit);
            translate(result.deposits.back().coverage, instance.shift - origin);
        }
    }
    return result;
}
ExPolygons group_brims(const std::vector<PlacedSources> &instances, const std::vector<size_t> &members,
    const AdhesionPlan &plan)
{
    ExPolygons result;
    const Point origin = instances[members.front()].shift;
    for (size_t index : members) {
        const auto &instance = instances[index];
        for (const auto &task : plan.tasks)
            if (task.kind != AdhesionTaskKind::Skirt && task.source_object_id == instance.input->source->id().id &&
                task.instance_index == instance.instance)
                expolygons_append(result, placed(task.area, instance.shift - origin));
    }
    return result;
}
struct WorkingSkirt {
    std::vector<size_t> members;
    AdhesionPlan generated;
};
ValidationResult build_group_skirt(const std::vector<PlacedSources> &instances, WorkingSkirt &group,
    const AdhesionPlan &brims, const std::function<void()> &cancel)
{
    const auto &owner = instances[group.members.front()];
    const Sources sources = group_sources(instances, group.members);
    const ExPolygons brim_coverage = group_brims(instances, group.members, brims);
    return make_skirt(*owner.input->source, *owner.input->model, sources, group.generated, cancel, &brim_coverage);
}
// Lanes keep fixed XY/width and occupy consecutive intervals from Z=0. The
// first level is therefore enough for XY collision checks; repeated shield
// layers must not turn whole-plate grouping into a quadratic geometry loop.
bool skirts_overlap(const WorkingSkirt &a, const WorkingSkirt &b, const std::vector<PlacedSources> &instances,
    const std::function<void()> &cancel)
{
    const Point a_shift = instances[a.members.front()].shift;
    const Point b_shift = instances[b.members.front()].shift;
    for (const auto &left : a.generated.tasks) {
        check_cancel(cancel);
        if (!left.bed_contact) continue;
        for (const auto &right : b.generated.tasks)
            if (right.bed_contact && !intersection_ex(placed(left.area, a_shift), placed(right.area, b_shift)).empty()) return true;
    }
    return false;
}
bool skirt_hits_instance(const WorkingSkirt &group, size_t obstacle,
    const std::vector<PlacedSources> &instances, const AdhesionPlan &brims, const std::function<void()> &cancel)
{
    const auto &other = instances[obstacle];
    const Point delta = instances[group.members.front()].shift - other.shift;
    double horizon = 0.;
    for (const auto &task : group.generated.tasks) horizon = std::max(horizon, task.span.top_z);
    for (const auto &skirt : group.generated.tasks) {
        check_cancel(cancel);
        if (!skirt.bed_contact) continue;
        const ExPolygons area = placed(skirt.area, delta);
        for (const auto &deposit : other.local.deposits)
            if (deposit.span.bottom_z < horizon - EPSILON && !intersection_ex(area, deposit.coverage).empty()) return true;
        for (const auto &brim : brims.tasks)
            if (brim.kind != AdhesionTaskKind::Skirt && brim.source_object_id == other.input->source->id().id &&
                brim.instance_index == other.instance && brim.span.bottom_z < horizon - EPSILON &&
                !intersection_ex(area, brim.area).empty()) return true;
    }
    return false;
}
ValidationResult add_plate_skirts(const std::vector<PlacedSources> &instances, AdhesionPlan &plan,
    const std::function<void()> &cancel)
{
    const Print &print = *instances.front().input->source->print();
    if (!print.has_skirt()) return std::nullopt;
    std::vector<size_t> parent(instances.size());
    for (size_t i = 0; i < parent.size(); ++i) parent[i] = print.config().skirt_type == stCombined ? 0 : i;
    const auto root = [&](size_t i) {
        while (parent[i] != i) i = parent[i];
        return i;
    };
    const auto unite = [&](size_t a, size_t b) {
        a = root(a); b = root(b);
        if (a == b) return false;
        if (a > b) std::swap(a, b);
        parent[b] = a;
        return true;
    };
    // Every successful round merges at least two groups, so this loop terminates
    // after at most instance_count - 1 merges, including nested skirt collisions.
    for (;;) {
        check_cancel(cancel);
        std::map<size_t, WorkingSkirt> groups;
        for (size_t i = 0; i < instances.size(); ++i) groups[root(i)].members.push_back(i);
        for (auto &[id, group] : groups)
            if (auto issue = build_group_skirt(instances, group, plan, cancel)) return issue;
        bool changed = false;
        for (auto left = groups.begin(); left != groups.end(); ++left) {
            check_cancel(cancel);
            for (auto right = std::next(left); right != groups.end(); ++right)
                if (skirts_overlap(left->second, right->second, instances, cancel)) changed = unite(left->first, right->first) || changed;
            for (size_t i = 0; i < instances.size(); ++i)
                if (root(left->first) != root(i) && skirt_hits_instance(left->second, i, instances, plan, cancel))
                    changed = unite(left->first, i) || changed;
        }
        if (changed) continue;
        for (auto &[id, group] : groups) {
            const auto &owner = instances[group.members.front()];
            const size_t group_id = plan.skirt_groups.size();
            plan.skirt_groups.emplace_back();
            for (size_t index : group.members)
                plan.skirt_groups.back().members.push_back({instances[index].input->source->id().id, instances[index].instance});
            for (auto &task : group.generated.tasks) {
                task.id = PlanId(plan.tasks.size() + 1);
                task.source_object_id = owner.input->source->id().id;
                task.instance_index = owner.instance;
                task.skirt_group = group_id;
                plan.tasks.push_back(std::move(task));
            }
        }
        break;
    }
    return std::nullopt;
}

ValidationResult validate_placed_adhesion_plan(const std::vector<PlacedSources> &instances,
    const AdhesionPlan &plan, const std::function<void()> &cancel);
} // namespace

AdhesionPlanningResult build_plate_adhesion_plan(const std::vector<AdhesionObjectSource> &inputs,
    PlanStamp stamp, const std::function<void()> &cancel)
{
    std::vector<PlacedSources> instances;
    if (auto issue = collect_plate(inputs, stamp, instances, cancel)) return *issue;
    AdhesionPlan plan; plan.stamp = stamp;
    BrimClearanceCache clearance_cache;
    ExPolygons occupied = plate_occupied(instances);
    for (const auto &instance : instances) {
        const auto &source = *instance.input->source;
        if (source.config().brim_type == btNoBrim) continue;
        for (const auto &group : instance.local.model_bed) {
            check_cancel(cancel);
            plan.brim_results.push_back({source.id().id, instance.instance, group.region, group.nozzle, group.span, 0});
            auto resolved = adhesion_flow(source, *instance.input->model, group.nozzle, group.region, group.span.height, true);
            if (auto issue = std::get_if<PlanError>(&resolved)) return *issue;
            const auto exclusion = exclusion_below(instances, occupied, group.span.top_z, instance.shift);
            const Flow &flow = std::get<Flow>(resolved);
            const auto centerline_exclusion = foreign_brim_clearance(instances, instance, flow, group.span.top_z,
                plan, plan.tasks.size(), clearance_cache, cancel);
            auto paths = make_brim_from_footprint(source, group.footprint, exclusion, flow,
                group.nozzle.filament_id, cancel, instance.instance, centerline_exclusion);
            remove_native_empty_loops(paths, source.print()->default_region_config(), group.nozzle.diameter, true, cancel);
            if (paths.empty()) continue;
            const size_t before = plan.tasks.size();
            append_task(plan, AdhesionTaskKind::ModelBrim, group.nozzle, group.span, std::move(paths));
            if (plan.tasks.size() == before) continue;
            auto &task = plan.tasks.back();
            plan.brim_results.back().task_id = task.id;
            task.source_object_id = source.id().id;
            task.instance_index = instance.instance;
            task.source_region = group.region;
            task.source_footprint = group.footprint;
            expolygons_append(occupied, placed(task.area, instance.shift));
            occupied = union_ex(occupied);
        }
    }
    if (auto issue = add_plate_skirts(instances, plan, cancel)) return *issue;
    if (auto issue = validate_placed_adhesion_plan(instances, plan, cancel)) return *issue;
    size_t brims = 0, skirts = 0;
    for (const auto &task : plan.tasks) (task.kind == AdhesionTaskKind::Skirt ? skirts : brims)++;
    BOOST_LOG_TRIVIAL(info) << "K3 plate adhesion objects=" << inputs.size() << " instances=" << instances.size()
        << " brim_tasks=" << brims << " skirt_tasks=" << skirts << " skirt_groups=" << plan.skirt_groups.size();
    return plan;
}

ValidationResult validate_plate_adhesion_plan(const std::vector<AdhesionObjectSource> &inputs,
    const AdhesionPlan &plan, const std::function<void()> &cancel)
{
    std::vector<PlacedSources> instances;
    if (auto issue = collect_plate(inputs, plan.stamp, instances, cancel)) return issue;
    return validate_placed_adhesion_plan(instances, plan, cancel);
}

namespace {
ValidationResult validate_placed_adhesion_plan(const std::vector<PlacedSources> &instances,
    const AdhesionPlan &plan, const std::function<void()> &cancel)
{
    check_cancel(cancel);
    const PrintObject &first = *instances.front().input->source;
    const Print &print = *first.print();
    BrimClearanceCache clearance_cache;
    std::set<std::pair<size_t, size_t>> grouped_instances;
    std::vector<std::vector<size_t>> members(plan.skirt_groups.size());
    std::vector<std::vector<double>> levels(plan.skirt_groups.size());
    std::vector<std::set<unsigned>> materials(plan.skirt_groups.size());
    for (size_t g = 0; g < plan.skirt_groups.size(); ++g) {
        for (const auto &member : plan.skirt_groups[g].members) {
            const auto *instance = find_instance(instances, member.object_id, member.instance_index);
            if (!instance || !grouped_instances.emplace(member.object_id, member.instance_index).second)
                return error(first, PlanErrorCode::InvalidReference, "skirt groups contain a missing or repeated instance");
            members[g].push_back(size_t(instance - instances.data()));
        }
        if (members[g].empty()) return error(first, PlanErrorCode::InvalidReference, "skirt group has no owner");
        const Sources sources = group_sources(instances, members[g]);
        levels[g] = skirt_levels(print, sources);
        if (!levels[g].empty()) for (const auto &deposit : sources.deposits)
            if (std::abs(deposit.span.top_z - levels[g].front()) <= EPSILON) materials[g].insert(deposit.nozzle.filament_id);
        if (print.config().min_skirt_length.value <= 0. && !materials[g].empty()) materials[g] = {*materials[g].begin()};
    }
    if ((!print.has_skirt() && !plan.skirt_groups.empty()) ||
        (print.has_skirt() && (grouped_instances.size() != instances.size() ||
            (print.config().skirt_type == stCombined && plan.skirt_groups.size() != 1))))
        return error(first, PlanErrorCode::InvalidReference, "skirt grouping does not match the current plate and mode");
    using BrimKey = std::tuple<size_t, size_t, size_t, unsigned, double>;
    std::map<BrimKey, const BedGroup *> expected_brims;
    for (const auto &instance : instances) {
        if (instance.input->source->config().brim_type == btNoBrim) continue;
        for (const auto &group : instance.local.model_bed)
            expected_brims.emplace(BrimKey{instance.input->source->id().id, instance.instance,
                group.region, group.nozzle.filament_id, group.span.top_z}, &group);
    }
    std::set<BrimKey> seen_brims;
    std::map<PlanId, const AdhesionBrimResult *> emitted_brims;
    for (const auto &result : plan.brim_results) {
        check_cancel(cancel);
        const BrimKey key{result.source_object_id, result.instance_index, result.source_region,
            result.nozzle.filament_id, result.span.top_z};
        const auto expected = expected_brims.find(key);
        if (expected == expected_brims.end() || !seen_brims.insert(key).second)
            return error(first, PlanErrorCode::InvalidReference, "brim native result has a missing or repeated source bed group");
        const auto &group = *expected->second;
        if (result.nozzle.physical_nozzle_id != group.nozzle.physical_nozzle_id ||
            result.nozzle.diameter != group.nozzle.diameter || result.span.bottom_z != group.span.bottom_z ||
            result.span.height != group.span.height)
            return error(first, PlanErrorCode::StalePlan, "brim native result differs from its resolved source band");
        if (result.task_id && !emitted_brims.emplace(result.task_id, &result).second)
            return error(first, PlanErrorCode::DuplicateId, "multiple brim source groups claim one generated task");
    }
    if (seen_brims.size() != expected_brims.size())
        return error(first, PlanErrorCode::MissingPath, "a placed model bed group has no native brim generation result");
    std::set<PlanId> consumed_brims;
    std::set<PlanId> ids;
    using SkirtKey = std::pair<size_t, unsigned>;
    std::map<SkirtKey, std::vector<const AdhesionTask *>> skirts;
    ExPolygons occupied = plate_occupied(instances);
    for (const auto &task : plan.tasks) {
        check_cancel(cancel);
        const auto *owner = find_instance(instances, task.source_object_id, task.instance_index);
        if (!owner) return error(first, PlanErrorCode::StalePlan, "adhesion task has no placed object owner", &task);
        const auto &source = *owner->input->source;
        if (!task.id || !ids.insert(task.id).second || task.paths.empty() || task.area.empty())
            return error(source, PlanErrorCode::MissingPath, "task lacks unique identity or final paths/coverage", &task);
        if (task.area != union_ex(task.paths.polygons_covered_by_width()))
            return error(source, PlanErrorCode::InvalidReference, "task coverage differs from its final path geometry", &task);
        if (auto issue = validate_nozzle_assignment(print.config(), task.nozzle)) return issue;
        if (auto issue = validate_z_span(task.span)) return issue;
        if (!std::isfinite(task.actual_height) || std::abs(task.actual_height - task.span.height) > EPSILON ||
            task.actual_height > task.nozzle.diameter + EPSILON ||
            task.bed_contact != (std::abs(task.span.bottom_z) <= EPSILON) || !valid_paths(task.paths, task))
            return error(source, PlanErrorCode::InvalidHeight, "task's actual span, Flow and path role disagree", &task);
        if (task.kind == AdhesionTaskKind::Skirt) {
            if (task.skirt_group >= members.size() || &instances[members[task.skirt_group].front()] != owner)
                return error(source, PlanErrorCode::InvalidReference, "skirt does not bind its group's representative instance", &task);
            const auto &zs = levels[task.skirt_group];
            const auto level = std::find_if(zs.begin(), zs.end(), [&](double z) { return std::abs(z - task.span.top_z) <= EPSILON; });
            if (level == zs.end() || std::abs(task.span.bottom_z - (level == zs.begin() ? 0. : *(level - 1))) > EPSILON)
                return error(source, PlanErrorCode::InvalidBand, "skirt count, footprint horizon or actual Z interval differs", &task);
            if (!materials[task.skirt_group].count(task.nozzle.filament_id))
                return error(source, PlanErrorCode::InvalidMapping, "skirt material did not deposit on its group's first layer", &task);
            auto &layers = skirts[{task.skirt_group, task.nozzle.filament_id}];
            if (layers.empty()) layers.resize(zs.size(), nullptr);
            const size_t index = size_t(level - zs.begin());
            if (layers[index]) return error(source, PlanErrorCode::DuplicateId, "skirt material is repeated at one group Z", &task);
            layers[index] = &task;
        } else {
            if (source.config().brim_type == btNoBrim || task.kind != AdhesionTaskKind::ModelBrim || !task.bed_contact ||
                task.skirt_group != invalid_index)
                return error(source, PlanErrorCode::InvalidReference, "native support brim must retain its support task owner", &task);
            const auto native_result = emitted_brims.find(task.id);
            if (native_result == emitted_brims.end() || !consumed_brims.insert(task.id).second ||
                native_result->second->source_object_id != task.source_object_id ||
                native_result->second->instance_index != task.instance_index ||
                native_result->second->source_region != task.source_region ||
                native_result->second->nozzle.filament_id != task.nozzle.filament_id ||
                native_result->second->span.top_z != task.span.top_z)
                return error(source, PlanErrorCode::InvalidReference, "brim task is not the native result of its placed bed group", &task);
            const bool bound = std::any_of(owner->local.model_bed.begin(), owner->local.model_bed.end(), [&](const auto &group) {
                return group.nozzle.filament_id == task.nozzle.filament_id && group.region == task.source_region &&
                    std::abs(group.span.top_z - task.span.top_z) <= EPSILON && group.footprint == task.source_footprint;
            });
            if (!bound) return error(source, PlanErrorCode::InvalidReference, "model brim has no deposited bed-band owner", &task);
            const auto exclusion = exclusion_below(instances, occupied, task.span.top_z, owner->shift);
            auto resolved = adhesion_flow(source, *owner->input->model, task.nozzle, task.source_region,
                                          task.actual_height, true);
            if (auto issue = std::get_if<PlanError>(&resolved)) return *issue;
            auto forbidden = foreign_brim_clearance(instances, *owner, std::get<Flow>(resolved), task.span.top_z,
                plan, size_t(&task - plan.tasks.data()), clearance_cache, cancel);
            expolygons_append(forbidden, exclusion);
            const auto interior = offset_ex(union_ex(forbidden), -float(ModelPlanning::model_geometry_tolerance), jtRound, 0.25);
            const auto centerlines = task.paths.as_polylines();
            const auto intrusions = intersection_pl(centerlines, interior);
            double intruding_length_mm = 0.;
            for (const auto &line : intrusions) intruding_length_mm += line.length() * SCALING_FACTOR;
            BOOST_LOG_TRIVIAL(warning) << "[K3 adhesion brim] object=" << source.id().id << " instance=" << task.instance_index
                << " task=" << task.id << " material=" << task.nozzle.filament_id + 1
                << " nozzle=" << task.nozzle.physical_nozzle_id + 1 << " print_z=" << task.span.top_z
                << " height=" << task.actual_height << " centerlines=" << centerlines.size()
                << " intruding_length_mm=" << intruding_length_mm << " state=" << (intruding_length_mm > 0. ? "failed" : "done");
            if (intruding_length_mm > 0.)
                return error(source, PlanErrorCode::InvalidBand, "brim centerlines intrude into settled plate model/support/brim geometry", &task);
            expolygons_append(occupied, placed(task.area, owner->shift));
            occupied = union_ex(occupied);
        }
    }
    if (consumed_brims.size() != emitted_brims.size())
        return error(first, PlanErrorCode::MissingPath, "a generated native brim task is missing from plate adhesion");
    for (size_t g = 0; g < materials.size(); ++g)
        for (unsigned filament : materials[g])
            if (!skirts.count({g, filament})) return error(first, PlanErrorCode::MissingPath, "skirt group lacks its first-layer material");
    for (const auto &[key, layers] : skirts) {
        if (std::any_of(layers.begin(), layers.end(), [](const auto *task) { return task == nullptr; }))
            return error(first, PlanErrorCode::MissingPath, "skirt has a missing deposited level");
        Polylines first_paths;
        layers.front()->paths.collect_polylines(first_paths);
        for (const auto *task : layers) {
            check_cancel(cancel);
            Polylines current;
            task->paths.collect_polylines(current);
            if (current.size() != first_paths.size() || !std::equal(current.begin(), current.end(), first_paths.begin(),
                [](const Polyline &a, const Polyline &b) { return a.points == b.points; }))
                return error(first, PlanErrorCode::InvalidBand, "skirt loops move or change count between deposited levels", task);
        }
    }
    std::vector<WorkingSkirt> final_groups(members.size());
    for (size_t g = 0; g < members.size(); ++g) final_groups[g].members = members[g];
    for (const auto &task : plan.tasks)
        if (task.kind == AdhesionTaskKind::Skirt) final_groups[task.skirt_group].generated.tasks.push_back(task);
    for (size_t g = 0; g < final_groups.size(); ++g) {
        check_cancel(cancel);
        for (size_t other = g + 1; other < final_groups.size(); ++other)
            if (skirts_overlap(final_groups[g], final_groups[other], instances, cancel))
                return error(first, PlanErrorCode::InvalidBand, "separate skirt groups overlap at a deposited Z interval");
        for (size_t instance = 0; instance < instances.size(); ++instance)
            if (std::find(members[g].begin(), members[g].end(), instance) == members[g].end() &&
                skirt_hits_instance(final_groups[g], instance, instances, plan, cancel))
                return error(first, PlanErrorCode::InvalidBand, "separate skirt enters another instance's model/support/brim geometry");
    }
    return std::nullopt;
}
} // namespace

} // namespace Slic3r::MultiDiameter
