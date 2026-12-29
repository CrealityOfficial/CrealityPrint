#include "PrintExecutionTower.hpp"
#include "../Print.hpp"
#include "../WipeTowerPlacement.hpp"
#include "../FDM/WipeTowerMultiDiameterSupport.hpp"
#include "../FDM/WipeTowerPolicy.hpp"
#include "../I18N.hpp"
#include "../format.hpp"
#include "../ClipperUtils.hpp"
#include "../SlicesToTriangleMesh.hpp"
#include "../Geometry/ConvexHull.hpp"
#include "../ExtrusionEntityCollection.hpp"
#include "../MultiDiameterDiagnostics.hpp"
#include "../libslic3r.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <string_view>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <boost/log/trivial.hpp>
#include <nlohmann/json.hpp>

namespace Slic3r::MultiDiameter {
namespace {

void checkpoint(const std::function<void()> &cancel) { if (cancel) cancel(); }

PlanError failure(PlanErrorCode code, const std::string &message, PlanId id = 0,
    unsigned filament = invalid_tool, double z = -1.)
{
    return TowerPlanning::error(code, message, id, filament, z);
}

bool positive(double value) { return std::isfinite(value) && value > 0.; }

PlanId allocate_tower_demand(PlanId &last_id)
{
    if (last_id == std::numeric_limits<PlanId>::max())
        throw InvalidArgument("Tower demand identity range is exhausted.");
    return ++last_id;
}

// The profile ID identifies the base material even for a renamed or inherited preset.
// Silk, foamed and reinforced PLAs have other IDs despite sharing filament_type.
bool ordinary_rigid_tower_material(const PrintConfig &config, unsigned filament)
{
    if (filament >= config.filament_ids.size() || filament >= config.filament_type.size() ||
        config.filament_is_support.values.empty() || config.filament_soluble.values.empty() ||
        config.filament_is_support.get_at(filament) || config.filament_soluble.get_at(filament))
        return false;
    const auto &id = config.filament_ids.values[filament];
    const auto &type = config.filament_type.values[filament];
    return (type == "PLA" && (id == "00001" || id == "01001")) ||
           (type == "PETG" && (id == "00003" || id == "06002"));
}

bool valid_xy(const Vec2d &point)
{
    return point.allFinite() && point.cwiseAbs().maxCoeff() <
        unscale<double>(std::numeric_limits<coord_t>::max()) / 2.;
}

bool append_entity_footprint(const ExtrusionEntity &entity, const BoundingBox *window, Polygons &area)
{
    if (const auto *path = dynamic_cast<const ExtrusionPath *>(&entity)) {
        if (path->is_force_no_extrusion() || path->polyline.points.empty()) return true;
        // The square joins of polygons_covered_by_width can extend beyond half a bead.
        // A full width plus rounding slack conservatively bounds the swept centerline.
        if (window && !window->inflated(std::ceil(scaled<double>(path->width)) + 2.).overlap(path->polyline.bounding_box()))
            return true;
        path->polygons_covered_by_width(area, 0.f);
    } else if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(&entity)) {
        for (const auto &path : loop->paths)
            if (!append_entity_footprint(path, window, area)) return false;
    } else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath *>(&entity)) {
        for (const auto &path : multi->paths)
            if (!append_entity_footprint(path, window, area)) return false;
    } else if (const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(&entity)) {
        for (const auto *child : collection->entities)
            if (!child || !append_entity_footprint(*child, window, area)) return false;
    } else return false;
    return true;
}

bool is_tower_event(const PreparedExecutionInput &input, const ExecutionEvent &event)
{
    return event.deposition && event.deposition->path.index < input.paths.size() &&
        input.paths[event.deposition->path.index].tower_source.has_value();
}

PlanId source_identity_limit(const PreparedExecutionInput &input)
{
    PlanId result = 0;
    for (const auto &event : input.plan.events)
        if (!is_tower_event(input, event)) result = std::max(result, event.id);
    return result;
}

struct PlacedObstaclePath {
    std::shared_ptr<const ExtrusionEntity> entity;
    Point shift;
    PlanId event_id;
};

using ObstacleZRange = std::pair<double, double>;

ValidationResult append_obstacle(const PreparedExecutionInput &input, const ExecutionEvent &event,
    const Point &plate_origin, double tower_top, std::map<ObstacleZRange, std::vector<PlacedObstaclePath>> &groups)
{
    const auto &deposition = *event.deposition;
    if (deposition.path.index >= input.paths.size() || !event.layer)
        return failure(PlanErrorCode::InvalidReference, "A fixed tower source has no object/path binding.", event.id);
    const ExecutionObjectBinding *object = input.find_object(event.layer->object_id);
    if (!object || event.layer->instance_index >= object->instances.size())
        return failure(PlanErrorCode::InvalidReference, "A tower obstacle lost its placed instance.", event.id);
    const auto &binding = input.paths[deposition.path.index];
    if (!binding.entity)
        return failure(PlanErrorCode::InvalidReference, "A tower obstacle needs its immutable native entity.", event.id);
    const Point shift = object->instances[event.layer->instance_index].shift - plate_origin;
    const double bottom = deposition.cross_section == DepositionCrossSection::RoundBridge ?
        std::min(deposition.span.bottom_z, deposition.span.top_z - deposition.actual_height) : deposition.span.bottom_z;
    if (bottom >= tower_top) return std::nullopt;
    groups[{std::max(0., bottom), deposition.span.top_z}].push_back({binding.entity, shift, event.id});
    return std::nullopt;
}

ValidationResult append_obstacle_footprint(const PlacedObstaclePath &path, const BoundingBox &window, Polygons &polygons)
{
    BoundingBox local = window;
    if (local.defined) local.translate(-double(path.shift.x()), -double(path.shift.y()));
    Polygons area;
    if (!append_entity_footprint(*path.entity, local.defined ? &local : nullptr, area))
        return failure(PlanErrorCode::InvalidReference, "A tower obstacle contains unsupported native path geometry.", path.event_id);
    for (Polygon &polygon : area) polygon.translate(path.shift);
    polygons.insert(polygons.end(), std::make_move_iterator(area.begin()), std::make_move_iterator(area.end()));
    return std::nullopt;
}

struct Visit {
    const ExecutionEvent *source = nullptr;
    const TowerBand *band = nullptr;
    unsigned filament = invalid_tool;
    double z = 0.;
};

std::vector<Visit> visits_from_plan(const PreparedExecutionInput &input, const MultiDiameterTowerPlan &plan)
{
    std::map<PlanId, const ExecutionEvent *> sources;
    for (const auto &event : input.plan.events)
        if (event.deposition && !is_tower_event(input, event)) sources.emplace(event.id, &event);
    std::map<PlanId, const TowerBand *> bands;
    for (const auto &band : plan.bands) bands.emplace(band.id, &band);
    std::vector<Visit> result;
    result.reserve(plan.schedule.size());
    for (const auto &event : plan.schedule) {
        if (event.band_id != 0) {
            const auto *band = bands.at(event.band_id);
            result.push_back({nullptr, band, band->filament_id, band->span.top_z});
        } else {
            const auto found = sources.find(event.anchor_id);
            if (found != sources.end())
                result.push_back({found->second, nullptr, event.filament_id, found->second->print_z});
        }
    }
    return result;
}

struct VisitRun {
    size_t begin = 0, end = 0;
    FilamentChangeTopology topology;
    ExecutionFlushBudget budget;
};

using ReplayResult = std::variant<std::vector<VisitRun>, PlanError>;
ReplayResult replay_visits(const PrintConfig &config, const TowerPlanningInput &tower,
    const std::vector<Visit> &visits, const std::function<void()> &cancel)
{
    const ExecutionTowerFlushPolicy flush_policy(tower);
    std::vector<VisitRun> runs;
    PhysicalNozzleStateRecorder recorder(config.nozzle_diameter.size());
    int previous_nozzle = -1;
    for (size_t first = 0; first < visits.size();) {
        checkpoint(cancel);
        size_t end = first + 1;
        while (end < visits.size() && visits[end].filament == visits[first].filament) ++end;
        const auto *material = TowerPlanning::material(tower, visits[first].filament);
        if (!material)
            return failure(PlanErrorCode::InvalidMapping, "A tower replay use has no resolved material.");
        const int nozzle = int(material->nozzle.physical_nozzle_id);
        if (previous_nozzle < 0) previous_nozzle = nozzle;
        const auto topology = recorder.evaluate(int(visits[first].filament), previous_nozzle, nozzle);
        if (!topology)
            return failure(PlanErrorCode::InvalidTransaction, "Cannot replay a physical-nozzle material use.");
        double purge = 0.;
        for (size_t i = first; i < end && !visits[i].source; ++i)
            purge += visits[i].band->purge_volume;
        auto budget = execution_flush_budget(config, *topology, flush_policy, purge, first == 0);
        if (const auto *error = std::get_if<PlanError>(&budget)) return *error;
        runs.push_back({first, end, *topology, std::get<ExecutionFlushBudget>(budget)});
        if (!recorder.commit(*topology))
            return failure(PlanErrorCode::InvalidTransaction, "Cannot commit a candidate tower replay use.");
        previous_nozzle = nozzle;
        first = end;
    }
    return runs;
}

TowerBandReference band_reference(const MultiDiameterTowerPlan &plan, const TowerBand &band)
{
    const auto &slot = plan.slots.at(band.slot);
    return {band.id, slot.adhesion_category, slot.nozzle_diameter, slot.lane,
        band.kind, band.filament_id, band.span};
}

double tower_path_speed(const Print &print, const TowerBand &band, const TowerPath &path)
{
    const auto &config = print.config();
    const auto &region = print.default_region_config();
    const unsigned nozzle = get_physical_nozzle_index(config, band.filament_id);
    if (region.outer_wall_speed.values.empty() || region.sparse_infill_speed.values.empty() ||
        config.initial_layer_speed.values.empty() || config.filament_max_volumetric_speed.values.empty()) return -1.;
    const double role_speed = band.kind == TowerBandKind::OuterWall ?
        region.outer_wall_speed.get_at(nozzle) : region.sparse_infill_speed.get_at(nozzle);
    const double first_layer_speed = config.initial_layer_speed.get_at(nozzle);
    if (!std::isfinite(role_speed) || role_speed < 0. || !positive(config.wipe_tower_max_purge_speed.value) ||
        !std::isfinite(first_layer_speed) || first_layer_speed < 0.) return -1.;
    // Zero is native automatic speed: the explicit tower ceiling and material
    // volumetric limit still provide a real, finite positive export feedrate.
    double speed = config.wipe_tower_max_purge_speed.value;
    if (role_speed > 0.) speed = std::min(speed, role_speed);
    if (band.span.bottom_z <= EPSILON && first_layer_speed > 0.) speed = std::min(speed, first_layer_speed);
    const double flow_ratio = region.print_flow_ratio.value * config.filament_flow_ratio.get_at(band.filament_id);
    const double effective_mm3 = path.path.mm3_per_mm * flow_ratio;
    const double maximum_flow = config.filament_max_volumetric_speed.get_at(band.filament_id);
    if (!std::isfinite(maximum_flow) || maximum_flow < 0. || !positive(effective_mm3)) return -1.;
    if (positive(maximum_flow) && positive(effective_mm3)) speed = std::min(speed, maximum_flow / effective_mm3);
    return speed;
}

} // namespace

// A missing recipe must not make two different spools share one load-bearing lane.
// Keep declared category numbers for verified compatible recipes and for unambiguous lanes.
static std::map<unsigned, int> tower_adhesion_groups(const PrintConfig &config, const std::set<unsigned> &used)
{
    std::map<unsigned, int> groups;
    std::map<int, size_t> counts;
    std::set<int> reserved;
    for (unsigned f : used) {
        if (f >= config.filament_adhesiveness_category.size()) return {};
        const int category = config.filament_adhesiveness_category.values[f];
        if (category < 0) return {};
        ++counts[category];
        reserved.insert(category);
    }
    int next_private = 0;
    auto private_group = [&] {
        while (reserved.count(next_private)) ++next_private;
        return next_private++;
    };
    std::set<int> assigned_categories;
    std::map<std::pair<int, std::string>, int> compatible_groups;
    for (unsigned f : used) {
        const int category = config.filament_adhesiveness_category.values[f];
        if (counts.at(category) == 1) {
            groups.emplace(f, category);
        } else if (ordinary_rigid_tower_material(config, f)) {
            const auto key = std::make_pair(category, config.filament_type.values[f]);
            auto [group, inserted] = compatible_groups.emplace(key, category);
            if (inserted && !assigned_categories.insert(category).second) group->second = private_group();
            groups.emplace(f, group->second);
        } else {
            groups.emplace(f, private_group());
        }
    }
    return groups;
}

static int tower_wall_priority(const PrintConfig &config, unsigned filament)
{
    const bool special = (!config.filament_is_support.values.empty() && config.filament_is_support.get_at(filament)) ||
        (!config.filament_soluble.values.empty() && config.filament_soluble.get_at(filament)) ||
        (filament < config.filament_type.size() && config.filament_type.values[filament] == "TPU");
    return ordinary_rigid_tower_material(config, filament) ? 2 : (special ? 0 : 1);
}

static void configure_tower_width(const PrintConfig &config, TowerLayout &layout)
{
    layout.width = config.prime_tower_width.value;
    layout.brim_width = config.prime_tower_brim_width.value;
    layout.chamfer = config.prime_tower_enhance_type == PrimeTowerEnhanceType::pteChamfer;
    layout.framework = config.prime_tower_enable_framework.value;
    layout.purge = {config.wipe_tower_extra_flow.value / 100., config.wipe_tower_extra_spacing.value / 100.};
    layout.purge_start_offset = config.prime_tower_start_offset.value;
    layout.purge_start_ironing = config.prime_tower_start_ironing.value == PrimeTowerStartIroningType::ptsiReciprocating;
    layout.configured_width = layout.width;
    layout.automatic_width = WipeTowerPolicy::automatic_width(
        config.enable_prime_tower.value, config.prime_tower_rib_wall.value,
        config.prime_tower_enhance_type == PrimeTowerEnhanceType::pteCornerRib);
}

static ValidationResult configure_tower_materials(const PrintConfig &config, const std::set<unsigned> &seen,
    unsigned first, double print_flow_ratio, TowerPlanningInput &tower,
    bool automatic_support = false, const DynamicPrintConfig *bridge_profile = nullptr)
{
    const auto groups = tower_adhesion_groups(config, seen);
    tower.use_purge_as_support = automatic_support;
    for (unsigned filament : seen) {
        auto material = tower_material_from_config(config, filament, print_flow_ratio);
        if (const auto *error = std::get_if<PlanError>(&material)) return *error;
        auto spec = std::get<TowerMaterial>(material);
        if (tower.enabled && !groups.empty()) spec.adhesion_category = groups.at(filament);
        spec.auto_sparse_support = automatic_support && ordinary_rigid_tower_material(config, filament);
        // A colour change may reuse support only with an exact, qualified material row.
        if (spec.auto_sparse_support && !config.wipe_tower_no_sparse_layers.value &&
            filament < config.filament_is_support.size() && filament < config.filament_soluble.size())
            spec.support_profile_id = config.filament_ids.values[filament];
        if (bridge_profile && positive(tower.bridge_limit_mm))
            spec.qualified_bridge_span_mm = wipe_tower_bridge_span(*bridge_profile, filament, spec.nozzle.diameter);
        tower.materials.push_back(std::move(spec));
    }
    if (tower.enabled && !groups.empty()) {
        tower.common_shell = tower.fixed_shell = true;
        tower.shell_filament = tower.wall_filament != invalid_tool ? tower.wall_filament : first;
        if (config.prime_tower_enhance_type == PrimeTowerEnhanceType::pteCornerRib) {
            tower.layout.corner_rib_length = config.prime_tower_corner_rib_length.value;
            tower.layout.fillet_wall = config.prime_tower_fillet_wall.value;
        } else if (config.prime_tower_enhance_type == PrimeTowerEnhanceType::pteCone) {
            tower.layout.cone_angle = config.wipe_tower_cone_angle.value;
        }
    }
    return std::nullopt;
}

// Use the same wall centreline as the real bands, expanded by half a bead.
// Project the outside only. The inner holes are occupied by the purge lanes.
static ExPolygons preview_section(const TowerPlanningInput &tower, const MultiDiameterTowerPlan &blocks,
    float base, float z, float top)
{
    if (blocks.shell_slot != invalid_index && tower.layout.shaped_wall()) {
        const auto shell = TowerPlanning::wall_slot(blocks, blocks.shell_slot);
        // Project the same per-level movement limit from the first wall to this sample.
        auto loop = TowerPlanning::shell_contour(shell, tower.layout, base, base, base, top, {});
        if (z > base && !loop.empty())
            loop = TowerPlanning::shell_contour(shell, tower.layout, base, z, base, top, loop, (z - base) / base);
        if (!loop.is_valid()) return {};
        loop.make_counter_clockwise();
        // Round joins take an arc tolerance in scaled coordinates. Bound
        // preview tessellation to half a micron, independent of nozzle size.
        return offset_ex(loop, float(scale_(0.5 * shell.wall_width)), ClipperLib::jtRound, scale_(0.0005));
    }
    ExPolygons section;
    for (size_t i = 0; i < blocks.slots.size(); ++i) {
        const auto wall = TowerPlanning::wall_slot(blocks, i);
        section.emplace_back(Polygon::new_scale({wall.minimum, Vec2d(wall.maximum.x(), wall.minimum.y()),
            wall.maximum, Vec2d(wall.minimum.x(), wall.maximum.y())}));
        if (blocks.shell_slot != invalid_index) break;
    }
    return section;
}

static bool preview_brim(const TowerPlanningInput &tower, const MultiDiameterTowerPlan &blocks,
                         float priming_height, float top, ExPolygons &area, WipeTowerPreview *preview)
{
    if (tower.layout.brim_width == 0.) return true;
    for (size_t i = 0; i < blocks.slots.size(); ++i) {
        if (blocks.shell_slot != invalid_index && i != blocks.shell_slot) continue;
        const auto &slot = blocks.slots[i];
        const auto *owner = TowerPlanning::material(tower, slot.wall_filament);
        if (!owner) return false;
        const float base = std::min(top, priming_height > 0.f ? priming_height : float(owner->preferred_height));
        TowerPlanning::WallOffsets wall;
        if (TowerPlanning::first_layer_brim(tower.layout, blocks, i, base, top, wall)) return false;
        if (wall.paths.empty()) continue;
        const auto coverage = [&] {
            Polygons beads;
            ExtrusionPath path(erWipeTower, 0., float(slot.wall_width), base);
            for (const Polyline &line : wall.paths) {
                path.polyline = line;
                path.polygons_covered_by_width(beads, 0.f);
            }
            return union_ex(beads);
        };
        const auto brim = coverage();
        append(area, brim);
        if (!preview) continue;
        preview->brim_width = std::max<double>(preview->brim_width, wall.brim.width());
        preview->brim_mesh.merge(TriangleMesh(slices_to_mesh({brim}, 0., {base})));
        if (tower.layout.chamfer && top > base) {
            // All taper levels are subsets of the brim already in the footprint.
            std::vector<ExPolygons> slices;
            std::vector<float> grid;
            float z = base;
            while (z < top) {
                wall.taper(true);
                if (wall.paths.empty()) break;
                z = std::min(top, z + float(owner->preferred_height));
                grid.push_back(z);
                slices.push_back(coverage());
            }
            if (!slices.empty())
                preview->tower_mesh.merge(TriangleMesh(slices_to_mesh(slices, base, grid)));
        }
    }
    return true;
}

// A single cross-nozzle change occupies one interior lane before structural
// feedback. Bound its width at the thinnest legal purge band, then allow that
// entire width and the thickest legal band when bounding the required depth.
// The first width is frozen. Later conditioning can only add lanes or depth.
static Polygon minimum_change_hull(TowerPlanningInput tower, TowerPlanning::PreviewDemand demand)
{
    const auto &spec = *TowerPlanning::material(tower, demand.filament);
    const auto range = spec.nozzle.heights;
    if (!tower.fixed_shell || range.minimum <= EPSILON || range.maximum >= spec.line_width)
        return {};
    const double reference = tower.layout.width;
    const double min_width = tower.layout.automatic_width ? std::sqrt(reference * tower.layout.minimum_slot_depth) : reference;
    double inset = 0., back = std::numeric_limits<double>::infinity();
    // An automatic shell may be reassigned. Only retain bounds true for every owner.
    for (const auto &wall : tower.materials) {
        if (tower.wall_filament != invalid_tool && tower.wall_filament != wall.nozzle.filament_id) continue;
        tower.shell_filament = wall.nozzle.filament_id;
        tower.layout.width = reference;
        demand.height = range.minimum - EPSILON;
        MultiDiameterTowerPlan widest;
        if (!TowerPlanning::size_preview_slots(tower, {demand}, true, widest)) return {};
        const double depth = TowerPlanning::required_slot_depth(spec, tower.layout, wall.line_width,
            widest.slots.front().interior_width, range.maximum + EPSILON, demand.volume, demand.first_layer);
        if (!positive(depth)) return {};
        // The convex hull of the outer centreline encloses this rectangle even
        // with corner ribs. Ignore bead width, rib reach and all support lanes.
        inset = std::max(inset, 0.5 * wall.line_width);
        back = std::min(back, std::max(depth, tower.layout.minimum_slot_depth) - 0.5 * wall.line_width);
    }
    if (!std::isfinite(back) || min_width <= 2. * inset || back <= inset) return {};
    return Polygon::new_scale({{inset, inset}, {min_width - inset, inset}, {min_width - inset, back}, {inset, back}});
}

// The wall tool also prints the solid fill. Count changes at a shared
// boundary, not every tool visit over the whole height of the object.
static void estimate_shared_shell_transition(const WipeTowerPreviewInput::FillTransition &roles,
    const TowerMaterial &w, const TowerMaterial &s, double tail,
    TowerPlanning::PreviewDemand &wall, TowerPlanning::PreviewDemand &sparse)
{
    if (roles.grouped_shell && wall.height + EPSILON >= s.nozzle.heights.minimum) {
        // Each material needs one visit. A modifier or the top shell can end a
        // sparse band after one wall step, even with a taller nominal fill band.
        sparse.height = std::max(wall.height, s.nozzle.heights.minimum);
        return;
    }
    // Staggered objects may return to the sparse tool one wall step later.
    // If that step cannot carry a legal band, the two visits need distinct lanes.
    const bool split = roles.staggered_tops && wall.height + EPSILON < s.nozzle.heights.minimum;
    // A modifier can return to the shell after the last sparse visit when
    // a sparse band spans a whole number of wall steps.
    const double steps = std::round(sparse.height / wall.height);
    const bool return_to_wall = roles.has_modifiers && steps >= 2. &&
                                std::abs(sparse.height - steps * wall.height) <= EPSILON;
    wall.visits = roles.copies + (return_to_wall ? 1 : 0);
    // A consecutive wall-only step can be combined with the next one up to
    // the legal purge height. An intervening change breaks that interval.
    wall.shared_height = return_to_wall || split ? wall.height : std::min(2. * wall.height, w.nozzle.heights.maximum);
    sparse.separate_lane = split;
    sparse.visits = roles.copies - (split ? 1 : 0);
    sparse.shared_height = tail + EPSILON >= s.nozzle.heights.minimum ? tail : sparse.height;
}

// Sample only the boundary between sparse fill and the top shell. A full
// solid band can finish at the same Z as the last sparse fill of every
// instance. A short residual band can also force a second sparse lane.
static void estimate_fill_transition(const WipeTowerPreviewInput &snapshot, TowerPlanningInput &tower,
                                     std::vector<TowerPlanning::PreviewDemand> &primary,
                                     std::vector<TowerPlanning::PreviewDemand> &potential)
{
    const auto &roles = snapshot.fill_transition;
    if (roles.copies < 2 || !tower.fixed_shell) return;
    auto demand = [&](unsigned id) {
        return std::find_if(primary.begin(), primary.end(), [id](const auto &d) { return d.filament + 1 == id; });
    };
    auto wall = demand(roles.wall), sparse = demand(roles.sparse), solid = demand(roles.solid);
    if (wall == primary.end() || sparse == primary.end() || solid == primary.end()) return;
    const auto &w = *TowerPlanning::material(tower, wall->filament);
    const auto &s = *TowerPlanning::material(tower, sparse->filament);
    const auto &t = *TowerPlanning::material(tower, solid->filament);
    if (w.adhesion_category != s.adhesion_category || s.adhesion_category != t.adhesion_category ||
        wall->height >= sparse->height || (wall != solid && sparse->height >= solid->height)) return;

    const double step = solid->height;
    const double layers = std::round(snapshot.height / step);
    const int shell = multi_nozzle_top_shell_layers(snapshot.config, t.nozzle.diameter, roles.top_layers);
    if (layers <= shell + 1 || std::abs(snapshot.height - layers * step) > EPSILON) return;
    const double boundary = (layers - shell) * step;
    // The last sparse interval may be shortened to land on the solid grid.
    const double tail = boundary - std::floor((boundary + EPSILON) / sparse->height) * sparse->height;
    if (wall == solid) {
        estimate_shared_shell_transition(roles, w, s, tail, *wall, *sparse);
    } else {
        const double preceding = boundary - step;
        const double phase = preceding - std::floor((preceding + EPSILON) / sparse->height) * sparse->height;
        const double gap = std::min(phase, sparse->height - phase);
        const bool split = gap > EPSILON && gap + EPSILON < s.nozzle.heights.minimum;
        if (split) {
            wall->visits = roles.copies;
            wall->shared_height = w.nozzle.heights.maximum;
            sparse->separate_lane = true;
        }
        sparse->visits = solid->visits = roles.copies;
        sparse->shared_height = tail + EPSILON >= s.nozzle.heights.minimum ? tail :
                                split ? sparse->height : s.nozzle.heights.maximum;
        solid->shared_height = t.nozzle.heights.maximum;
    }
    tower.shell_filament = solid->filament;
    // When every role has an explicit tool the default object extruder can
    // appear in the plate's candidate list without ever printing a path.
    const auto unused = [&](const auto &d) {
        const unsigned id = d.filament + 1;
        return id != roles.wall && id != roles.sparse && id != roles.solid;
    };
    primary.erase(std::remove_if(primary.begin(), primary.end(), unused), primary.end());
    potential.erase(std::remove_if(potential.begin(), potential.end(), unused), potential.end());
}

static WipeTowerPreview estimate_execution_tower(const WipeTowerPreviewInput &snapshot, bool reserve_lanes)
{
    using TowerPlanning::PreviewDemand;
    const PrintConfig &config = snapshot.config;
    WipeTowerPreview preview;
    preview.source = WipeTowerPreview::Source::Pending;
    std::set<unsigned> tools;
    for (unsigned id : snapshot.physical_filament_ids) {
        if (!id || id > config.filament_diameter.size()) return preview;
        tools.insert(id - 1);
    }
    if (tools.empty() || tools.size() != snapshot.filaments_count) return preview;
    TowerPlanningInput tower;
    auto seen = tools;
    if (config.wipe_tower_filament.value > 0) {
        tower.wall_filament = unsigned(config.wipe_tower_filament.value - 1);
        seen.insert(tower.wall_filament);
    }
    if (configure_tower_materials(config, seen, *tools.begin(), snapshot.print_flow_ratio, tower)) return preview;
    configure_tower_width(config, tower.layout);
    // An estimate must remain visible even beyond the bed. Only bound scaled coordinates here.
    const double limit = unscale<double>(std::numeric_limits<coord_t>::max()) / 4.;
    tower.layout.maximum_depth = limit;
    const double rib = tower.layout.corner_rib_length.value_or(0.);
    if (!std::isfinite(rib) || rib < 0. || rib >= limit || tower.layout.width >= limit ||
        TowerPlanning::validate_shell_options(tower)) return preview;

    const int subdivision = config.printer_variant.value.empty() ? 1 : layer_grid_subdivision(config);
    auto band_height = [&](const TowerMaterial &material, double authored) {
        const double grid = authored / subdivision;
        const auto &nozzle = material.nozzle;
        return std::clamp(grid * nozzle_layer_band_size(config, nozzle.diameter, grid),
                          nozzle.heights.minimum, nozzle.heights.maximum);
    };
    const bool prime_all = config.single_extruder_multi_material_priming.value;
    double priming_height = 0.;
    if (prime_all)
        for (unsigned f : tools)
            priming_height = std::max(priming_height, TowerPlanning::material(tower, f)->nozzle.heights.minimum);

    // Only a disjoint stack gives a useful first material and change heights.
    // Otherwise sample every used material once, without assuming an exact order.
    std::map<unsigned, double> destinations;
    double top = snapshot.height;
    if (snapshot.stack.empty()) {
        for (unsigned f : tools) destinations[f] = top;
    } else {
        top = priming_height;
        for (size_t i = 1; i < snapshot.stack.size(); ++i) {
            const auto [bottom, id] = snapshot.stack[i];
            if (!id || !tools.count(id - 1)) return preview;
            const double h = band_height(*TowerPlanning::material(tower, id - 1), snapshot.layer_height);
            top = std::min(snapshot.height, (config.wipe_tower_no_sparse_layers.value ? top : bottom) + h);
            destinations[id - 1] = top;
        }
    }

    std::vector<PreviewDemand> primary, potential;
    std::pair<int, double> best{-1, -1.};
    const size_t count = config.filament_diameter.size();
    for (unsigned f : tools) {
        const auto &spec = *TowerPlanning::material(tower, f);
        const unsigned nozzle = spec.nozzle.physical_nozzle_id;
        const auto volume = execution_tower_conditioning_volume(config, f, nozzle);
        if (!volume) return preview;
        const double h = band_height(spec, snapshot.layer_height);
        double target = *volume;
        // Only replacements in the same physical nozzle consume matrix flush on the tower.
        if (config.purge_in_prime_tower.value) {
            const auto matrix = get_flush_volumes_matrix(config.flush_volumes_matrix.values, nozzle,
                config.nozzle_diameter.size(), count);
            if (matrix.size() == count * count)
                for (unsigned from : tools)
                    if (from != f && TowerPlanning::material(tower, from)->nozzle.physical_nozzle_id == nozzle)
                        target = std::max(target, matrix[size_t(from) * count + f] * config.flush_multiplier.value);
        }
        const bool destination = destinations.count(f) && positive(target);
        if (destination || (prime_all && positive(*volume))) {
            if (tower.fixed_shell && tower.wall_filament == invalid_tool) {
                const auto rank = std::make_pair(tower_wall_priority(config, f), destination ? destinations.at(f) : priming_height);
                if (rank > best) {
                    best = rank;
                    tower.shell_filament = f;
                }
            }
            if (destination) {
                PreviewDemand demand{f, h, target, destinations.at(f) <= h + EPSILON};
                if (reserve_lanes && !demand.first_layer) {
                    // Consecutive fine layers may revisit a material before the
                    // previous lane can grow by its minimum legal layer height.
                    const double step = snapshot.layer_height / subdivision;
                    if (!positive(step)) return preview;
                    const double minimum = spec.nozzle.heights.minimum;
                    const double lanes = std::ceil((minimum - EPSILON) / step);
                    demand.lanes = size_t(std::clamp(lanes, 1., double(tower.layout.max_slots_per_group)));
                    demand.height = std::min(h, std::max(step, minimum));
                }
                primary.push_back(demand);
            }
            if (prime_all && positive(*volume)) primary.push_back({f, priming_height, *volume, true});
        }
        // Supporting a later change can interrupt the startup material and
        // create an extra conditioning visit. A compact tower skips that gap.
        if (!config.wipe_tower_no_sparse_layers.value && positive(target))
            potential.push_back({f, std::min(h, spec.preferred_height), target});
    }
    if (primary.empty()) return {};
    // The placement hull already includes the normal transition estimate.
    // Do not charge all same-height visits again on each parallel lane.
    if (!reserve_lanes) estimate_fill_transition(snapshot, tower, primary, potential);
    MultiDiameterTowerPlan blocks;
    if (!TowerPlanning::size_preview_slots(tower, primary, true, blocks) || tower.layout.width >= limit) return preview;

    const auto &wall = *TowerPlanning::material(tower, blocks.slots.at(
        blocks.shell_slot == invalid_index ? 0 : blocks.shell_slot).wall_filament);
    const float height = float(top);
    const float base = float(std::min(top, prime_all ? priming_height : wall.preferred_height));
    if (!positive(base) || !positive(height)) return preview;
    if (reserve_lanes) {
        ExPolygons area = preview_section(tower, blocks, base, base, height);
        append(area, preview_section(tower, blocks, base, height, height));
        if (!area.empty() && preview_brim(tower, blocks, float(priming_height), height, area, nullptr))
            preview.estimated_hull = Geometry::convex_hull(area);
        return preview;
    }
    std::vector<float> grid{base};
    // A few sections show the taper without building a layer stack when the tower moves.
    if (height > base + EPSILON) {
        const int steps = tower.layout.shaped_wall() ? int(std::clamp(std::round((height - base) / base), 1.f, 8.f)) : 1;
        for (int i = 1; i <= steps; ++i) grid.push_back(i == steps ? height : base + (height - base) * i / steps);
    }
    std::vector<ExPolygons> slices;
    for (float z : grid)
        slices.push_back(preview_section(tower, blocks, base, z, height));
    if (slices.front().empty()) return preview;
    preview.tower_mesh = TriangleMesh(slices_to_mesh(slices, 0., grid));
    if (preview.tower_mesh.empty()) return preview;
    preview.body_width = tower.layout.width;
    preview.common_shell = blocks.shell_slot != invalid_index;
    preview.source = WipeTowerPreview::Source::MixedEstimate;
    for (const auto &section : slices) append(preview.projected_area, section);
    if (!preview_brim(tower, blocks, float(priming_height), height, preview.projected_area, &preview)) {
        WipeTowerPreview pending;
        pending.source = WipeTowerPreview::Source::Pending;
        return pending;
    }
    preview.projected_area = union_ex(preview.projected_area);
    const auto bounds = preview.tower_mesh.bounding_box();
    preview.offset = bounds.min.head<2>();
    preview.size = bounds.size();
    preview.estimated_hull = preview.brim_width > 0. ? Geometry::convex_hull(preview.projected_area) : preview.tower_mesh.convex_hull();
    if (snapshot.confirmed_stack_change && snapshot.stack.size() == 2 && tools.size() == 2 &&
        !prime_all && primary.size() == 1 && tower.materials.size() == 2 &&
        tower.materials.front().nozzle.physical_nozzle_id != tower.materials.back().nozzle.physical_nozzle_id)
        preview.minimum_hull = minimum_change_hull(tower, primary.front());

    // Freeze the first automatic width, exactly as coordinate_tower_demands does.
    // Keep this second envelope out of the placement mesh and hard validation.
    if (!potential.empty()) {
        potential.insert(potential.end(), primary.begin(), primary.end());
        MultiDiameterTowerPlan extra;
        if (TowerPlanning::size_preview_slots(tower, potential, false, extra) &&
            extra.slots.back().maximum.y() > blocks.slots.back().maximum.y() + EPSILON) {
            ExPolygons area = preview_section(tower, extra, base, base, height);
            append(area, preview_section(tower, extra, base, height, height));
            if (!preview_brim(tower, extra, float(priming_height), height, area, nullptr)) return preview;
            append(area, preview.projected_area);
            preview.potential_area = union_ex(area);
            preview.potential_hull = Geometry::convex_hull(preview.potential_area);
        }
    }
    return preview;
}

WipeTowerPreview estimate_execution_tower(const WipeTowerPreviewInput &snapshot)
{
    return estimate_execution_tower(snapshot, false);
}

Polygon mixed_tower_placement_hull(const WipeTowerPreviewInput &snapshot)
{
    // A known stack has explicit change heights. Compact towers do not
    // follow every source layer. Keep the normal estimate for both cases.
    if (!snapshot.stack.empty() || snapshot.config.wipe_tower_no_sparse_layers.value) return {};
    return estimate_execution_tower(snapshot, true).estimated_hull;
}

std::optional<TowerPurgeStart> execution_tower_start(const PrintConfig &config, const TowerBand &band,
    const ExecutionPathBinding &binding, const ExecutionDeposition &deposition)
{
    if (!binding.tower_source || !binding.tower_source->purge) return std::nullopt;
    const bool iron = config.prime_tower_start_ironing.value == PrimeTowerStartIroningType::ptsiReciprocating;
    // A purge assigned to a closed wall must not leave an open seam.
    const auto &line = band.paths.at(binding.tower_source->path_index).path.polyline;
    const double offset = band.kind == TowerBandKind::Interior ? config.prime_tower_start_offset.value : 0.;
    const auto start = TowerPlanning::purge_start_points(line, offset, iron);
    if (!start) return std::nullopt;
    TowerPurgeStart motion;
    motion.origin = line.points.front();
    motion.entry = start->entry;
    motion.tip = start->tip;
    if (!motion.ironing()) return motion;
    if (config.travel_speed.values.empty() || config.retraction_speed.values.empty() ||
        config.deretraction_speed.values.empty() || config.retraction_length.values.empty())
        return std::nullopt;
    const unsigned filament = deposition.nozzle.filament_id;
    const double travel = config.travel_speed.get_at(deposition.nozzle.physical_nozzle_id);
    const double limit = deposition.bed_contact ? config.initial_layer_travel_speed.get_abs_value(travel) : travel;
    const double speed = std::floor(config.retraction_speed.get_at(filament) + 0.5);
    const double restore = std::floor(config.deretraction_speed.get_at(filament) + 0.5);
    const double retract = config.retraction_length.get_at(filament);
    const double stroke_speed = speed > 0. ? speed : binding.speed_mm_s;
    motion.back_speed = std::min(limit, stroke_speed * 0.25);
    motion.return_speed = std::min(limit, stroke_speed * 0.10);
    // Firmware retract/recover macros can prime extra material. Only request
    // a balanced E pair when the writer controls both distances.
    if (!config.use_firmware_retraction.value && speed > 0. && retract > 0.001) {
        motion.retract_mm = retract;
        motion.retract_seconds = retract / speed + retract / (restore > 0. ? restore : speed);
    }
    return motion;
}

std::optional<int> common_tower_shell_category(const PrintConfig &config, std::vector<unsigned> filaments)
{
    if (filaments.empty()) return std::nullopt;
    const unsigned wall = config.wipe_tower_filament.value > 0 ? unsigned(config.wipe_tower_filament.value - 1) : filaments.front();
    std::set<unsigned> used(filaments.begin(), filaments.end());
    used.insert(wall);
    const auto groups = tower_adhesion_groups(config, used);
    if (groups.empty()) return std::nullopt;
    const int category = groups.at(wall);
    return std::all_of(groups.begin(), groups.end(), [&](const auto &entry) { return entry.second == category; }) ? -1 : category;
}

std::vector<std::pair<Vec2f, Vec2f>> execution_tower_wall_segments(
    const TowerBand &band, const Vec2d &nozzle_offset)
{
    std::vector<std::pair<Vec2f, Vec2f>> segments;
    if (band.kind != TowerBandKind::OuterWall) return segments;
    for (const TowerPath &path : band.paths) {
        if (is_wall_offset(path.kind)) continue;
        const Points &points = path.path.polyline.points;
        for (size_t i = 1; i < points.size(); ++i) {
            const Vec2f from = (unscale(points[i - 1]) - nozzle_offset).cast<float>();
            const Vec2f to = (unscale(points[i]) - nozzle_offset).cast<float>();
            if ((to - from).squaredNorm() > 0.f) segments.emplace_back(from, to);
        }
    }
    return segments;
}

static ExecutionTowerSourceResult collect_tower_source(const Print &print,
    const PreparedExecutionInput &input, const ExecutionTowerSettings &settings,
    const std::function<void()> &cancel, bool include_source_demands)
{
    checkpoint(cancel);
    const PrintConfig &config = print.config();
    TowerPlanningInput tower;
    tower.stamp = input.plan.stamp;
    PlanId next_id = source_identity_limit(input);
    if (next_id > std::numeric_limits<PlanId>::max() - config.filament_diameter.size() - 2)
        return failure(PlanErrorCode::InvalidIdentity, "Tower lifecycle identity range is exhausted.");
    std::vector<unsigned> used;
    std::vector<Visit> source_visits;
    std::set<unsigned> seen;
    for (const ExecutionEvent &event : input.plan.events) {
        checkpoint(cancel);
        if (!event.deposition || is_tower_event(input, event)) continue;
        const auto &deposition = *event.deposition;
        const unsigned filament = deposition.nozzle.filament_id;
        if (deposition.bed_contact)
            tower.bed_layer_heights.try_emplace(deposition.nozzle.physical_nozzle_id, event.print_z);
        if (seen.insert(filament).second) used.push_back(filament);
        if (source_visits.empty() || source_visits.back().filament != filament)
            source_visits.push_back({&event, nullptr, filament, event.print_z});
        tower.anchors.push_back({event.id, event.print_z, filament, TowerAnchorKind::Source});
    }
    if (tower.anchors.empty())
        return failure(PlanErrorCode::MissingPath, "Tower coordination requires a nonempty fixed source sequence.");
    const bool priming = config.enable_prime_tower.value && config.single_extruder_multi_material_priming.value;
    const bool finish = settings.finish_filament != invalid_tool || settings.finish_volume != 0. || settings.finish_z != 0.;
    if (finish && !config.enable_prime_tower.value)
        return failure(PlanErrorCode::UnsupportedMode, "An explicitly requested finishing tower task requires the prime tower to be enabled.");
    tower.enabled = config.enable_prime_tower.value && (used.size() > 1 || priming || finish);
    if (finish) {
        if (settings.finish_filament == invalid_tool || !positive(settings.finish_volume) ||
            !positive(settings.finish_z) || settings.finish_z < tower.anchors.back().print_z)
            return failure(PlanErrorCode::InvalidEvent, "A finishing tower purge needs a material, positive volume and Z at or above the fixed source sequence.");
        seen.insert(settings.finish_filament);
    }
    if (tower.enabled && config.wipe_tower_filament.value > 0) {
        tower.wall_filament = unsigned(config.wipe_tower_filament.value - 1);
        seen.insert(tower.wall_filament);
    }
    // Record the actual projected material/nozzle rows on the source snapshot even when
    // the dense plan wins. This allows export validation to detect changed bridge spans.
    const auto *bridge_profile = execution_tower_profile_context(print, input);
    const bool automatic_support = tower.enabled &&
        input.has_model_plan() && !print.get_no_check_flag() && !config.machine_is_belt && !input.object_path_conflict;
    if ((bridge_profile || automatic_support) && positive(config.wipe_tower_bridging.value))
        tower.bridge_limit_mm = config.wipe_tower_bridging.value;
    if (auto error = configure_tower_materials(config, seen, used.front(), print.default_region_config().print_flow_ratio.value,
            tower, automatic_support, (bridge_profile || automatic_support) ? &print.full_print_config() : nullptr))
        return *error;
    if (priming) {
        double lower = 0., upper = tower.anchors.front().print_z;
        for (unsigned filament : used) {
            const auto &material = *TowerPlanning::material(tower, filament);
            lower = std::max(lower, material.nozzle.heights.minimum);
            upper = std::min(upper, material.nozzle.heights.maximum);
        }
        if (lower > upper + EPSILON)
            return failure(PlanErrorCode::NoLegalBandCover, "All-material priming has no common legal bed height before the first source task.");
        const double z = std::min(lower, upper);
        std::vector<TowerAnchor> priming_anchors;
        for (unsigned filament : used) {
            const auto &material = *TowerPlanning::material(tower, filament);
            const auto volume = execution_tower_conditioning_volume(config, filament, material.nozzle.physical_nozzle_id);
            if (!volume) return failure(PlanErrorCode::InvalidTransaction, "Priming has an invalid material conditioning volume.");
            if (*volume == 0.) continue;
            const PlanId id = ++next_id;
            priming_anchors.push_back({id, z, filament, TowerAnchorKind::Priming});
            tower.demands.push_back({id, id, id, filament, *volume});
        }
        tower.anchors.insert(tower.anchors.begin(), priming_anchors.begin(), priming_anchors.end());
    }
    if (finish) {
        const PlanId id = ++next_id;
        tower.anchors.push_back({id, settings.finish_z, settings.finish_filament, TowerAnchorKind::Finish});
        tower.demands.push_back({id, id, id, settings.finish_filament, settings.finish_volume});
    }

    // Compare real tower visits, including a fixed order when reconstructing a frozen plan.
    const bool choose_wall_from_visits = tower.fixed_shell && tower.wall_filament == invalid_tool;
    const bool no_sparse = tower.enabled && config.wipe_tower_no_sparse_layers.value;
    if (include_source_demands || choose_wall_from_visits || no_sparse) {
        auto replay = replay_visits(config, tower, source_visits, cancel);
        if (const auto *error = std::get_if<PlanError>(&replay)) return *error;
        std::pair<int, double> best_visit{-1, -1.};
        auto consider_wall = [&](unsigned filament, double z) {
            if (!choose_wall_from_visits) return;
            const int priority = tower_wall_priority(config, filament);
            const auto rank = std::make_pair(priority, z);
            if (rank > best_visit) {
                best_visit = rank;
                tower.shell_filament = filament;
            }
        };
        // Priming and finishing have their own positive purge demands and real visits.
        for (const TowerAnchor &anchor : tower.anchors)
            if (anchor.kind != TowerAnchorKind::Source) consider_wall(anchor.filament_id, anchor.print_z);
        for (const auto &run : std::get<std::vector<VisitRun>>(replay)) {
            if (run.budget.requested_tower_volume <= 0.) continue;
            const auto &visit = source_visits[run.begin];
            consider_wall(visit.filament, visit.z);
            if (include_source_demands) {
                const PlanId id = allocate_tower_demand(next_id);
                tower.demands.push_back({id, id, visit.source->id, visit.filament, run.budget.requested_tower_volume});
            }
        }
        if (no_sparse) {
            const auto &runs = std::get<std::vector<VisitRun>>(replay);
            compact_tower_layers(tower, !runs.empty() && runs.front().budget.requested_tower_volume > 0.);
        }
        if (choose_wall_from_visits && seen.count(settings.preferred_shell_filament))
            tower.shell_filament = settings.preferred_shell_filament;
    }

    if (tower.fixed_shell)
        tower.shell_adhesion_category = TowerPlanning::material(tower, tower.shell_filament)->adhesion_category;

    if (config.printable_area.values.size() < 3)
        return failure(PlanErrorCode::InvalidReference, "Tower coordination requires the real usable bed polygon.");
    Polygon bed;
    Vec2d minimum = config.printable_area.values.front(), maximum = minimum;
    for (const auto &point : config.printable_area.values) {
        if (!valid_xy(point)) return failure(PlanErrorCode::InvalidReference, "The tower bed contains invalid scaled coordinates.");
        minimum = minimum.cwiseMin(point); maximum = maximum.cwiseMax(point);
        bed.points.push_back(Point::new_scale(point));
    }
    const auto &exclusion_points = config.bed_exclude_area.values;
    // Both our presets and Bambu use a single origin point for no exclusions.
    // Normalize that sentinel like an empty list; real areas still need four points.
    const bool no_exclusions_sentinel = exclusion_points.size() == 1 &&
        exclusion_points.front().x() == 0. && exclusion_points.front().y() == 0.;
    const size_t exclusion_count = no_exclusions_sentinel ? 0 : exclusion_points.size();
    if (exclusion_count % 4 != 0)
        return failure(PlanErrorCode::InvalidReference, "Tower bed exclusions must contain complete rectangle groups.");
    Polygons exclusions;
    for (size_t first = 0; first < exclusion_count; first += 4) {
        Polygon excluded;
        for (size_t j = first; j < first + 4; ++j) {
            if (!valid_xy(exclusion_points[j]))
                return failure(PlanErrorCode::InvalidReference, "Tower bed exclusion contains invalid scaled coordinates.");
            excluded.points.push_back(Point::new_scale(exclusion_points[j]));
        }
        exclusions.push_back(std::move(excluded));
    }
    tower.bed_area = diff_ex(Polygons{bed}, exclusions);
    // Disabled tower state participates in the shared residency/volume rules,
    // but unused placement and mesh coverage cannot make a legal no-tower job
    // fail. Retain the real bed while leaving the canonical empty layout.
    if (!tower.enabled) return tower;
    if (config.wipe_tower_x.values.empty() || config.wipe_tower_y.values.empty() || print.get_plate_index() < 0)
        return failure(PlanErrorCode::InvalidReference, "Tower placement has no current plate coordinates.");
    tower.layout.origin = Vec2d(config.wipe_tower_x.get_at(size_t(print.get_plate_index())),
        config.wipe_tower_y.get_at(size_t(print.get_plate_index())));
    configure_tower_width(config, tower.layout);
    tower.layout.rotation_degrees = config.wipe_tower_rotation_angle.value;
    tower.layout.maximum_depth = (maximum - minimum).norm();
    return tower;
}

static BoundingBox tower_obstacle_window(const MultiDiameterTowerPlan &plan)
{
    BoundingBox window;
    for (const TowerBand &band : plan.bands) window.merge(get_extents(band.area));
    return window;
}

static ValidationResult collect_tower_obstacles(const PreparedExecutionInput &input, std::vector<TowerObstacle> &obstacles,
    const BoundingBox &window, double tower_top, const std::function<void()> &cancel)
{
    const auto start = std::chrono::steady_clock::now();
    const Point plate_origin = Point::new_scale(input.source_plate_origin.head<2>());
    std::map<ObstacleZRange, std::vector<PlacedObstaclePath>> groups;
    for (const ExecutionEvent &event : input.plan.events) {
        checkpoint(cancel);
        if (!event.deposition || is_tower_event(input, event)) continue;
        if (auto error = append_obstacle(input, event, plate_origin, tower_top, groups)) return error;
    }
    for (auto &[range, paths] : groups) {
        checkpoint(cancel);
        const ZSpan span{range.first, range.second, range.second - range.first};
        Polygons footprints;
        for (const auto &path : paths) {
            checkpoint(cancel);
            if (auto error = append_obstacle_footprint(path, window, footprints)) return error;
        }
        ExPolygons area = union_ex(footprints);
        if (!area.empty()) obstacles.push_back({std::move(area), span});
    }
    BOOST_LOG_TRIVIAL(info) << "[K3 tower source obstacles] groups=" << groups.size()
        << " elapsed_ms=" << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    return std::nullopt;
}

ValidationResult check_execution_tower_obstacles(const PreparedExecutionInput &input,
    TowerPathOverlap &overlap, const std::function<void()> &cancel)
{
    if (!input.tower_plan || !input.tower_input)
        return failure(PlanErrorCode::InvalidReference, "Missing final tower plan or source.");
    const auto &plan = *input.tower_plan;
    if (plan.bands.empty()) return std::nullopt;
    // The placed bands include the rotated wall, corner ribs, brim and purge paths.
    std::vector<TowerObstacle> obstacles;
    if (auto error = collect_tower_obstacles(input, obstacles, tower_obstacle_window(plan), plan.maximum_z, cancel))
        return error;
    return check_tower_obstacles(plan, obstacles, &overlap, cancel);
}

ExecutionTowerSourceResult execution_tower_source_input(const Print &print,
    const PreparedExecutionInput &input, const ExecutionTowerSettings &settings,
    const std::function<void()> &cancel, bool include_source_demands)
{
    return collect_tower_source(print, input, settings, cancel, include_source_demands);
}

namespace {

template<class Range, class Row>
void write_tower_rows(std::ostream &out, const Range &items, Row row)
{
    out << '[';
    size_t index = 0;
    for (const auto &item : items) {
        if (index != 0) out << ',';
        out << '\n' << row(item, index++);
    }
    out << ']';
}

const char *tower_path_name(TowerPathKind kind)
{
    switch (kind) {
    case TowerPathKind::Purge:           return "purge";
    case TowerPathKind::SupportFill:     return "support_fill";
    case TowerPathKind::MaterialContact: return "material_contact";
    case TowerPathKind::FinishFill:      return "finish_fill";
    case TowerPathKind::OuterWall:       return "outer_wall";
    case TowerPathKind::Brim:            return "brim";
    case TowerPathKind::Chamfer:         return "chamfer";
    }
    return "unknown";
}

// Frozen event ids in the final snapshot match K3_EXECUTION_PATH in the export.
// Volume fields except geometric_mm3 include the effective extrusion ratio.
void write_tower_diagnostics(std::ostream &out, const Print &print,
    const PreparedExecutionInput &input, size_t coordination_attempts, const nlohmann::json &order_selection)
{
    using Json = nlohmann::json;
    const auto &tower = *input.tower_input;
    const auto &plan = *input.tower_plan;
    const auto &layout = tower.layout;
    Json placement = {{"origin_mm", {layout.origin.x(), layout.origin.y()}}, {"rotation_deg", layout.rotation_degrees},
        {"width_mm", layout.width}, {"configured_width_mm", layout.configured_width}, {"automatic_width", layout.automatic_width},
        {"slot_gap_mm", plan.shell_slot == invalid_index ? layout.slot_gap : 0.}, {"minimum_slot_depth_mm", layout.minimum_slot_depth},
        {"planned_depth_mm", plan.slots.empty() ? 0. : plan.slots.back().maximum.y()}, {"attempts", plan.layout_attempts}};
    placement["common_shell"] = plan.shell_slot != invalid_index;
    placement["brim_width_mm"] = layout.brim_width;
    placement["purge_flow_ratio"] = layout.purge.flow;
    placement["purge_spacing_ratio"] = layout.purge.spacing;
    if (plan.shell_slot != invalid_index) {
        placement["shell_slot"] = plan.shell_slot;
        if (layout.corner_rib_length) placement["corner_rib_length_mm"] = *layout.corner_rib_length;
        if (layout.fillet_wall) placement["fillet_wall"] = true;
        if (layout.cone_angle > 0.) placement["cone_angle_deg"] = layout.cone_angle;
        if (layout.chamfer) placement["chamfer"] = true;
        if (layout.framework) placement["framework"] = true;
    }
    if (plan.shell_slot != invalid_index && tower.shell_adhesion_category >= 0)
        placement["shell_adhesion_category"] = tower.shell_adhesion_category;
    if (tower.fixed_shell) {
        placement["fixed_shell"] = true;
        placement["shell_filament"] = tower.shell_filament;
        placement["use_purge_as_support"] = tower.use_purge_as_support;
        if (tower.source_aligned_support) placement["source_aligned_support"] = true;
        if (tower.merge_structure_layers) placement["merge_structure_layers"] = true;
        if (plan.purge_grid) placement["purge_grid"] = true;
        placement["per_layer_shell"] = tower.per_layer_shell;
    }
    if (!tower.grouped_support_anchors.empty()) placement["same_layer_support"] = true;
    if (tower.independent_mixed_walls) placement["independent_mixed_walls"] = true;
    placement["compact_structure"] = tower.compact_structure;
    placement["bridge_limit_mm"] = tower.bridge_limit_mm;
    if (!plan.footprint.empty()) {
        const BoundingBox box = get_extents(plan.footprint);
        placement["swept_bounds_mm"] = {unscale<double>(box.min.x()), unscale<double>(box.min.y()),
            unscale<double>(box.max.x()), unscale<double>(box.max.y())};
    }
    out << "{\"schema_version\":1,\"kind\":\"tower\",\"plate_index\":" << print.get_plate_index()
        << ",\"owner_id\":" << input.plan.stamp.owner_id << ",\"revision\":" << input.plan.stamp.revision
        << ",\"order_selection\":" << order_selection
        << ",\"coordination_attempts\":" << coordination_attempts << ",\"enabled\":" << Json(tower.enabled)
        << ",\"initial_residents\":" << Json(input.initial_residents) << ",\"layout\":" << placement;

    std::map<PlanId, const TowerPurgeLedger *> ledger;
    std::set<PlanId> auxiliary;
    for (const auto &demand : plan.purge) ledger.emplace(demand.demand_id, &demand);
    for (const auto &demand : tower.auxiliary_demands) auxiliary.insert(demand.id);
    std::map<PlanId, const TowerBand *> bands;
    std::map<std::tuple<size_t, double, double>, unsigned> interior_material;
    struct Peak { double depth; PlanId band_id; };
    std::vector<Peak> peaks(plan.slots.size(), Peak{layout.minimum_slot_depth, 0});
    out << ",\"bands\":";
    write_tower_rows(out, plan.bands, [&](const TowerBand &band, size_t) {
        bands.emplace(band.id, &band);
        const TowerSlot slot = band.kind == TowerBandKind::OuterWall ?
            TowerPlanning::wall_slot(plan, band.slot) : TowerPlanning::interior_slot(plan, band.slot);
        const auto &material = *TowerPlanning::material(tower, band.filament_id);
        const auto *demand = band.demand_id ? ledger.at(band.demand_id) : nullptr;
        const double required = demand ? demand->required_volume : 0.;
        // Reuse the capacity calculation. Walls constrain depth only when a
        // prefix is assigned an auxiliary purge demand.
        double depth = 0.;
        if (band.kind == TowerBandKind::Interior)
            depth = TowerPlanning::required_slot_depth(material, layout, slot.wall_width,
                tower.source_aligned_support && !band.demand_id ? material.line_width : slot.interior_width,
                band.span.height, required, band.span.bottom_z <= EPSILON);
        else if (demand)
            depth = TowerPlanning::required_wall_depth(material, layout.width, slot.wall_width, band.span.height, required);
        // Each visit keeps its own capacity. Its inner offset also consumes
        // tower depth when multiple visits occupy the same physical shelf.
        if (band.kind == TowerBandKind::Interior)
            depth = TowerPlanning::occupied_slot_depth(tower, plan, band.slot, depth);
        double slot_depth = depth + band.interior_y_begin_mm;
        if (demand && band.kind == TowerBandKind::OuterWall && plan.shell_slot != invalid_index) {
            const TowerSlot &owner = plan.slots[band.slot];
            const double other_depth = (slot.maximum.y() - slot.minimum.y()) - (owner.maximum.y() - owner.minimum.y());
            slot_depth = std::max(0., depth - other_depth);
        }
        if (slot_depth > peaks[band.slot].depth) peaks[band.slot] = {slot_depth, band.id};
        Json row = {{"id", band.id}, {"slot", band.slot}, {"kind", band.kind == TowerBandKind::Interior ? "interior" : "outer_wall"},
            {"material", band.filament_id}, {"nozzle", material.nozzle.physical_nozzle_id}, {"before_event_id", band.before_event_id},
            {"bottom_mm", band.span.bottom_z}, {"top_mm", band.span.top_z}, {"height_mm", band.span.height},
            {"required_depth_mm", depth}, {"geometric_mm3", band.geometric_volume}, {"total_mm3", band.effective_volume},
            {"purge_mm3", band.purge_volume}, {"brim_mm3", band.brim_volume}, {"brim_width_mm", band.brim_width},
            {"structure_mm3", band.effective_volume - band.purge_volume - band.brim_volume},
            {"sparse_structure", band.sparse_structure}, {"structure_reason", band.structure_reason},
            {"qualified_bridge_span_mm", material.qualified_bridge_span_mm}, {"auto_sparse_support", material.auto_sparse_support},
            {"max_unsupported_mm", band.max_unsupported_mm}};
        if (!material.support_profile_id.empty()) row["support_profile_id"] = material.support_profile_id;
        if (plan.shell_slot != invalid_index && tower.shell_adhesion_category >= 0)
            row["adhesion_category"] = material.adhesion_category;
        row["required_slot_depth_mm"] = slot_depth;
        row["supporting_bands"] = band.supporting_bands;
        if (band.kind == TowerBandKind::Interior) {
            row["line_width_mm"] = band.paths.front().path.width;
            row["spaced_pitch_mm"] = band.spaced_pitch_mm;
            row["inner_y_begin_mm"] = band.interior_y_begin_mm;
            row["inner_y_end_mm"] = band.interior_y_end_mm >= 0. ? band.interior_y_end_mm :
                slot.maximum.y() - slot.minimum.y() - 2. * slot.wall_width;
            row["filled_y_end_mm"] = band.filled_y_end_mm < 0. ? row["inner_y_end_mm"] : Json(band.filled_y_end_mm);
            if (band.interior_y_begin_mm == 0.)
                interior_material.emplace(std::make_tuple(band.slot, band.span.bottom_z, band.span.top_z), band.filament_id);
        } else {
            const auto paired = interior_material.find(std::make_tuple(band.slot, band.span.bottom_z, band.span.top_z));
            row["wall_on_source_visit"] = tower.wall_filament == invalid_tool &&
                paired != interior_material.end() && paired->second != band.filament_id;
            row["wall_inner_y_end_mm"] = band.filled_y_end_mm < 0. ?
                slot.maximum.y() - slot.minimum.y() - 2. * slot.wall_width : band.filled_y_end_mm;
        }
        if (demand) {
            row["demand_id"] = band.demand_id;
            row["demand_kind"] = required == 0. ? "structural_anchor" :
                auxiliary.count(band.demand_id) ? "auxiliary" : "primary";
            row["transaction_id"] = demand->transaction_id;
            row["required_purge_mm3"] = required;
        }
        return row;
    });
    out << ",\"slots\":";
    write_tower_rows(out, plan.slots, [&](const TowerSlot &slot, size_t i) {
        return Json{{"slot", i}, {"adhesion_category", slot.adhesion_category}, {"nozzle_diameter_mm", slot.nozzle_diameter},
            {"lane", slot.lane}, {"min_y_mm", slot.minimum.y()}, {"max_y_mm", slot.maximum.y()},
            {"wall_width_mm", slot.wall_width}, {"interior_width_mm", slot.interior_width},
            {"depth_mm", slot.maximum.y() - slot.minimum.y()}, {"initial_required_depth_mm", peaks[i].depth},
            {"peak_band_id", peaks[i].band_id}}; // Zero when the configured minimum sets the depth.
    });
    out << ",\"reservations\":";
    std::vector<double> slot_tops(plan.slots.size(), 0.);
    std::vector<double> preceding_tops(plan.slots.size(), 0.);
    write_tower_rows(out, plan.reservations, [&](const TowerReservation &reservation, size_t) {
        double &top = slot_tops.at(reservation.slot);
        if (reservation.span.top_z > top) {
            preceding_tops[reservation.slot] = top;
            top = reservation.span.top_z;
        }
        const double previous_top = preceding_tops[reservation.slot];
        return Json{{"demand_id", reservation.demand_id}, {"slot", reservation.slot}, {"previous_slot_top_mm", previous_top},
            {"bottom_mm", reservation.span.bottom_z}, {"top_mm", reservation.span.top_z}};
    });

    struct VisitSummary { PlanId first_event = 0, first_source = 0; double purge_before_source = 0.; };
    std::map<PlanId, VisitSummary> visits;
    out << ",\"events\":";
    write_tower_rows(out, input.plan.events, [&](const ExecutionEvent &event, size_t sequence) {
        Json row = {{"id", event.id}, {"sequence", sequence}, {"z_mm", event.print_z}};
        if (!event.deposition) {
            row["source"] = event.kind == ExecutionEventKind::Pause ? "pause" : "travel";
            return row;
        }
        const auto &deposition = *event.deposition;
        const auto &binding = input.paths.at(deposition.path.index);
        const PlanId transaction_id = event.transaction_id.value();
        auto &visit = visits[transaction_id];
        if (!visit.first_event) visit.first_event = event.id;
        row["transaction_id"] = transaction_id;
        row["path"] = deposition.path.index;
        row["material"] = deposition.nozzle.filament_id;
        row["nozzle"] = deposition.nozzle.physical_nozzle_id;
        row["height_mm"] = deposition.actual_height;
        if (event.layer) {
            row["object_id"] = event.layer->object_id;
            row["instance"] = event.layer->instance_index;
        }
        if (deposition.region) row["region"] = deposition.region->region_id;
        if (binding.tower_source) {
            const auto &ref = *binding.tower_source;
            const auto &band = *bands.at(ref.band_id);
            const auto &path = band.paths.at(ref.path_index);
            const double multiplier = TowerPlanning::material(tower, band.filament_id)->extrusion_multiplier;
            const double volume = binding.path.total_volume() * multiplier;
            row["source"] = "tower";
            row["band_id"] = ref.band_id;
            row["tower_path"] = ref.path_index;
            row["kind"] = tower_path_name(path.kind);
            if (const auto *start = input.tower_start(event.id)) {
                const auto xy = [](const Point &p) { return Json::array({unscale<double>(p.x()), unscale<double>(p.y())}); };
                row["purge_start"] = {
                    {"from", xy(path.path.first_point())}, {"to", xy(path.path.polyline.points[1])},
                    {"entry", xy(start->entry)}, {"tip", xy(start->tip)}, {"turn", xy(start->entry)},
                    {"trimmed_mm3", path.path.total_volume() * multiplier - volume},
                    {"offset_mm", unscale<double>(path.path.first_point().distance_to(start->entry))},
                    {"ironing_mm", 2. * start->ironing_distance()}, {"ironing_seconds", start->ironing_seconds()},
                    {"retract_mm", start->retract_mm}, {"ironing_mm3", 0.}};
            }
            row["total_mm3"] = volume;
            if (!visit.first_source && path.kind == TowerPathKind::Purge) visit.purge_before_source += volume;
        } else {
            if (!visit.first_source) visit.first_source = event.id;
            if (binding.model_source) {
                row["source"] = "model";
                row["patch_id"] = binding.model_source->patch_id;
                switch (binding.model_source->kind) {
                case ModelPathKind::WallPerimeter: row["path_kind"] = "wall_perimeter"; break;
                case ModelPathKind::WallThinFill:  row["path_kind"] = "wall_thin_fill"; break;
                case ModelPathKind::Fill:          row["path_kind"] = "fill"; break;
                }
                row["leaf_index"] = binding.model_source->leaf_index;
            } else if (binding.support_source) {
                row["source"] = "support";
                row["task_id"] = binding.support_source->task_id;
            } else if (binding.adhesion_source) {
                row["source"] = "adhesion";
                row["task_id"] = binding.adhesion_source->task_id;
            } else row["source"] = "fixture";
        }
        return row;
    });
    out << ",\"transactions\":";
    const ExecutionTowerFlushPolicy flush_policy(tower);
    write_tower_rows(out, input.transactions, [&](const WipeTower::ExecutionTransaction &device, size_t i) {
        const auto &topology = input.plan.transactions.at(i).topology;
        const auto &visit = visits.at(device.id);
        const auto budget = execution_flush_budget(print.config(), topology, flush_policy, visit.purge_before_source, i == 0);
        const auto &requested = std::get<ExecutionFlushBudget>(budget);
        const char *use = i == 0 ? "startup" : topology.requires_initialization_flush ? "initialize_nozzle" :
            topology.has_action(FilamentChangeActionType::SameNozzleSwitch) ? "replace_resident" : "resume_resident";
        return Json{{"id", device.id}, {"first_event_id", visit.first_event}, {"first_source_id", visit.first_source},
            {"use", use},
            {"nozzle", topology.next_physical_nozzle_id}, {"target_resident_before", topology.target_resident_filament_id},
            {"target_resident_after", topology.next_filament_id}, {"initialization", topology.requires_initialization_flush},
            {"cross_nozzle", topology.has_action(FilamentChangeActionType::CrossNozzleSwitch)},
            {"same_nozzle_replacement", topology.has_action(FilamentChangeActionType::SameNozzleSwitch)},
            {"required_flush_mm3", device.required_flush_volume}, {"device_flush_mm3", device.device_flush_volume},
            {"minimum_tower_mm3", requested.minimum_tower_volume}, {"requested_tower_mm3", requested.requested_tower_volume},
            {"tower_mm3", device.tower_flush_volume}, {"purge_mm3", device.tower_purge_volume},
            {"purge_before_source_mm3", visit.purge_before_source}, {"credit_mm3", device.tower_flush_credit},
            {"brim_mm3", device.tower_brim_volume},
            {"structure_mm3", device.tower_flush_volume - device.tower_purge_volume - device.tower_brim_volume}};
    });
    out << "}\n";
}

// Use the actual order: material printed after the last tower visit cannot collide
// with an earlier descent. Include support and adhesion, in plate-local coordinates.
ValidationResult validate_compacted_tower_clearance(const Print &print, const PreparedExecutionInput &input,
    const MultiDiameterTowerPlan &plan, const std::vector<ExecutionEvent> &events,
    const std::vector<ExecutionPathBinding> &paths, const std::function<void()> &cancel)
{
    if (plan.footprint.empty()) return std::nullopt;
    const auto &config = print.config();
    const Polygon tower = Geometry::convex_hull(plan.footprint);
    const double head_radius = config.extruder_clearance_radius.value;
    const auto head = offset_ex(tower, float(scale_(head_radius)), ClipperLib::jtRound);
    const auto tip = offset_ex(tower, float(scale_(0.5 * MAX_OUTER_NOZZLE_DIAMETER)), ClipperLib::jtRound);
    const auto head_box = get_extents(head);
    const auto tip_box = get_extents(tip);
    const Point origin = Point::new_scale(input.source_plate_origin.head<2>());

    // A pre-change wipe can revisit the last printed surface before this purge.
    std::map<size_t, double> visits;
    double previous_tower_z = 0.;
    for (size_t i = 0; i < events.size(); ++i) {
        const auto &event = events[i];
        if (!event.deposition || event.deposition->role != RegionRole::Tower) continue;
        double z = event.deposition_z();
        if (config.wipe_tower_wipe_before_nozzle_change.value && previous_tower_z > 0. &&
            i > 0 && event.transaction_id != events[i - 1].transaction_id)
            z = std::min(z, previous_tower_z);
        if (event.print_z > z + EPSILON) visits.emplace(i, z);
        previous_tower_z = event.deposition_z();
    }
    if (visits.empty()) return std::nullopt;
    double next_z = std::numeric_limits<double>::infinity();
    auto visit = visits.rbegin();
    for (size_t i = visits.rbegin()->first + 1; i-- > 0;) {
        checkpoint(cancel);
        if (visit != visits.rend() && visit->first == i) {
            next_z = std::min(next_z, visit->second);
            ++visit;
        }
        const auto &event = events[i];
        if (!event.layer || !event.deposition || event.deposition->role == RegionRole::Tower) continue;
        const double rise = event.deposition->span.top_z - next_z;
        if (rise <= EPSILON) continue;
        const auto collision = [&] {
            return TowerPlanning::order_error(TowerOrderFailure::Clearance, PlanErrorCode::InvalidEvent, _u8L("No sparse layers: the print head has insufficient clearance above the lowered prime tower. Move the tower farther from the model, or turn off the 'No sparse layers' option."),
                event.id, event.deposition->nozzle.filament_id, next_z);
        };
        if (rise > config.extruder_clearance_height_to_lid.value + EPSILON) return collision();
        const auto *object = input.find_object(event.layer->object_id);
        const auto &binding = paths[event.deposition->path.index];
        if (!object || event.layer->instance_index >= object->instances.size() || !binding.entity)
            return failure(PlanErrorCode::InvalidReference, "Compacted tower clearance lost a placed extrusion.", event.id);
        const Point shift = object->instances[event.layer->instance_index].shift - origin;
        const bool above_tip = rise > config.nozzle_height.value + EPSILON;
        const auto &zone = above_tip ? head : tip;
        const auto &zone_box = above_tip ? head_box : tip_box;
        const bool above_rod = rise > config.extruder_clearance_height_to_rod.value + EPSILON;
        BoundingBox local = zone_box;
        local.translate(-shift.x(), -shift.y());
        Polygons area;
        if (!append_entity_footprint(*binding.entity, above_rod ? nullptr : &local, area))
            return failure(PlanErrorCode::InvalidReference, "Compacted tower clearance cannot resolve extrusion geometry.", event.id);
        if (area.empty()) continue;
        for (Polygon &poly : area) poly.translate(shift);
        const auto box = get_extents(area);
        if (above_rod && box.max.y() >= head_box.min.y() && box.min.y() <= head_box.max.y()) return collision();
        if (box.overlap(zone_box) && !intersection_ex(union_ex(area), zone).empty()) return collision();
    }
    return std::nullopt;
}

ValidationResult freeze_output(const Print &print, PreparedExecutionInput &input,
    TowerPlanningInput tower, MultiDiameterTowerPlan plan, const std::function<void()> &cancel)
{
    const auto &config = print.config();
    std::map<PlanId, const ExecutionEvent *> sources;
    PlanId next_id = source_identity_limit(input);
    for (const auto &anchor : tower.anchors) next_id = std::max(next_id, anchor.event_id);
    for (const auto &event : input.plan.events)
        if (event.deposition) sources.emplace(event.id, &event);
    std::map<PlanId, const TowerBand *> bands;
    for (const auto &band : plan.bands) bands.emplace(band.id, &band);
    std::vector<ExecutionEvent> events;
    std::vector<ExecutionPathBinding> paths = input.paths;
    for (const auto &scheduled : plan.schedule) {
        checkpoint(cancel);
        if (scheduled.anchor_id != 0) {
            const auto source = sources.find(scheduled.anchor_id);
            if (source != sources.end()) {
                events.push_back(*source->second);
                events.back().transaction_id.reset();
            }
            continue; // Lifecycle anchors constrain order; only real paths emit.
        }
        const TowerBand &band = *bands.at(scheduled.band_id);
        const auto *material = TowerPlanning::material(tower, band.filament_id);
        const double layer_z = tower_execution_z(tower, scheduled.print_z);
        for (size_t path_index = 0; path_index < band.paths.size(); ++path_index) {
            const auto &path = band.paths[path_index];
            const double speed = tower_path_speed(print, band, path);
            if (!positive(speed))
                return failure(PlanErrorCode::InvalidBand, "Tower role speed and volumetric flow must resolve to a positive finite feedrate.",
                    band.id, band.filament_id, band.span.top_z);
            if (next_id == std::numeric_limits<PlanId>::max())
                return failure(PlanErrorCode::InvalidIdentity, "Tower event identity range is exhausted.");
            ExecutionPathBinding binding;
            binding.path = path.path;
            binding.speed_mm_s = speed;
            binding.tower_source = TowerPathRef{band.id, path_index, path.kind == TowerPathKind::Purge,
                                                !sources.count(band.before_event_id), path.kind == TowerPathKind::Brim};
            ExecutionEvent event;
            event.id = ++next_id;
            event.kind = ExecutionEventKind::Extrusion;
            event.print_z = layer_z;
            ExecutionDeposition deposition;
            deposition.role = RegionRole::Tower;
            deposition.path = {GeometryKind::ExtrusionPath, paths.size(), input.plan.stamp};
            deposition.nozzle = material->nozzle;
            deposition.span = band.span;
            deposition.actual_height = path.path.height;
            deposition.bed_contact = band.span.bottom_z <= EPSILON;
            event.deposition = std::move(deposition);
            paths.push_back(std::move(binding));
            events.push_back(std::move(event));
        }
    }
    // Insert controls before the first path at the matched execution Z,
    // including tower paths. Keep same-layer pauses in their source order.
    for (const auto &control : input.plan.events) {
        if (control.deposition) continue;
        auto position = std::find_if(events.begin(), events.end(), [&](const ExecutionEvent &event) {
            return control.kind == ExecutionEventKind::Pause ?
                event.deposition && event.print_z >= control.print_z - EPSILON : event.print_z >= control.print_z;
        });
        events.insert(position, control);
    }
    if (events.empty()) return failure(PlanErrorCode::MissingPath, "The coordinated print has no output events.");

    const ExecutionTowerFlushPolicy flush_policy(tower);
    std::vector<ExecutionTransaction> topology_transactions;
    std::vector<WipeTower::ExecutionTransaction> device_transactions;
    PhysicalNozzleStateRecorder recorder(config.nozzle_diameter.size());
    int previous_nozzle = -1;
    unsigned initial_filament = invalid_tool;
    std::map<PlanId, PlanId> demand_transactions;
    std::map<PlanId, TowerPurgeStart> starts;
    if (tower.enabled && (!std::isfinite(config.prime_tower_start_offset.value) ||
        config.prime_tower_start_offset.value < 0. || config.prime_tower_start_offset.value > 5.))
        return failure(PlanErrorCode::InvalidBand, "Invalid prime tower start offset.");
    const TowerBand *last_completed_wall = nullptr;
    for (size_t first = 0; first < events.size();) {
        checkpoint(cancel);
        if (!events[first].deposition) { ++first; continue; }
        const unsigned filament = events[first].deposition->nozzle.filament_id;
        const int nozzle = int(events[first].deposition->nozzle.physical_nozzle_id);
        const bool startup = initial_filament == invalid_tool;
        if (initial_filament == invalid_tool) { initial_filament = filament; previous_nozzle = nozzle; }
        size_t end = first + 1;
        while (end < events.size() && (!events[end].deposition || events[end].deposition->nozzle.filament_id == filament)) ++end;
        const auto topology = recorder.evaluate(int(filament), previous_nozzle, nozzle);
        if (!topology || next_id == std::numeric_limits<PlanId>::max())
            return failure(PlanErrorCode::InvalidTransaction, "Cannot freeze a coordinated material transaction.");
        const PlanId transaction_id = ++next_id;
        double all_tower = 0., all_purge = 0., all_brim = 0., purge_before_source = 0.;
        bool has_source = false, started = false;
        const double multiplier = TowerPlanning::material(tower, filament)->extrusion_multiplier;
        for (size_t i = first; i < end; ++i) {
            if (!events[i].deposition) continue;
            events[i].transaction_id = transaction_id;
            const auto &binding = paths[events[i].deposition->path.index];
            if (!binding.tower_source) { has_source = true; continue; }
            const TowerBand &band = *bands.at(binding.tower_source->band_id);
            const TowerPath &path = band.paths.at(binding.tower_source->path_index);
            const double volume = path.path.total_volume() * multiplier;
            all_tower += volume;
            if (path.kind == TowerPathKind::Brim) all_brim += volume;
            if (path.kind == TowerPathKind::Purge) {
                if (!started) {
                    started = true;
                    if (auto start = execution_tower_start(config, band, binding, *events[i].deposition)) {
                        if (start->ironing() &&
                            (!positive(start->back_speed) || !positive(start->return_speed) || !positive(start->ironing_seconds())))
                            return failure(PlanErrorCode::InvalidBand, "Invalid prime tower start motion.", events[i].id);
                        starts.emplace(events[i].id, *start);
                    }
                }
                all_purge += volume;
                if (!has_source) purge_before_source += volume;
            }
            if (band.demand_id) {
                const auto inserted = demand_transactions.emplace(band.demand_id, transaction_id);
                if (!inserted.second && inserted.first->second != transaction_id)
                    return failure(PlanErrorCode::InvalidTransaction, "A tower reservation was split across material transactions.", band.demand_id);
            }
        }
        auto budget_result = execution_flush_budget(config, *topology, flush_policy, purge_before_source, startup);
        if (const auto *error = std::get_if<PlanError>(&budget_result)) return *error;
        const auto &budget = std::get<ExecutionFlushBudget>(budget_result);
        if (!std::isfinite(all_tower) || !std::isfinite(all_purge))
            return failure(PlanErrorCode::InvalidTransaction, "Final tower volume exceeds the finite accounting range.", transaction_id);
        if (purge_before_source + 1e-6 * std::max(1., budget.requested_tower_volume) < budget.requested_tower_volume)
            return failure(PlanErrorCode::InvalidTransaction, "Coordinated purge is incomplete before its first source deposition.",
                transaction_id, filament, events[first].print_z);
        WipeTower::ExecutionTransaction device;
        device.id = transaction_id;
        device.finalized_budget = true;
        device.required_flush_volume = budget.required_flush_volume;
        device.device_flush_volume = budget.device_flush_volume;
        device.tower_flush_volume = all_tower;
        device.tower_purge_volume = all_purge;
        device.tower_brim_volume = all_brim;
        device.tower_flush_credit = budget.tower_flush_credit;
        const ExecutionEvent &event = events[first];
        const auto &binding = paths[event.deposition->path.index];
        Vec2d point;
        if (binding.tower_source) {
            const auto start = starts.find(event.id);
            point = unscale(start == starts.end() ? binding.path.first_point() : start->second.entry);
        } else {
            const auto *owner = event.layer ? input.find_object(event.layer->object_id) : nullptr;
            if (!owner || !binding.entity || event.layer->instance_index >= owner->instances.size())
                return failure(PlanErrorCode::InvalidReference, "A coordinated transaction lost its placed return path.", event.id);
            const Point placed_point = binding.entity->first_point() + owner->instances[event.layer->instance_index].shift;
            point = unscale(placed_point) - input.source_plate_origin.head<2>();
        }
        device.tool_change_pos = point - config.extruder_offset.get_at(size_t(nozzle));
        device.wipe_start = device.tool_change_pos;
        device.wipe_max = device.tool_change_pos;
        // Only a wall completed by an earlier material run at this exact Z can
        // guide device wiping. The current run has not been printed yet.
        if (last_completed_wall && last_completed_wall->span.top_z == event.deposition_z()) {
            device.outer_wall_wipe_segments = execution_tower_wall_segments(*last_completed_wall,
                config.extruder_offset.get_at(size_t(nozzle)));
            if (!device.outer_wall_wipe_segments.empty())
                device.wipe_max = device.outer_wall_wipe_segments.front().first.cast<double>();
        }
        topology_transactions.push_back({transaction_id, *topology});
        device_transactions.push_back(std::move(device));
        if (!recorder.commit(*topology))
            return failure(PlanErrorCode::InvalidTransaction, "Cannot commit finalized physical-nozzle residency.", transaction_id);
        // Bands are emitted as contiguous ordered path groups. Publish a wall
        // only on its final path, for subsequent transactions to consume.
        for (size_t i = first; i < end; ++i) {
            if (!events[i].deposition) continue;
            const auto &binding = paths[events[i].deposition->path.index];
            if (!binding.tower_source) continue;
            const auto &reference = *binding.tower_source;
            const TowerBand *band = bands.at(reference.band_id);
            if (band->kind == TowerBandKind::OuterWall && reference.path_index + 1 == band->paths.size())
                last_completed_wall = band;
        }
        previous_nozzle = nozzle;
        first = end;
    }
    for (auto &demand : tower.demands) {
        const auto found = demand_transactions.find(demand.id);
        if (found == demand_transactions.end())
            return failure(PlanErrorCode::InvalidTransaction, "A primary tower demand has no emitted purge transaction.", demand.id);
        demand.transaction_id = found->second;
    }
    for (auto &demand : tower.auxiliary_demands) {
        const auto found = demand_transactions.find(demand.id);
        if (found == demand_transactions.end())
            return failure(PlanErrorCode::InvalidTransaction, "An auxiliary tower demand has no emitted purge transaction.", demand.id);
        demand.transaction_id = found->second;
    }
    for (auto &ledger : plan.purge) ledger.transaction_id = demand_transactions.at(ledger.demand_id);
    plan.signature = TowerPlanning::signature(tower, plan);
    if (auto error = validate_multi_diameter_tower_plan(tower, plan, cancel)) return error;
    checkpoint(cancel);
    if (tower.enabled && config.wipe_tower_no_sparse_layers.value)
        if (auto error = validate_compacted_tower_clearance(print, input, plan, events, paths, cancel)) return error;
    // Commit only after all candidates and their final transaction references
    // have passed. Cancellation/failure leaves the caller's source plan intact.
    input.plan.events = std::move(events);
    input.plan.transactions = std::move(topology_transactions);
    input.paths = std::move(paths);
    input.context.extrusion_path_count = input.paths.size();
    input.transactions = std::move(device_transactions);
    input.tower_starts = std::move(starts);
    input.initial_filament = initial_filament;
    input.initial_residents.assign(config.nozzle_diameter.size(), -1);
    input.tower_input = std::make_shared<const TowerPlanningInput>(std::move(tower));
    input.tower_plan = std::make_shared<const MultiDiameterTowerPlan>(std::move(plan));
    return std::nullopt;
}

} // namespace

ValidationResult prepare_execution_tower(const Print &print, PreparedExecutionInput &input,
    const std::function<void()> &cancel)
{
    ExecutionTowerSettings settings;
    if (const char *order_override = std::getenv("CREALITY_K3_TOWER_ORDER_TRIAL"))
        settings.evaluate_source_order = std::string_view(order_override) == "1";
    auto error = prepare_execution_tower(print, input, settings, cancel);
    // Only the final placement failure may offer a move. Alternative order and
    // purge trials must never publish or apply a recommendation.
    if (error && error->tower_order_failure == TowerOrderFailure::BedBoundary &&
        error->outside_bed_preview && input.has_model_plan() && !print.config().machine_is_belt) {
        const auto obstacles = [&](const BoundingBox& window, ExPolygons& area) {
            // Conservatively check all heights. Retry will run the normal per-band
            // collision and travel checks against the newly planned paths.
            std::vector<TowerObstacle> layers;
            if (collect_tower_obstacles(input, layers, window, std::numeric_limits<double>::infinity(), cancel))
                return false;
            // Successive Z spans often repeat the same walls for hundreds
            // of layers. Resolve local overlaps before combining the whole
            // projection so the clipper never sees all coincident edges at once.
            for (size_t step = 1; step < layers.size(); step *= 2)
                for (size_t i = 0; i + step < layers.size(); i += 2 * step) {
                    checkpoint(cancel);
                    auto &left = layers[i].area;
                    auto &right = layers[i + step].area;
                    if (left != right) {
                        expolygons_append(left, std::move(right));
                        left = union_ex(left);
                    }
                    right.clear();
                }
            if (!layers.empty()) area = std::move(layers.front().area);
            return true;
        };
        checkpoint(cancel);
        try {
            error->tower_relocation = WipeTowerRelocation::find(print.config(), input.source_plate_index,
                input.source_plate_origin, error->outside_bed_preview, obstacles);
        } catch (const ClipperLib::clipperException& e) {
            // A failed projection must not replace the measured shape or the original error.
            BOOST_LOG_TRIVIAL(warning) << "[Tower move] projection failed: " << e.what();
        }
        checkpoint(cancel);
    }
    if (error) BOOST_LOG_TRIVIAL(warning) << "[K3 tower coordination] stage=failed code=" << int(error->code)
        << " id=" << error->task_id << " filament=" << error->filament_id.value_or(invalid_tool)
        << " z=" << error->print_z.value_or(-1.) << " cause=" << error->message;
    return error;
}

namespace {
// One context per planning run, including when plates are sliced concurrently.
struct TowerProgress {
    const Print &print;
    std::string phase;

    void report(const std::string &detail = {}) const
    {
        if (!print.config().enable_prime_tower.value) return;
        const std::string text = detail.empty() ? phase : detail + " (" + phase + ")";
        print.set_status(79, text);
        BOOST_LOG_TRIVIAL(warning) << "[K3 tower progress] " << text;
    }

    void start(std::string name)
    {
        phase = std::move(name);
        report();
    }
};

struct TowerLayoutTrial {
    bool compact_structure = true;
    bool allow_sharing = true;
    bool fixed_shell = false;
    bool per_layer_shell = false;
    unsigned shell_filament = invalid_tool;
    std::vector<unsigned> wall_candidates;
    std::set<TowerSlotGroup> individual_groups;
    size_t coordination_attempts = 0;
    bool tried_compaction = false;
    bool used_shared_slots = false;
    std::optional<TowerSlotGroup> retry_group;
};

bool stop_tower_candidate_search(const PlanError &error)
{
    // Only reversible optimizations call this after restoring the schedule
    // or while the incumbent plan is untouched. A larger candidate does not
    // invalidate the chosen layout. Required layout and final checks still fail.
    if (error.tower_placement_failed())
        BOOST_LOG_TRIVIAL(info) << "[K3 tower candidate] action=retain_selected reason=" << error.message;
    return error.code == PlanErrorCode::Cancelled;
}

bool automatic_common_wall(const TowerPlanningInput &tower)
{
    return tower.fixed_shell && tower.common_shell && tower.wall_filament == invalid_tool;
}

// Each uninterrupted material run becomes one physical transaction in freeze_output().
std::vector<const TowerBand *> wall_only_bands(const std::vector<Visit> &visits)
{
    std::vector<const TowerBand *> result;
    for (auto first = visits.begin(); first != visits.end();) {
        const auto end = std::find_if(first + 1, visits.end(), [&](const Visit &v) { return v.filament != first->filament; });
        if (std::all_of(first, end, [](const Visit &v) { return v.band && v.band->kind == TowerBandKind::OuterWall; }))
            for (auto it = first; it != end; ++it) result.push_back(it->band);
        first = end;
    }
    return result;
}

ValidationResult join_same_z_wall_visits(const TowerPlanningInput &tower, MultiDiameterTowerPlan &plan,
    const std::vector<Visit> &visits, bool &changed, const std::function<void()> &cancel)
{
    const auto walls = wall_only_bands(visits);
    changed = false;
    std::vector<TowerScheduledEvent> previous_schedule;
    for (const TowerBand *wall : walls) {
        checkpoint(cancel);
        if (wall->demand_id) continue; // A reserved purge belongs to its original transaction.
        const double z = wall->span.top_z;
        auto first = std::lower_bound(plan.schedule.begin(), plan.schedule.end(), z,
            [](const TowerScheduledEvent &e, double height) { return e.print_z < height; });
        auto deadline = std::find_if(first, plan.schedule.end(), [&](const TowerScheduledEvent &e) {
            return e.print_z != z || e.anchor_id == wall->before_event_id;
        });
        auto original = std::find_if(first, deadline, [&](const auto &e) { return e.band_id == wall->id; });
        auto existing = std::find_if(first, deadline, [&](const auto &e) {
            // There is only one shared outer wall at this Z. Any other band is an actual interior visit.
            return e.band_id && e.band_id != wall->id && e.filament_id == wall->filament_id;
        });
        if (existing == deadline || original == deadline || existing + 1 == original) continue;
        if (!changed) previous_schedule = plan.schedule;
        if (existing < original) std::rotate(existing + 1, original, original + 1);
        else std::rotate(original, original + 1, existing + 1);
        changed = true;
    }
    if (!changed) return std::nullopt;
    auto previous_signature = std::move(plan.signature);
    plan.signature = TowerPlanning::signature(tower, plan);
    if (auto error = validate_multi_diameter_tower_plan(tower, plan, cancel)) {
        plan.schedule = std::move(previous_schedule);
        plan.signature = std::move(previous_signature);
        changed = false;
        if (stop_tower_candidate_search(*error)) return error;
    }
    return std::nullopt;
}

ValidationResult coordinate_tower_demands(TowerProgress &progress, PreparedExecutionInput &input,
    const ExecutionTowerSettings &settings, TowerLayoutTrial &trial, TowerPlanningInput tower,
    PlanId next_demand, const std::function<void()> &cancel)
{
    const Print &print = progress.print;
    trial.tried_compaction = trial.compact_structure && tower.enabled && !tower.demands.empty();
    bool size_width = tower.layout.automatic_width && !tower.merge_structure_layers &&
        tower.auxiliary_demands.empty() && tower.grouped_support_anchors.empty();
    TowerCoordinationGuard guard(settings.maximum_coordination_attempts);
    for (size_t attempt = 0; attempt < settings.maximum_coordination_attempts; ++attempt) {
        checkpoint(cancel);
        trial.coordination_attempts = attempt + 1;
        progress.report(Slic3r::format(_u8L("Building tower paths, round %1%"), attempt + 1));
        BOOST_LOG_TRIVIAL(info) << "[K3 tower coordination] stage=begin attempt=" << attempt + 1
            << " primary=" << tower.demands.size() << " auxiliary=" << tower.auxiliary_demands.size();
        // Fix the footprint from the first nonempty set of planned changes.
        // Later reservations add capacity in depth at this same width.
        if (size_width && !tower.demands.empty()) {
            tower.layout.width = tower.layout.configured_width;
            if (auto error = resolve_tower_width(tower, cancel)) return error;
            size_width = false;
        }
        auto candidate_result = build_multi_diameter_tower_plan(tower, cancel, &trial.used_shared_slots, &trial.retry_group);
        if (const auto *error = std::get_if<PlanError>(&candidate_result)) return *error;
        MultiDiameterTowerPlan candidate = std::get<MultiDiameterTowerPlan>(std::move(candidate_result));
        progress.report(Slic3r::format(_u8L("Checking purge volumes, round %1%"), attempt + 1));
        auto visits = visits_from_plan(input, candidate);
        if (automatic_common_wall(tower) && candidate.shell_slot != invalid_index) {
            bool joined;
            if (auto error = join_same_z_wall_visits(tower, candidate, visits, joined, cancel)) return error;
            if (joined) visits = visits_from_plan(input, candidate);
        }
        auto replay = replay_visits(print.config(), tower, visits, cancel);
        if (const auto *error = std::get_if<PlanError>(&replay)) return *error;
        bool primary_changed = false, auxiliary_changed = false;
        bool first_shortfall = true;
        for (const auto &run : std::get<std::vector<VisitRun>>(replay)) {
            checkpoint(cancel);
            const double missing = run.budget.requested_tower_volume - run.budget.actual_tower_purge;
            if (missing <= 1e-6 * std::max(1., run.budget.requested_tower_volume)) continue;
            const Visit &first = visits[run.begin];
            if (first_shortfall) {
                BOOST_LOG_TRIVIAL(info) << "[K3 tower coordination] stage=needs_purge material=" << first.filament
                    << " z=" << first.z << " source=" << (first.source ? first.source->id : 0)
                    << " band=" << (first.band ? first.band->id : 0)
                    << " resident=" << run.topology.target_resident_filament_id
                    << " required_mm3=" << run.budget.requested_tower_volume
                    << " before_source_mm3=" << run.budget.actual_tower_purge;
                first_shortfall = false;
            }
            if (first.source) {
                const auto found = std::find_if(tower.demands.begin(), tower.demands.end(), [&](const TowerPurgeDemand &demand) {
                    return demand.before_event_id == first.source->id;
                });
                if (found == tower.demands.end()) {
                    const PlanId id = allocate_tower_demand(next_demand);
                    tower.demands.push_back({id, id, first.source->id, first.filament, missing});
                } else found->required_volume += missing;
                primary_changed = true;
            } else if (first.band->demand_id != 0) {
                const auto primary = std::find_if(tower.demands.begin(), tower.demands.end(), [&](const TowerPurgeDemand &demand) {
                    return demand.id == first.band->demand_id;
                });
                if (primary != tower.demands.end()) {
                    primary->required_volume += missing;
                    primary_changed = true;
                } else {
                    const auto auxiliary = std::find_if(tower.auxiliary_demands.begin(), tower.auxiliary_demands.end(),
                        [&](const TowerAuxiliaryPurgeDemand &demand) { return demand.id == first.band->demand_id; });
                    if (auxiliary == tower.auxiliary_demands.end())
                        return failure(PlanErrorCode::InvalidReference, "A replay purge band has no primary or auxiliary demand.", first.band->id);
                    auxiliary->required_volume += missing;
                    auxiliary_changed = true;
                }
            } else {
                const PlanId id = allocate_tower_demand(next_demand);
                tower.auxiliary_demands.push_back({id, id, band_reference(candidate, *first.band), missing});
                auxiliary_changed = true;
            }
        }
        if (!primary_changed && !auxiliary_changed) {
            // The schedule includes the tower's own visits and their purge reservations.
            // Choose structural fill on those bands before binding paths and transactions.
            if (tower.compact_structure && tower.use_purge_as_support && !candidate.bands.empty()) {
                progress.report(_u8L("Checking sparse tower structure"));
                TowerPlanning::apply_sparse_tower_structure(tower, candidate, cancel,
                    TowerPlanning::SignatureMode::DeferToBinding);
            }
            progress.report(Slic3r::format(_u8L("Scheduling tower paths, round %1%"), attempt + 1));
            auto error = freeze_output(print, input, std::move(tower), std::move(candidate), cancel);
            return error;
        }
        if (auto error = guard.observe(candidate)) return error;
        if (primary_changed) tower.auxiliary_demands.clear();
        BOOST_LOG_TRIVIAL(info) << "[K3 tower coordination] stage=replay reason="
            << (primary_changed ? "primary_structure_changed" : "auxiliary_purge_added");
    }
    return failure(PlanErrorCode::InvalidTransaction, "Tower residency and purge budgets did not converge within the finite replay limit.");
}

ValidationResult coordinate_execution_tower(TowerProgress &progress, PreparedExecutionInput &input,
    const ExecutionTowerSettings &settings, TowerLayoutTrial &trial, TowerPlanningInput tower,
    const std::function<void()> &cancel)
{
    checkpoint(cancel);
    trial.fixed_shell = tower.fixed_shell;
    trial.shell_filament = tower.shell_filament;
    tower.per_layer_shell = trial.per_layer_shell;
    trial.wall_candidates.clear();
    if (automatic_common_wall(tower))
        for (const TowerMaterial &material : tower.materials) trial.wall_candidates.push_back(material.nozzle.filament_id);
    tower.compact_structure = trial.compact_structure;
    tower.allow_shared_primary_slots = trial.allow_sharing;
    tower.individual_slot_groups = trial.individual_groups;
    BOOST_LOG_TRIVIAL(info) << "[K3 tower coordination] stage=source enabled=" << tower.enabled
        << " anchors=" << tower.anchors.size() << " materials=" << tower.materials.size()
        << " wall_material=" << tower.wall_filament;
    PlanId next_demand = source_identity_limit(input);
    for (const auto &anchor : tower.anchors) next_demand = std::max(next_demand, anchor.event_id);
    for (const auto &demand : tower.demands) next_demand = std::max(next_demand, demand.id);
    return coordinate_tower_demands(progress, input, settings, trial, std::move(tower), next_demand, cancel);
}

// A completed trial may later lose the order comparison. Its source order and
// ledger must be captured before that candidate is discarded. The final tower snapshot
// remains the only snapshot that describes emitted G-code.
void record_tower_trial(const Print &print, const PreparedExecutionInput &input, const TowerLayoutTrial &trial,
    const char *order, const char *stage, double width, size_t layout_attempt, const ValidationResult &error)
{
    write_diagnostics("trial", [&](std::ostream &out) {
        using Json = nlohmann::json;
        out << "{\"schema_version\":1,\"kind\":\"tower_trial\",\"plate_index\":" << print.get_plate_index()
            << ",\"owner_id\":" << input.plan.stamp.owner_id << ",\"revision\":" << input.plan.stamp.revision
            << ",\"order\":" << Json(order) << ",\"stage\":" << Json(stage)
            << ",\"requested_width_mm\":" << width << ",\"layout_attempt\":" << layout_attempt
            << ",\"compact_structure\":" << Json(trial.compact_structure)
            << ",\"allow_shared_primary_slots\":" << Json(trial.allow_sharing)
            << ",\"individual_slot_groups\":" << Json(trial.individual_groups);
        if (error) {
            Json reason = {{"code", int(error->code)}, {"message", error->message}, {"task_id", error->task_id}};
            if (error->print_z) reason["z_mm"] = *error->print_z;
            if (error->filament_id) reason["filament"] = *error->filament_id;
            out << ",\"result\":\"failed\",\"error\":" << reason
                << ",\"initial_residents\":" << Json(input.initial_residents) << ",\"source_events\":";
            write_tower_rows(out, input.plan.events, [](const ExecutionEvent &event, size_t sequence) {
                Json row = {{"sequence", sequence}, {"id", event.id}, {"z_mm", event.print_z}};
                if (event.deposition) {
                    const auto &path = *event.deposition;
                    row["path"] = path.path.index;
                    row["height_mm"] = path.actual_height;
                    row["material"] = path.nozzle.filament_id;
                    row["nozzle"] = path.nozzle.physical_nozzle_id;
                }
                return row;
            });
        } else {
            out << ",\"result\":\"built\",\"tower\":";
            write_tower_diagnostics(out, print, input, trial.coordination_attempts, Json::object());
        }
        out << "}\n";
    });
}

ValidationResult build_ordered_tower(TowerProgress &progress, PreparedExecutionInput &input,
    const ExecutionTowerSettings &settings, size_t &attempts, const std::function<void()> &cancel,
    const char *order = "existing", const char *stage = "demand_sizing")
{
    const Print &print = progress.print;
    checkpoint(cancel);
    if (settings.maximum_coordination_attempts == 0 || input.tower_input || input.tower_plan)
        return failure(PlanErrorCode::InvalidReference, "Tower coordination requires an unfrozen source plan and a positive retry limit.");
    // Layout retries share source geometry and anchors until the wall material changes.
    std::optional<TowerPlanningInput> source_tower;
    TowerLayoutTrial trial;
    auto wall_settings = settings;
    std::set<unsigned> tried_wall_filaments;
    ValidationResult placement_error;
    for (size_t layout_attempt = 1; ; ++layout_attempt) {
        trial.tried_compaction = false;
        trial.used_shared_slots = false;
        trial.retry_group.reset();
        if (!source_tower) {
            auto source = collect_tower_source(print, input, wall_settings, cancel, true);
            if (const auto *error = std::get_if<PlanError>(&source)) return *error;
            source_tower = std::get<TowerPlanningInput>(std::move(source));
        }
        if (layout_attempt > 1)
            progress.report(Slic3r::format(_u8L("Retrying tower layout %1%"), layout_attempt));
        auto error = coordinate_execution_tower(progress, input, wall_settings, trial, *source_tower, cancel);
        if (error && error->code == PlanErrorCode::Cancelled) return error;
        record_tower_trial(print, input, trial, order, stage, source_tower->layout.width, layout_attempt, error);
        if (!error) { attempts = trial.coordination_attempts; return error; }
        // A layout retry cannot resolve a physical placement or clearance failure.
        if (error->tower_placement_failed())
            return error;
        if (error->tower_order_failure != TowerOrderFailure::None && !placement_error)
            placement_error = error;
        // Every retry starts from the original source events and nozzle
        // residents. References to old band IDs never survive a layout change.
        if (trial.retry_group && trial.individual_groups.insert(*trial.retry_group).second) {
            BOOST_LOG_TRIVIAL(info) << "[K3 tower coordination] stage=retry_group adhesion=" << trial.retry_group->first
                << " diameter=" << trial.retry_group->second << " cause=" << error->message;
        } else if (trial.tried_compaction) {
            trial.individual_groups.clear();
            trial.compact_structure = false;
            BOOST_LOG_TRIVIAL(info) << "[K3 tower coordination] stage=retry_dense_structure cause=" << error->message;
        } else if (trial.allow_sharing && trial.used_shared_slots) {
            trial.allow_sharing = false;
            BOOST_LOG_TRIVIAL(info) << "[K3 tower coordination] stage=retry_individual_slots cause=" << error->message;
        } else if (trial.fixed_shell && (error->tower_order_failure != TowerOrderFailure::None ||
                   error->code == PlanErrorCode::NoLegalBandCover || error->code == PlanErrorCode::InvalidHeight ||
                   error->code == PlanErrorCode::InvalidBand || error->code == PlanErrorCode::MissingPath ||
                   error->code == PlanErrorCode::InvalidTransaction ||
                   (error->code == PlanErrorCode::InvalidReference && error->filament_id && error->print_z))) {
            if (!trial.per_layer_shell) {
                BOOST_LOG_TRIVIAL(info) << "[K3 tower coordination] stage=retry_per_layer_shell material="
                    << trial.shell_filament << " cause=" << error->message;
                trial = TowerLayoutTrial{};
                trial.per_layer_shell = true;
            } else {
                tried_wall_filaments.insert(trial.shell_filament);
                const auto next = std::find_if(trial.wall_candidates.begin(), trial.wall_candidates.end(),
                    [&](unsigned f) { return !tried_wall_filaments.count(f); });
                if (next == trial.wall_candidates.end()) return placement_error ? placement_error : error;
                BOOST_LOG_TRIVIAL(info) << "[K3 tower coordination] stage=retry_shell_material material="
                    << *next << " cause=" << error->message;
                wall_settings.preferred_shell_filament = *next;
                source_tower.reset();
                trial = TowerLayoutTrial{};
            }
        } else return error;
    }
}

// Keep reservations and support geometry immutable. Only the export copy loses
// the prefix, after all candidates and structural fill have been compared.
void trim_tower_starts(PreparedExecutionInput &input)
{
    if (input.tower_starts.empty()) return;
    const auto &events = input.plan.events;
    size_t i = 0;
    for (auto &device : input.transactions) {
        double removed = 0., before_source = 0.;
        bool has_source = false;
        for (; i < events.size(); ++i) {
            const auto &event = events[i];
            if (!event.deposition) continue;
            if (event.transaction_id != device.id) break;
            auto &binding = input.paths[event.deposition->path.index];
            if (!binding.tower_source) { has_source = true; continue; }
            if (!binding.tower_source->purge) continue;
            auto &path = binding.path;
            const double multiplier = TowerPlanning::material(*input.tower_input, event.deposition->nozzle.filament_id)->extrusion_multiplier;
            if (const auto *start = input.tower_start(event.id)) {
                const double full = path.total_volume();
                path.polyline.points.front() = start->entry;
                removed = (full - path.total_volume()) * multiplier;
            }
            if (!has_source) before_source += path.total_volume() * multiplier;
        }
        if (removed == 0.) continue;
        device.tower_flush_volume -= removed;
        device.tower_purge_volume -= removed;
        // The inset must not initiate another device flush (minimum 100 mm3).
        // Keep the planned device command but report only deposited credit.
        device.tower_flush_credit = std::min(device.tower_flush_credit, before_source);
    }
}

ValidationResult validate_tower_candidate(TowerProgress &progress, const PreparedExecutionInput &candidate)
{
    progress.report(_u8L("Validating tower paths"));
    return validate_execution_tower_candidate(progress.print, candidate);
}

nlohmann::json cost_report(const ExecutionOrderCost &cost)
{
    return {{"extra_material_mm3", cost.device_mm3 + cost.tower_mm3}, {"device_mm3", cost.device_mm3},
        {"tower_mm3", cost.tower_mm3}, {"purge_mm3", cost.purge_mm3}, {"credit_mm3", cost.credit_mm3},
        {"tower_depth_mm", cost.tower_depth_mm}, {"transactions", cost.transactions}, {"tower_visits", cost.tower_visits},
        {"physical_switches", cost.physical_switches}, {"resident_replacements", cost.resident_replacements},
        {"initializations", cost.initializations}, {"travel_mm", cost.travel_mm},
        {"start_travel_seconds", 0.}, {"ironing_seconds", cost.ironing_seconds},
        {"tower_seconds", cost.tower_seconds}, {"motion_seconds", cost.motion_seconds}};
}

ValidationResult restore_selected_source_order(PreparedExecutionInput &candidate, const PreparedExecutionInput &selected,
    const std::function<void()> &cancel)
{
    std::unordered_map<PlanId, const ExecutionEvent *> original;
    for (const auto &event : candidate.plan.events) original.emplace(event.id, &event);
    std::vector<ExecutionEvent> events;
    events.reserve(candidate.plan.events.size());
    for (const auto &event : selected.plan.events) {
        checkpoint(cancel);
        const auto it = original.find(event.id);
        if (it != original.end()) {
            events.push_back(*it->second);
            original.erase(it);
        }
    }
    if (!original.empty() || events.size() != candidate.plan.events.size())
        return failure(PlanErrorCode::InvalidReference, "Selected tower order is missing an original source event.");
    candidate.plan.events = std::move(events);
    return std::nullopt;
}

ValidationResult remove_stale_tower_demands(TowerProgress &progress, const PreparedExecutionInput &source,
    const ExecutionTowerSettings &settings, PreparedExecutionInput &selected, size_t &attempts,
    nlohmann::json &report, const std::function<void()> &cancel)
{
    const Print &print = progress.print;
    const auto *profile = execution_tower_profile_context(print, source);
    const auto &incumbent_tower = *selected.tower_input;
    if (!profile || incumbent_tower.demands.empty()) return std::nullopt;

    progress.start(_u8L("Checking redundant purges"));
    const bool first_auto = automatic_filament_order(*profile, true);
    const bool other_auto = automatic_filament_order(*profile, false);
    const auto visits = visits_from_plan(selected, *selected.tower_plan);
    const auto first_source = std::find_if(visits.begin(), visits.end(), [](const Visit &visit) { return visit.source != nullptr; });
    if (first_source == visits.end()) return std::nullopt;
    const auto replay = replay_visits(print.config(), incumbent_tower, visits, cancel);
    if (const auto *error = std::get_if<PlanError>(&replay)) return *error;

    // Replay can add a source demand for a temporary material interruption.
    // Remove it only if its anchor and all its purge bands are now after the
    // first source in the same continuous material run.
    std::set<PlanId> stale, required;
    for (const auto &run : std::get<std::vector<VisitRun>>(replay)) {
        checkpoint(cancel);
        std::set<PlanId> later_sources;
        size_t first = run.begin;
        while (first < run.end && !visits[first].source) ++first;
        for (size_t i = first + (first < run.end); i < run.end; ++i)
            if (visits[i].source && (visits[i].z == first_source->z ? first_auto : other_auto))
                later_sources.insert(visits[i].source->id);
        for (size_t i = run.begin; i < run.end; ++i) {
            const auto *band = visits[i].band;
            if (!band || !band->demand_id) continue;
            if (i > first && later_sources.count(band->before_event_id))
                stale.insert(band->demand_id);
            else
                required.insert(band->demand_id);
        }
    }

    TowerPlanningInput tower = incumbent_tower;
    PlanId next_demand = source_identity_limit(source);
    for (const auto &anchor : tower.anchors) next_demand = std::max(next_demand, anchor.event_id);
    for (const auto &demand : tower.auxiliary_demands) next_demand = std::max(next_demand, demand.id);
    nlohmann::json removed = nlohmann::json::array();
    for (auto &demand : tower.demands) {
        next_demand = std::max(next_demand, demand.id);
        if (demand.required_volume == 0. || !stale.count(demand.id) || required.count(demand.id)) continue;
        removed.push_back({{"demand_id", demand.id}, {"source_anchor_id", demand.before_event_id}, {"volume_mm3", demand.required_volume}});
        // Keep the verified material and Z for the structural band. Recompute its
        // depth from real support needs without reserving a redundant purge prefix.
        demand.required_volume = 0.;
    }
    if (removed.empty()) return std::nullopt;

    auto &cleanup = report["steady_flow_cleanup"];
    cleanup = {{"removed_demands", std::move(removed)}, {"width_mm", tower.layout.width}, {"result", "retained"}};
    PreparedExecutionInput candidate = source;
    if (auto error = restore_selected_source_order(candidate, selected, cancel)) return error;
    tower.auxiliary_demands.clear(); // Structural references must be regenerated for the new bands.
    TowerLayoutTrial trial;
    trial.compact_structure = tower.compact_structure;
    auto error = coordinate_tower_demands(progress, candidate, settings, trial, std::move(tower), next_demand, cancel);
    if (!error) error = validate_tower_candidate(progress, candidate);
    if (error) {
        if (stop_tower_candidate_search(*error)) return error;
        cleanup["reason"] = error->message;
        return std::nullopt;
    }
    const auto incumbent = execution_order_cost(print.config(), selected, cancel);
    const auto rebuilt = execution_order_cost(print.config(), candidate, cancel);
    if (incumbent) cleanup["incumbent_cost"] = cost_report(*incumbent);
    if (rebuilt) cleanup["rebuilt_cost"] = cost_report(*rebuilt);
    // A necessary band can remain unchanged as structure. Accept a corrected
    // purge ledger at the same cost, and measure any saving from emitted E.
    if (!incumbent || !rebuilt || !preserves_execution_order_cost(*rebuilt, *incumbent) ||
        rebuilt->purge_mm3 + EPSILON >= incumbent->purge_mm3 ||
        rebuilt->resident_replacements > incumbent->resident_replacements ||
        candidate.startup_prime_filament(print.config()) != selected.startup_prime_filament(print.config())) {
        cleanup["reason"] = "The rebuild did not reduce redundant purge within the validated material, tool-change and motion costs.";
        return std::nullopt;
    }
    cleanup["result"] = "selected";
    attempts += trial.coordination_attempts;
    selected = std::move(candidate);
    return std::nullopt;
}

ValidationResult reduce_wall_only_changes(TowerProgress &progress, const PreparedExecutionInput &source,
    const ExecutionTowerSettings &settings, PreparedExecutionInput &selected, size_t &attempts,
    nlohmann::json &report, const std::function<void()> &cancel)
{
    const Print &print = progress.print;
    if (!automatic_common_wall(*selected.tower_input) || selected.tower_plan->shell_slot == invalid_index)
        return std::nullopt;
    progress.start(_u8L("Choosing tower wall material"));
    size_t walls = wall_only_bands(visits_from_plan(selected, *selected.tower_plan)).size();
    if (walls == 0) return std::nullopt;
    auto best = execution_order_cost(print.config(), selected, cancel);
    if (!best) return std::nullopt;

    PreparedExecutionInput ordered = source;
    if (auto error = restore_selected_source_order(ordered, selected, cancel)) return error;
    const unsigned start = selected.startup_prime_filament(print.config());
    const auto materials = selected.tower_input->materials;
    const unsigned original_wall = selected.tower_input->shell_filament;
    auto &audit = report["wall_only_changes"];
    audit["original_wall_bands"] = walls;
    audit["original_cost"] = cost_report(*best);
    for (const auto &material : materials) {
        if (!walls) break;
        const unsigned filament = material.nozzle.filament_id;
        if (filament == original_wall) continue;
        auto trial_settings = settings;
        trial_settings.preferred_shell_filament = filament;
        PreparedExecutionInput candidate = ordered;
        size_t candidate_attempts = 0;
        auto error = build_ordered_tower(progress, candidate, trial_settings, candidate_attempts, cancel,
            "selected", "alternate_wall_material");
        attempts += candidate_attempts;
        if (!error) error = validate_tower_candidate(progress, candidate);
        if (error) {
            if (stop_tower_candidate_search(*error)) return error;
            continue;
        }
        if (candidate.startup_prime_filament(print.config()) != start ||
            candidate.tower_plan->shell_slot == invalid_index || candidate.tower_input->shell_filament != filament) continue;
        const auto cost = execution_order_cost(print.config(), candidate, cancel);
        if (!cost || cost->transactions > best->transactions || cost->physical_switches > best->physical_switches ||
            cost->resident_replacements > best->resident_replacements || cost->initializations > best->initializations ||
            cost->device_mm3 > best->device_mm3 + EPSILON || cost->purge_mm3 > best->purge_mm3 + EPSILON) continue;
        const size_t remaining = wall_only_bands(visits_from_plan(candidate, *candidate.tower_plan)).size();
        const bool fewer_changes = cost->transactions < best->transactions || cost->physical_switches < best->physical_switches ||
            cost->resident_replacements < best->resident_replacements;
        const double consumed = cost->device_mm3 + cost->tower_mm3;
        const double previous = best->device_mm3 + best->tower_mm3;
        if (consumed > previous + EPSILON || (!fewer_changes && remaining >= walls && consumed >= previous - EPSILON))
            continue;
        audit["selected_wall_filament"] = filament;
        audit["selected_cost"] = cost_report(*cost);
        audit["selected_wall_bands"] = remaining;
        best = cost;
        walls = remaining;
        selected = std::move(candidate);
    }
    return std::nullopt;
}

// Try one new layout only when the incumbent actually leaves a model nozzle
// for the tower and returns to it before the next source visit.
ValidationResult reduce_support_changes(TowerProgress &progress, const PreparedExecutionInput &source,
    const ExecutionTowerSettings &settings, PreparedExecutionInput &selected, size_t &attempts,
    nlohmann::json &report, const std::function<void()> &cancel)
{
    const Print &print = progress.print;
    const auto &config = print.config();
    const auto &current = *selected.tower_input;
    if (config.wipe_tower_no_sparse_layers.value || !automatic_common_wall(current) ||
        selected.tower_plan->shell_slot == invalid_index) return {};
    const auto runs = TowerPlanning::source_support_runs(current, cancel);
    if (runs.empty()) return {};
    const auto &first = current.anchors[runs.front().first];
    const unsigned filament = first.filament_id;
    bool inside = false, interrupted = false;
    auto run = runs.begin();
    for (const auto &event : selected.tower_plan->schedule) {
        checkpoint(cancel);
        if (event.anchor_id == current.anchors[run->first].event_id) inside = true;
        if (event.anchor_id == current.anchors[run->last].event_id) {
            inside = false;
            if (++run == runs.end()) break;
        }
        if (inside && event.band_id && event.filament_id != filament) {
            interrupted = true;
            break;
        }
    }
    if (!interrupted) return {};
    for (const auto &event : source.plan.events) {
        checkpoint(cancel);
        if (!event.deposition || !source.paths.at(event.deposition->path.index).model_source) return {};
    }

    const auto start = std::chrono::steady_clock::now();
    const auto baseline = execution_order_cost(config, selected, cancel);
    if (!baseline || baseline->resident_replacements) return {};
    auto &audit = report["source_aligned_support"];
    audit = {{"result", "retained"}, {"original_shell_filament", current.shell_filament},
        {"support_filament", filament}, {"original_cost", cost_report(*baseline)}, {"intervals", nlohmann::json::array()}};
    for (const auto &interval : runs) {
        const auto &target = current.anchors[interval.last + 1];
        audit["intervals"].push_back({{"bottom_mm", current.anchors[interval.first].print_z},
            {"top_mm", current.anchors[interval.last].print_z}, {"target_filament", target.filament_id},
            {"target_event_id", target.event_id}});
    }
    const auto finish = [&](const std::string &reason) {
        if (!reason.empty()) audit["reason"] = reason;
        audit["elapsed_ms"] = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    };
    PreparedExecutionInput candidate = source;
    if (auto error = restore_selected_source_order(candidate, selected, cancel)) return error;
    auto trial_settings = settings;
    trial_settings.preferred_shell_filament = filament;
    auto collected = collect_tower_source(print, candidate, trial_settings, cancel, true);
    if (auto error = std::get_if<PlanError>(&collected)) {
        if (stop_tower_candidate_search(*error)) return *error;
        finish(error->message);
        return {};
    }
    auto tower = std::get<TowerPlanningInput>(std::move(collected));
    tower.source_aligned_support = true;
    // The unchanged bed cover may start before the first model material.
    // Retain its switch back to that first source, with a fresh demand ID.
    std::unordered_map<PlanId, const TowerPurgeDemand *> original_demands;
    for (const auto &demand : current.demands) {
        checkpoint(cancel);
        original_demands.emplace(demand.before_event_id, &demand);
    }
    const auto &startup = current.anchors.front();
    if (selected.initial_filament != startup.filament_id) {
        const auto found = original_demands.find(startup.event_id);
        if (found == original_demands.end() || found->second->filament_id != startup.filament_id) {
            finish("Missing first source purge.");
            return {};
        }
        PlanId next = source_identity_limit(candidate);
        for (const auto &demand : tower.demands) next = std::max(next, demand.id);
        const PlanId id = allocate_tower_demand(next);
        tower.demands.push_back({id, id, startup.event_id, startup.filament_id, found->second->required_volume});
    }
    TowerLayoutTrial trial;
    auto error = coordinate_execution_tower(progress, candidate, trial_settings, trial, std::move(tower), cancel);
    audit["coordination_attempts"] = trial.coordination_attempts;
    if (!error) error = validate_tower_candidate(progress, candidate);
    if (error) {
        finish(error->message);
        if (stop_tower_candidate_search(*error)) return error;
        return {};
    }
    for (const auto &demand : candidate.tower_input->demands) {
        checkpoint(cancel);
        const auto original = original_demands.find(demand.before_event_id);
        if (original == original_demands.end() || original->second->filament_id != demand.filament_id ||
            std::abs(original->second->required_volume - demand.required_volume) > EPSILON) {
            finish("The candidate changed a required source purge.");
            return {};
        }
    }
    const auto cost = execution_order_cost(config, candidate, cancel);
    if (cost) audit["candidate_cost"] = cost_report(*cost);
    if (!cost || candidate.initial_filament != selected.initial_filament ||
        candidate.startup_prime_filament(config) != selected.startup_prime_filament(config) ||
        cost->physical_switches >= baseline->physical_switches || cost->resident_replacements ||
        cost->purge_mm3 > baseline->purge_mm3 + EPSILON || !improves_execution_order_cost(*cost, *baseline)) {
        finish("The tower did not reduce switching and material within the original start, depth and motion budgets.");
        return {};
    }
    finish({});
    audit["result"] = "selected";
    attempts += trial.coordination_attempts;
    selected = std::move(candidate);
    return {};
}

// A new Z cover is worth trying only on lanes with actual auxiliary purges
// and enough consecutive fill to eliminate at least one structural layer.
bool has_mergeable_structure(const TowerPlanningInput &input, const MultiDiameterTowerPlan &plan,
                             const std::function<void()> &cancel)
{
    if (!automatic_common_wall(input) || input.per_layer_shell || !input.use_purge_as_support ||
        input.auxiliary_demands.empty() || plan.shell_slot == invalid_index) return false;
    std::set<TowerSlotGroup> parallel_lanes;
    for (const auto &slot : plan.slots)
        if (slot.lane != 0) parallel_lanes.emplace(slot.adhesion_category, slot.nozzle_diameter);
    std::set<PlanId> auxiliary;
    for (const auto &d : input.auxiliary_demands) auxiliary.insert(d.id);
    struct Run {
        unsigned filament = invalid_tool;
        double bottom = 0.;
        size_t count = 0;
        bool charged = false;
    };
    std::vector<Run> runs(plan.slots.size());
    for (const TowerBand &band : plan.bands) {
        checkpoint(cancel);
        if (band.kind != TowerBandKind::Interior) continue;
        const auto &slot = plan.slots[band.slot];
        if (parallel_lanes.count({slot.adhesion_category, slot.nozzle_diameter})) continue;
        auto &run = runs[band.slot];
        const bool charged = auxiliary.count(band.demand_id) != 0;
        if (band.span.bottom_z <= EPSILON || (band.demand_id && !charged)) {
            run = {};
            continue;
        }
        if (run.filament != band.filament_id) run = {band.filament_id, band.span.bottom_z};
        run.charged |= charged;
        if (++run.count < 2 || !run.charged) continue;
        const auto &window = TowerPlanning::material(input, band.filament_id)->nozzle.heights;
        if (band.span.top_z - run.bottom <= (run.count - 1) * window.maximum + EPSILON) return true;
    }
    return false;
}

enum class TowerVisitChange { GroupSupport, MergeStructure };

// Keep the winning source order and slot layout. A previous auxiliary purge can
// become plain support once it shares a real change, so replay from primary demands.
ValidationResult reduce_tower_visits(TowerVisitChange change, TowerProgress &progress, const PreparedExecutionInput &source,
    const ExecutionTowerSettings &settings, PreparedExecutionInput &selected, size_t &attempts,
    nlohmann::json &report, const std::function<void()> &cancel)
{
    const auto &config = progress.print.config();
    const auto &current = *selected.tower_input;
    if (config.wipe_tower_no_sparse_layers.value || !current.compact_structure ||
        current.source_aligned_support || current.demands.empty()) return {};
    const bool merge = change == TowerVisitChange::MergeStructure;
    if (merge && !has_mergeable_structure(current, *selected.tower_plan, cancel)) return {};
    auto before = TowerPlanning::tower_visit_summary(current, *selected.tower_plan, cancel);
    if (!merge && before.split_anchors.empty()) return {};
    const auto baseline = execution_order_cost(config, selected, cancel);
    if (!baseline) return {};

    auto &audit = report[merge ? "structure_layers" : "same_layer_support"];
    audit = {{"result", "retained"}, {"original_cost", cost_report(*baseline)},
        {"split_before", before.split_groups}, {"entries_before", before.entries},
        {"returns_before", before.material_returns},
        {"candidate_anchors", before.split_anchors.size()}};
    progress.start(_u8L("Planning wipe tower"));
    PreparedExecutionInput candidate = source;
    if (auto error = restore_selected_source_order(candidate, selected, cancel)) return error;
    TowerPlanningInput tower = current;
    if (merge) tower.merge_structure_layers = true;
    else tower.grouped_support_anchors = std::move(before.split_anchors);
    tower.auxiliary_demands.clear();
    for (auto &demand : tower.demands) demand.transaction_id = demand.id;
    TowerLayoutTrial trial;
    trial.compact_structure = current.compact_structure;
    trial.allow_sharing = current.allow_shared_primary_slots;
    trial.individual_groups = current.individual_slot_groups;
    trial.per_layer_shell = current.per_layer_shell;
    auto error = coordinate_execution_tower(progress, candidate, settings, trial, std::move(tower), cancel);
    audit["coordination_attempts"] = trial.coordination_attempts;
    if (!error) error = validate_tower_candidate(progress, candidate);
    if (error) {
        if (error->code == PlanErrorCode::Cancelled) return error;
        // A placement failure for this optional trial cannot invalidate the incumbent.
        audit["reason"] = error->message;
        return {};
    }

    const auto &rebuilt = *candidate.tower_input;
    // Replay can append a purge before a source that used to follow an auxiliary
    // tower visit. Keep every existing reservation intact and require a net switch
    // saving when this happens. The candidate has already passed full validation.
    if (rebuilt.demands.size() < current.demands.size() ||
        !std::equal(current.demands.begin(), current.demands.end(), rebuilt.demands.begin(),
            [](const TowerPurgeDemand &a, const TowerPurgeDemand &b) {
                return a.id == b.id && a.before_event_id == b.before_event_id &&
                       a.filament_id == b.filament_id && a.required_volume == b.required_volume;
            })) {
        audit["reason"] = "The candidate changed a required source purge.";
        return {};
    }
    const size_t added = rebuilt.demands.size() - current.demands.size();
    audit["added_source_purges"] = added;
    const auto after = TowerPlanning::tower_visit_summary(rebuilt, *candidate.tower_plan, cancel);
    audit["split_after"] = after.split_groups;
    audit["returns_after"] = after.material_returns;
    audit["entries_after"] = after.entries;
    const auto cost = execution_order_cost(config, candidate, cancel);
    if (cost) audit["candidate_cost"] = cost_report(*cost);
    // Three visits becoming two still leave one split group. In that case
    // require a real saving in both tower visits and total tool changes.
    const bool fewer_visits = cost && cost->tower_visits < baseline->tower_visits &&
                              cost->transactions < baseline->transactions;
    if (merge) {
        audit["bands_before"] = selected.tower_plan->bands.size();
        audit["bands_after"] = candidate.tower_plan->bands.size();
        const auto &original = selected.tower_plan->reservations;
        const auto &reservations = candidate.tower_plan->reservations;
        if (added || original.size() != reservations.size() ||
            !std::equal(original.begin(), original.end(), reservations.begin(),
                [](const TowerReservation &a, const TowerReservation &b) {
                    return a.demand_id == b.demand_id && a.slot == b.slot &&
                           a.span.bottom_z == b.span.bottom_z && a.span.top_z == b.span.top_z;
                })) {
            audit["reason"] = "The merged structure changed a source purge reservation.";
            return {};
        }
        if (candidate.tower_plan->bands.size() >= selected.tower_plan->bands.size() ||
            !fewer_visits || cost->physical_switches >= baseline->physical_switches ||
            cost->purge_mm3 + EPSILON >= baseline->purge_mm3 || !improves_execution_order_cost(*cost, *baseline)) {
            audit["reason"] = "The merged structure did not reduce changes, purge and total material within the original budgets.";
            return {};
        }
    }
    if (after.split_groups > before.split_groups || after.material_returns > before.material_returns ||
        (!fewer_visits && after.split_groups == before.split_groups && after.material_returns == before.material_returns) ||
        after.entries > before.entries ||
        !cost || !preserves_execution_order_cost(*cost, *baseline) ||
        (added && cost->transactions >= baseline->transactions) ||
        cost->resident_replacements > baseline->resident_replacements || cost->tower_visits > baseline->tower_visits ||
        cost->purge_mm3 > baseline->purge_mm3 + EPSILON ||
        candidate.initial_filament != selected.initial_filament ||
        candidate.startup_prime_filament(config) != selected.startup_prime_filament(config)) {
        audit["reason"] = "Grouping did not reduce tower visits within the original purge, change and motion budgets.";
        return {};
    }
    audit["result"] = "selected";
    attempts += trial.coordination_attempts;
    selected = std::move(candidate);
    return {};
}

// Keep structural savings out of the order and purge comparisons. A cheaper
// tower for a different ordering must not undo an already accepted tool saving.
enum class TowerFillChange { PurgeGrid, MaterialContact, InteriorWidth };

ValidationResult refine_tower_fill(TowerProgress &progress, const PreparedExecutionInput &source,
    PreparedExecutionInput &selected, std::optional<ExecutionOrderCost> &selected_cost, nlohmann::json &report,
    TowerFillChange change, const std::function<void()> &cancel)
{
    const auto &input = *selected.tower_input;
    if (!input.compact_structure || !input.use_purge_as_support || !positive(input.bridge_limit_mm)) return {};
    const bool grid = change == TowerFillChange::PurgeGrid;
    if (grid && progress.print.config().wipe_tower_no_sparse_layers.value) return {};
    const bool width = change == TowerFillChange::InteriorWidth;
    const auto &bands = selected.tower_plan->bands;
    if (width) {
        if (selected.tower_plan->shell_slot == invalid_index || input.source_aligned_support ||
            input.layout.purge.flow != 1. || input.layout.purge.spacing != 1. ||
            std::none_of(bands.begin(), bands.end(), [](const TowerBand &b) {
                return b.kind == TowerBandKind::Interior && !b.sparse_structure && b.purge_volume > 0. && b.span.bottom_z > EPSILON;
            })) return {};
    } else if (!grid && std::none_of(bands.begin(), bands.end(), [](const TowerBand &band) {
        return !band.paths.empty() && band.paths.back().kind == TowerPathKind::MaterialContact;
    })) return {};

    progress.report(_u8L("Checking sparse tower structure"));
    constexpr auto mode = TowerPlanning::SignatureMode::DeferToBinding;
    auto trial = grid ? TowerPlanning::purge_grid_candidate(input, *selected.tower_plan, cancel, mode) :
                        std::make_optional(*selected.tower_plan);
    if (!trial) return {};
    auto &plan = *trial;
    if (!grid && (width ? !TowerPlanning::fit_dense_purge_widths(input, plan, cancel, mode) :
                          !TowerPlanning::thin_material_contacts(input, plan, cancel, mode))) return {};

    // Rebind only the final schedule. No demand replay, order search or resizing.
    auto &audit = report[grid ? "purge_grid" : (width ? "interior_width" : "sparse_structure")];
    if (grid) {
        audit["result"] = "retained";
        audit["grid_bands"] = std::count_if(plan.bands.begin(), plan.bands.end(), [](const TowerBand &band) {
            return std::string_view(band.structure_reason) == "purge_grid";
        });
    } else if (width) {
        audit["result"] = "retained";
        audit["fitted_bands"] = std::count_if(plan.bands.begin(), plan.bands.end(), [](const TowerBand &band) {
            return std::string_view(band.structure_reason) == "fitted_purge_rows";
        });
    } else {
        audit["stage"] = "material_contact";
    }
    PreparedExecutionInput candidate = source;
    if (auto error = restore_selected_source_order(candidate, selected, cancel)) return error;
    auto error = freeze_output(progress.print, candidate, input, std::move(plan), cancel);
    if (!error) error = validate_tower_candidate(progress, candidate);
    if (error) {
        if (stop_tower_candidate_search(*error)) return error;
        audit["reason"] = error->message;
        return {};
    }
    const auto &config = progress.print.config();
    if (!selected_cost) selected_cost = execution_order_cost(config, selected, cancel);
    const auto &before = selected_cost;
    const auto after = execution_order_cost(config, candidate, cancel);
    // Recutting a grid or a fitted raster can move the split by a few XY units.
    const bool recut = grid || width;
    const auto same_purge = [recut](double a, double b) { return recut ? std::abs(a - b) < 0.0001 : a == b; };
    if (!before || !after || !improves_execution_order_cost(*after, *before) ||
        (recut && after->motion_seconds + 0.1 >= before->motion_seconds) ||
        after->physical_switches != before->physical_switches || after->resident_replacements != before->resident_replacements ||
        after->tower_visits != before->tower_visits || candidate.startup_prime_filament(config) != selected.startup_prime_filament(config) ||
        candidate.transactions.size() != selected.transactions.size() ||
        !std::equal(candidate.transactions.begin(), candidate.transactions.end(), selected.transactions.begin(), [&](const auto &a, const auto &b) {
            return same_purge(a.tower_purge_volume, b.tower_purge_volume) && same_purge(a.tower_flush_credit, b.tower_flush_credit) &&
                   a.required_flush_volume == b.required_flush_volume && same_purge(a.device_flush_volume, b.device_flush_volume);
        })) {
        audit["reason"] = "Tower fill did not reduce cost with unchanged visits and purge budgets.";
        return {};
    }
    audit["result"] = "selected";
    audit["before"] = cost_report(*before);
    audit["saved_structure_mm3"] = before->tower_mm3 - after->tower_mm3;
    audit["final_cost"] = cost_report(*after);
    selected = std::move(candidate);
    selected_cost = after;
    return {};
}

// The final lattice and the actual purge entries are now known. Only route
// existing beads inside a visit. Never repeat sizing or residency selection.
ValidationResult refine_tower_travel(TowerProgress &progress, const PreparedExecutionInput &source,
    PreparedExecutionInput &selected, std::optional<ExecutionOrderCost> before, nlohmann::json &report,
    const std::function<void()> &cancel)
{
    const auto &config = progress.print.config();
    if (config.wipe_tower_no_sparse_layers.value || !selected.tower_input->compact_structure ||
        selected.tower_plan->bands.empty()) return {};
    auto plan = *selected.tower_plan;
    auto changes = shorten_tower_routes(config, selected, plan, cancel);
    if (!changes.groups) return {};
    if (!before) before = execution_order_cost(config, selected, cancel);
    if (!before) return {};

    auto &audit = report["tower_travel"];
    audit = {{"result", "retained"}, {"before", cost_report(*before)}, {"groups", changes.groups},
        {"reordered_groups", changes.reordered_groups}, {"reversed_support_ids", std::move(changes.reversed_support_ids)}};
    PreparedExecutionInput candidate = source;
    auto error = restore_selected_source_order(candidate, selected, cancel);
    if (!error) error = freeze_output(progress.print, candidate, *selected.tower_input, std::move(plan), cancel);
    if (!error) error = validate_tower_candidate(progress, candidate);
    if (error) {
        if (error->code == PlanErrorCode::Cancelled) return error;
        audit["reason"] = error->message;
        return {};
    }

    const auto after = execution_order_cost(config, candidate, cancel);
    if (!after || after->travel_mm + 0.01 >= before->travel_mm || after->motion_seconds >= before->motion_seconds ||
        after->physical_switches != before->physical_switches || after->resident_replacements != before->resident_replacements ||
        after->initializations != before->initializations || after->tower_visits != before->tower_visits ||
        candidate.initial_filament != selected.initial_filament || candidate.tower_starts != selected.tower_starts ||
        !std::equal(candidate.transactions.begin(), candidate.transactions.end(), selected.transactions.begin(),
            selected.transactions.end(), [](const auto &a, const auto &b) {
                return a.id == b.id && a.required_flush_volume == b.required_flush_volume &&
                       a.tower_purge_volume == b.tower_purge_volume && a.tower_flush_credit == b.tower_flush_credit &&
                       a.device_flush_volume == b.device_flush_volume && a.tower_brim_volume == b.tower_brim_volume &&
                       std::abs(a.tower_flush_volume - b.tower_flush_volume) < 1.e-6 &&
                       a.tool_change_pos.isApprox(b.tool_change_pos, 0.) && a.wipe_start.isApprox(b.wipe_start, 0.) &&
                       a.wipe_max.isApprox(b.wipe_max, 0.) && a.outer_wall_wipe_segments == b.outer_wall_wipe_segments;
            })) {
        audit["reason"] = "Routing did not shorten travel and motion with unchanged tower visits and purge budgets.";
        return {};
    }
    audit["result"] = "selected";
    audit["final_cost"] = cost_report(*after);
    audit["saved_travel_mm"] = before->travel_mm - after->travel_mm;
    selected = std::move(candidate);
    return {};
}

} // namespace

ValidationResult prepare_execution_tower(const Print &print, PreparedExecutionInput &input,
    const ExecutionTowerSettings &settings, const std::function<void()> &cancel)
{
    TowerProgress progress{print, _u8L("Planning wipe tower")};
    size_t attempts = 0;
    nlohmann::json report = {{"enabled", settings.evaluate_source_order}, {"selected", "existing"},
        {"candidates", nlohmann::json::array()}};
    // Independence across instances relies on the common placed-path preflight.
    // Unchecked exports and belt workflows retain their original source order.
    const bool order_by_nozzle = settings.evaluate_source_order && input.has_model_plan() &&
        !input.object_path_conflict && !print.get_no_check_flag() && !print.config().machine_is_belt;
    PreparedExecutionInput selected = input;
    TowerSourceOrder grouping;
    if (order_by_nozzle) {
        progress.start(_u8L("Planning filament order"));
        const auto start = std::chrono::steady_clock::now();
        order_execution_by_nozzle(selected, print.config(), print.full_print_config(), cancel, &grouping);
        report["selected"] = "layer_nozzle_order";
        if (print.config().enable_prime_tower.value)
            group_support_with_model(selected, print.full_print_config(), grouping, cancel);
        if (grouping.changed()) {
            report["support_model_order"] = {{"result", "selected"}, {"model_joined", grouping.model_joined},
                {"model_advanced", grouping.model_advanced}, {"support_deferred", grouping.support_deferred},
                {"saved_source_changes", grouping.saved_changes},
                {"elapsed_ms", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count()}};
        }
    }
    progress.start(_u8L("Planning wipe tower"));
    const auto &order = report["selected"].get_ref<const std::string &>();
    BOOST_LOG_TRIVIAL(info) << "[K3 tower order] " << report.dump();
    if (auto error = build_ordered_tower(progress, selected, settings, attempts, cancel, order.c_str())) {
        if (!grouping.changed() || error->code == PlanErrorCode::Cancelled) return error;
        // Only retry on failure. Both schedules start with fresh anchors and purge ledgers.
        report["support_model_order"]["result"] = "retained";
        report["support_model_order"]["reason"] = error->message;
        BOOST_LOG_TRIVIAL(info) << "[K3 tower order] retrying original source order: " << error->message;
        selected = input;
        order_execution_by_nozzle(selected, print.config(), print.full_print_config(), cancel);
        if (auto retry = build_ordered_tower(progress, selected, settings, attempts, cancel, order.c_str())) return retry;
    }
    if (print.config().enable_prime_tower.value) {
        if (order_by_nozzle)
            if (auto error = remove_stale_tower_demands(progress, input, settings, selected, attempts, report, cancel)) return error;
        if (auto error = reduce_wall_only_changes(progress, input, settings, selected, attempts, report, cancel)) return error;
        if (order_by_nozzle) {
            if (auto error = reduce_support_changes(progress, input, settings, selected, attempts, report, cancel)) return error;
            for (auto change : {TowerVisitChange::GroupSupport, TowerVisitChange::MergeStructure})
                if (auto error = reduce_tower_visits(change, progress, input, settings, selected, attempts, report, cancel)) return error;
        }
        std::optional<ExecutionOrderCost> selected_cost;
        if (selected.tower_input->use_purge_as_support) {
            report["sparse_structure"]["result"] = "planned";
            for (auto change : {TowerFillChange::PurgeGrid, TowerFillChange::MaterialContact, TowerFillChange::InteriorWidth})
                if (auto error = refine_tower_fill(progress, input, selected, selected_cost, report, change, cancel)) return error;
            const auto &bands = selected.tower_plan->bands;
            const auto count = std::count_if(bands.begin(), bands.end(), [](const TowerBand &band) { return band.sparse_structure; });
            report["sparse_structure"]["sparse_bands"] = count;
        }
        if (order_by_nozzle)
            if (auto error = refine_tower_travel(progress, input, selected, selected_cost, report, cancel)) return error;
    }
    trim_tower_starts(selected);
    input = std::move(selected);

    write_diagnostics("tower", [&](std::ostream &out) { write_tower_diagnostics(out, print, input, attempts, report); });
    double device = 0., tower = 0., purge = 0., brim = 0., credit = 0.;
    for (const auto &tx : input.transactions) {
        device += tx.device_flush_volume;
        tower += tx.tower_flush_volume;
        purge += tx.tower_purge_volume;
        brim += tx.tower_brim_volume;
        credit += tx.tower_flush_credit;
    }
    BOOST_LOG_TRIVIAL(info) << "[K3 tower coordination] stage=ready attempts=" << attempts
        << " events=" << input.plan.events.size() << " transactions=" << input.transactions.size()
        << " tower_bands=" << input.tower_plan->bands.size() << " device_mm3=" << device
        << " tower_mm3=" << tower << " purge_mm3=" << purge << " credited_mm3=" << credit << " brim_mm3=" << brim;
    return std::nullopt;
}

} // namespace Slic3r::MultiDiameter
