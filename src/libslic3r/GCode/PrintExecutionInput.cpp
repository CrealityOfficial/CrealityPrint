#include "PrintExecutionInput.hpp"
#include "PrintExecutionTower.hpp"

#include "../ClipperUtils.hpp"
#include "../Flow.hpp"
#include "../Layer.hpp"
#include "../ModelInstance.hpp"
#include "../ModelVolume.hpp"
#include "../Print.hpp"
#include "../MultiDiameterModel.hpp"
#include "../SupportMergePlan.hpp"
#include "../AdhesionPlan.hpp"
#include "../Geometry/ConvexHull.hpp"
#include "../Exception.hpp"
#include "../I18N.hpp"

#include <algorithm>
#include <chrono>
#include <map>
#include <numeric>
#include <set>
#include <sstream>
#include <iomanip>
#include <boost/log/trivial.hpp>
#include <tuple>
#include <typeinfo>

#include <cmath>
#include <unordered_map>
#include <unordered_set>

namespace Slic3r {
namespace MultiDiameter {

unsigned PreparedExecutionInput::startup_prime_filament(const PrintConfig &config) const
{
    if (config.filament_is_support.values.empty())
        return initial_filament;
    for (const ExecutionEvent &event : plan.events) {
        if (!event.deposition)
            continue;
        const unsigned filament = event.deposition->nozzle.filament_id;
        if (filament < config.filament_diameter.size() && !config.filament_is_support.get_at(filament))
            return filament;
    }
    return initial_filament;
}

bool same_export_islands(const ExPolygons &actual, const ExPolygons &expected)
{
    return std::is_permutation(actual.begin(), actual.end(), expected.begin(), expected.end());
}

bool same_export_fill_surfaces(const SurfaceCollection &actual, const SurfaceCollection &expected)
{
    return std::equal(actual.surfaces.begin(), actual.surfaces.end(), expected.surfaces.begin(), expected.surfaces.end(),
        [](const Surface &a, const Surface &b) {
            return a.surface_type == b.surface_type && a.thickness == b.thickness &&
                   a.thickness_layers == b.thickness_layers && a.bridge_angle == b.bridge_angle &&
                   a.extra_perimeters == b.extra_perimeters && a.expolygon == b.expolygon;
        });
}

namespace {

PlanError failure(PlanErrorCode code, const std::string &message, PlanId id = 0)
{
    return {code, message, std::nullopt, std::nullopt, std::nullopt, id};
}

bool close(double a, double b)
{
    return std::isfinite(a) && std::isfinite(b) &&
           std::abs(a - b) <= 1e-5 * std::max({1., std::abs(a), std::abs(b)});
}

bool valid_xy(const Vec2d &point)
{
    const double limit = unscale<double>(std::numeric_limits<coord_t>::max()) / 2.;
    return point.allFinite() && point.cwiseAbs().maxCoeff() < limit;
}

bool same_topology(const FilamentChangeTopology &a, const FilamentChangeTopology &b)
{
    if (a.next_filament_id != b.next_filament_id || a.next_physical_nozzle_id != b.next_physical_nozzle_id ||
        a.target_resident_filament_id != b.target_resident_filament_id ||
        a.target_residency_known != b.target_residency_known ||
        a.requires_initialization_flush != b.requires_initialization_flush || a.actions.size() != b.actions.size())
        return false;
    for (size_t i = 0; i < a.actions.size(); ++i)
        if (a.actions[i].type != b.actions[i].type)
            return false;
    return true;
}

std::vector<std::pair<std::string, std::string>> print_config_snapshot(const Print &print)
{
    std::vector<std::pair<std::string, std::string>> result;
    // The effective config drives extrusion, the original profile also carries per-nozzle tower bridge spans.
    for (const ConfigBase *config : {static_cast<const ConfigBase *>(&print.config()),
                                     static_cast<const ConfigBase *>(&print.full_print_config())}) {
        auto keys = config->keys();
        std::sort(keys.begin(), keys.end());
        for (const auto &key : keys)
            result.emplace_back(key, config->opt_serialize(key));
    }
    return result;
}

ValidationResult region_execution_mode(const PrintObject &object)
{
    const auto *regions = object.shared_regions();
    if (!regions) return std::nullopt; // Print::apply will bind the regions before planning.
    const bool sliced = object.is_step_done(posSlice);
    std::set<const PrintRegion *> active;
    for (const auto &range : regions->layer_ranges) {
        if (range.layer_height_range.first >= unscale<double>(object.height()) - EPSILON ||
            range.layer_height_range.second <= 0.)
            continue;
        // Before slicing, modifier/paint candidates have no proven XY overlap.
        // Check primary model parts now; the same preflight checks every real
        // region once raw slices exist, before detached planning/export.
        for (const auto &volume : range.volume_regions)
            if (volume.region && (sliced || (volume.model_volume && volume.model_volume->is_model_part())))
                active.insert(volume.region);
        if (sliced) {
            for (const auto &paint : range.painted_regions)
                if (paint.region) active.insert(paint.region);
            for (const auto &fuzzy : range.fuzzy_skin_painted_regions)
                if (fuzzy.region) active.insert(fuzzy.region);
        }
    }
    using ModelPlanning::supports_native_fill_pattern;
    for (const PrintRegion *region : active) {
        const size_t region_id = size_t(region->print_object_region_id());
        // Rechecks after slicing can prove that a configured modifier/painted
        // region has no geometry. Do not reject that inactive configuration.
        if (sliced && !object.layers().empty() &&
            std::none_of(object.layers().begin(), object.layers().end(), [region_id](const Layer *layer) {
                return region_id < layer->region_count() && !layer->get_region(int(region_id))->raw_slices.empty();
            }))
            continue;
        const PrintRegionConfig &config = region->config();
        const auto reject = [&](const char *option) -> ValidationResult {
            PlanError error = failure(PlanErrorCode::UnsupportedMode,
                "Multi-diameter object " + std::to_string(object.id().id) + " region " + std::to_string(region_id) +
                ": " + option + " requires a task stage not supported by this execution route.");
            error.region = RegionRef {object.id().id, region_id};
            return error;
        };
        if (config.ironing_type.value != IroningType::NoIroning)
            return reject("ironing_type");
        if (config.alternate_extra_wall.value)
            return reject("alternate_extra_wall");
        const bool top_shell = config.top_shell_layers.value != 0 || config.top_shell_thickness.value > 0.;
        const bool bottom_shell = config.bottom_shell_layers.value != 0 || config.bottom_shell_thickness.value > 0.;
        if (config.sparse_infill_density.value > 0. && !supports_native_fill_pattern(config, config.sparse_infill_pattern.value, true))
            return reject("sparse_infill_pattern (including LockedZag component patterns)");
        if (top_shell && !supports_native_fill_pattern(config, config.top_surface_pattern.value, false))
            return reject("top_surface_pattern");
        if (bottom_shell && !supports_native_fill_pattern(config, config.bottom_surface_pattern.value, false))
            return reject("bottom_surface_pattern");
        if ((top_shell || bottom_shell || config.sparse_infill_density.value >= 100. ||
             config.ensure_vertical_shell_thickness.value != evstNone) &&
            !supports_native_fill_pattern(config, config.internal_solid_infill_pattern.value, false))
            return reject("internal_solid_infill_pattern");
    }
    return std::nullopt;
}

ValidationResult controlled_mode(const Print &print, bool planned_support = false)
{
    const PrintConfig &config = print.config();
    if (!multi_nozzle_diameter_mode_enabled(config) || print.is_BBL_printer() || print.objects().empty())
        return failure(PlanErrorCode::UnsupportedMode, "Execution planning requires printable non-BBL objects in multi-diameter mode.");
    if (config.print_sequence.value != PrintSequence::ByLayer)
        return failure(PlanErrorCode::UnsupportedMode, "Multi-diameter execution requires print_sequence by layer.");
    if (config.spiral_mode.value)
        return failure(PlanErrorCode::UnsupportedMode, "Multi-diameter execution does not support spiral_mode.");
    if (!planned_support && (print.objects().size() != 1 || print.objects().front()->instances().size() != 1))
        return failure(PlanErrorCode::UnsupportedMode, "The manual fixture requires exactly one object and one instance.");
    for (const PrintObject *object : print.objects()) {
        if (object->instances().empty())
            return failure(PlanErrorCode::InvalidReference, "A planned object has no printable instance.");
        if (object->belt() || object->config().flush_into_skeleton.value || print.has_prime_volume_solid_skeleton())
            return failure(PlanErrorCode::UnsupportedMode, "Belt and model-purge modes are not implemented by controlled execution.");
        if ((!planned_support && (object->has_support() || !object->support_layers().empty())) ||
            object->has_raft() || (object->has_support() &&
             is_tree(object->config().support_type.value) && !supports_tree_merge_plan(*object)))
            return failure(PlanErrorCode::UnsupportedMode, "Only model execution with resolved ordinary/tree support may export support; fixture support, Organic and raft remain excluded.");
        if (object->config().zaa_enabled.value)
            return failure(PlanErrorCode::UnsupportedMode,
                _u8L("Z-layer anti-aliasing is not currently supported. Disable it before slicing."));
        if (planned_support) {
            const auto object_mode_error = [&](const char *option) {
                return failure(PlanErrorCode::UnsupportedMode, "Multi-diameter object " +
                    std::to_string(object->id().id) + ": " + option + " is not supported by this execution route.");
            };
            if (object->has_support() && support_interface_ironing_enabled(object->config()))
                return object_mode_error("support_ironing");
            if (auto error = region_execution_mode(*object)) return error;
        }
    }
    if (!planned_support && (print.has_skirt() || print.has_brim()))
        return failure(PlanErrorCode::UnsupportedMode, "The manual fixture does not include skirt or brim planning.");
    if (print.calib_mode() != CalibMode::Calib_None)
        return failure(PlanErrorCode::UnsupportedMode, "Calibration is not supported by this engineering entry.");
    if (!planned_support && config.exclude_object.value)
        return failure(PlanErrorCode::UnsupportedMode, "The manual fixture does not schedule object-exclusion tags.");
    if (planned_support && config.z_direction_outwall_speed_continuous.value)
        return failure(PlanErrorCode::UnsupportedMode, "Multi-diameter execution does not support vertical wall-speed smoothing.");
    if (!planned_support && (!config.before_layer_change_gcode.value.empty() || !config.layer_change_gcode.value.empty()))
        return failure(PlanErrorCode::UnsupportedMode, "The manual fixture does not schedule before-layer or layer-change templates.");
    if (config.time_flush_interval.value > 0. && !config.time_flush_gcode.value.empty())
        return failure(PlanErrorCode::UnsupportedMode, "Timed flush scripts would introduce unscheduled device events in controlled execution.");
    // Match the independent tower's enablement, rather than the legacy tower's
    // physical-tool count. A dormant fixed tower slot must not join this print.
    std::vector<unsigned> used_filaments = print.object_extruders();
    const auto support_filaments = print.support_material_extruders();
    used_filaments.insert(used_filaments.end(), support_filaments.begin(), support_filaments.end());
    std::sort(used_filaments.begin(), used_filaments.end());
    used_filaments.erase(std::unique(used_filaments.begin(), used_filaments.end()), used_filaments.end());
    const bool tower_enabled = config.enable_prime_tower.value &&
        (used_filaments.size() > 1 || config.single_extruder_multi_material_priming.value);
    if (tower_enabled && config.wipe_tower_filament.value > 0)
        used_filaments.push_back(unsigned(config.wipe_tower_filament.value - 1));
    // Spare material slots and unused virtual definitions must not change the
    // execution route. Include effective support and fixed tower selections.
    for (unsigned filament : used_filaments) {
        if (print.mixed_filament_manager().mixed_filament_from_id(filament + 1, config.filament_diameter.size()))
            return failure(PlanErrorCode::UnsupportedMode, "Multi-diameter execution does not support virtual mixed material " +
                std::to_string(filament + 1) + ".");
        if (filament >= config.filament_diameter.size())
            return failure(PlanErrorCode::InvalidReference, "Execution material " + std::to_string(filament + 1) +
                " has no physical material configuration.");
        if (!config.material_flow_dependent_temperature.values.empty() &&
            config.material_flow_dependent_temperature.get_at(filament))
            return failure(PlanErrorCode::UnsupportedMode, "Multi-diameter execution does not support flow-dependent temperature for material " +
                std::to_string(filament + 1) + ".");
    }
    for (const auto &item : print.model().get_curr_plate_custom_gcodes().gcodes)
        if (!planned_support || item.type != CustomGCode::PausePrint)
            return failure(PlanErrorCode::UnsupportedMode, "Only ordinary height-based pauses are supported by model execution.");
    return std::nullopt;
}

std::variant<double, PlanError> tower_consumed_volume(const Print &print, const ExtrusionPath &path,
                                                     unsigned filament, PlanId id)
{
    const auto &ratios = print.config().filament_flow_ratio;
    if (filament >= ratios.values.size())
        return failure(PlanErrorCode::InvalidTransaction, "Tower material has no filament flow ratio.", id);
    // process_execution_event resets tower config to the default region before
    // extrusion. _extrude and Extruder::e_per_mm3 together apply each factor once.
    // This is consumed material volume, independent of geometric Flow metadata.
    const double print_ratio = print.default_region_config().print_flow_ratio.value;
    const double filament_ratio = ratios.values[filament];
    const double volume = path.total_volume() * print_ratio * filament_ratio;
    if (!std::isfinite(print_ratio) || print_ratio <= 0. ||
        !std::isfinite(filament_ratio) || filament_ratio <= 0. ||
        !std::isfinite(volume) || volume <= 0.)
        return failure(PlanErrorCode::InvalidTransaction, "Tower flow factors and consumed material volume must be finite and positive.", id);
    return volume;
}

const Layer *bound_layer(const Print &print, const PreparedExecutionInput &input, const ExecutionLayerRef &ref)
{
    const PrintObject *object = print.get_object(ObjectID(ref.object_id));
    if (!object || ref.instance_index >= object->instances().size()) return nullptr;
    if (input.has_model_plan()) {
        const auto *bound = input.find_object(ref.object_id);
        if (!bound || !bound->export_object || ref.instance_index >= bound->instances.size()) return nullptr;
        object = bound->export_object.get();
    }
    if (ref.kind == ExecutionLayerKind::Support)
        return ref.layer_index < object->support_layers().size() ? object->support_layers()[ref.layer_index] : nullptr;
    if (ref.kind != ExecutionLayerKind::Model || ref.layer_index >= object->layers().size()) return nullptr;
    return object->layers()[ref.layer_index];
}

bool model_role(RegionRole role)
{
    return role == RegionRole::Wall || role == RegionRole::SparseInfill ||
           role == RegionRole::SolidInfill || role == RegionRole::Bridge;
}

bool support_role(RegionRole role)
{
    return role == RegionRole::SupportBase || role == RegionRole::SupportInterface;
}

bool same_native_entity(const ExtrusionEntity &actual, const ExtrusionEntity &expected)
{
    if (typeid(actual) != typeid(expected) || actual.role() != expected.role() ||
        actual.can_reverse() != expected.can_reverse() || actual.inset_idx != expected.inset_idx)
        return false;
    if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(&actual))
        if (loop->loop_role() != static_cast<const ExtrusionLoop &>(expected).loop_role()) return false;
    std::vector<const ExtrusionPath *> a, b;
    if (!collect_native_execution_paths(actual, a) || !collect_native_execution_paths(expected, b) || a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i]->role() != b[i]->role() || a[i]->polyline.points != b[i]->polyline.points ||
            a[i]->width != b[i]->width || a[i]->height != b[i]->height || a[i]->mm3_per_mm != b[i]->mm3_per_mm ||
            a[i]->overhang_degree != b[i]->overhang_degree || a[i]->curve_degree != b[i]->curve_degree ||
            a[i]->smooth_speed != b[i]->smooth_speed || a[i]->perimeter_index != b[i]->perimeter_index ||
            a[i]->can_reverse() != b[i]->can_reverse() ||
            a[i]->is_force_no_extrusion() != b[i]->is_force_no_extrusion() ||
            a[i]->zaa_path_policy() != b[i]->zaa_path_policy() ||
            a[i]->is_locked_zag_skeleton() != b[i]->is_locked_zag_skeleton())
            return false;
    return true;
}


using TowerEntityKey = std::pair<PlanId, size_t>;
struct TowerEntitySource {
    const TowerBand *band;
    const TowerPath *path;
    const TowerMaterial *material;
};
using TowerEntityCatalog = std::map<TowerEntityKey, TowerEntitySource>;

bool same_tower_nozzle(const NozzleAssignment &a, const NozzleAssignment &b)
{
    return a.filament_id == b.filament_id && a.physical_nozzle_id == b.physical_nozzle_id &&
        a.diameter == b.diameter && a.heights.minimum == b.heights.minimum && a.heights.maximum == b.heights.maximum;
}

bool same_tower_source(const TowerPlanningInput &a, const TowerPlanningInput &b)
{
    // Compare the source itself, not a signature containing a caller-provided
    // revision. Demands are coordinator output; their ledger is checked below.
    const auto &x = a.layout;
    const auto &y = b.layout;
    if (a.enabled != b.enabled || a.wall_filament != b.wall_filament || a.bridge_limit_mm != b.bridge_limit_mm ||
        a.fixed_shell != b.fixed_shell || a.shell_filament != b.shell_filament ||
        a.use_purge_as_support != b.use_purge_as_support || a.common_shell != b.common_shell ||
        a.shell_adhesion_category != b.shell_adhesion_category ||
        !x.origin.isApprox(y.origin, 0.) || x.rotation_degrees != y.rotation_degrees ||
        x.automatic_width != y.automatic_width || x.configured_width != y.configured_width ||
        (!x.automatic_width && x.width != y.width) || x.corner_rib_length != y.corner_rib_length || x.brim_width != y.brim_width ||
        x.fillet_wall != y.fillet_wall || x.cone_angle != y.cone_angle || x.chamfer != y.chamfer || x.framework != y.framework ||
        x.purge.flow != y.purge.flow || x.purge.spacing != y.purge.spacing ||
        x.purge_start_offset != y.purge_start_offset || x.purge_start_ironing != y.purge_start_ironing ||
        x.minimum_slot_depth != y.minimum_slot_depth || x.maximum_depth != y.maximum_depth || x.slot_gap != y.slot_gap ||
        x.max_slots_per_group != y.max_slots_per_group || x.max_layout_attempts != y.max_layout_attempts ||
        x.max_bands != y.max_bands || x.max_path_points != y.max_path_points ||
        a.bed_layer_heights != b.bed_layer_heights ||
        a.materials.size() != b.materials.size() || a.anchors.size() != b.anchors.size() ||
        a.bed_area != b.bed_area || a.obstacles.size() != b.obstacles.size()) return false;
    for (size_t i = 0; i < a.materials.size(); ++i) {
        const auto &m = a.materials[i];
        const auto &n = b.materials[i];
        if (!same_tower_nozzle(m.nozzle, n.nozzle) || m.adhesion_category != n.adhesion_category ||
            m.line_width != n.line_width || m.preferred_height != n.preferred_height ||
            m.extrusion_multiplier != n.extrusion_multiplier || m.qualified_bridge_span_mm != n.qualified_bridge_span_mm ||
            m.auto_sparse_support != n.auto_sparse_support || m.support_profile_id != n.support_profile_id) return false;
    }
    for (size_t i = 0; i < a.anchors.size(); ++i) {
        const auto &m = a.anchors[i];
        const auto &n = b.anchors[i];
        if (m.event_id != n.event_id || m.print_z != n.print_z || m.layer_z != n.layer_z || m.filament_id != n.filament_id || m.kind != n.kind)
            return false;
    }
    for (size_t i = 0; i < a.obstacles.size(); ++i) {
        const auto &m = a.obstacles[i];
        const auto &n = b.obstacles[i];
        if (m.area != n.area || m.span.bottom_z != n.span.bottom_z ||
            m.span.top_z != n.span.top_z || m.span.height != n.span.height) return false;
    }
    return true;
}

ValidationResult tower_catalog(const Print &print, const PreparedExecutionInput &input,
                                TowerEntityCatalog &catalog, bool freshly_frozen)
{
    if (!input.has_model_plan()) return std::nullopt;
    if (!input.tower_input || !input.tower_plan)
        return failure(PlanErrorCode::StalePlan, "Production execution lacks the current frozen tower source and plan.");
    if (auto error = validate_plan_stamp(input.tower_input->stamp, input.context.stamp)) return error;
    if (auto error = validate_plan_stamp(input.tower_plan->stamp, input.context.stamp)) return error;
    const auto cancel = [&print] { if (print.canceled()) throw CanceledException(); };
    ExecutionTowerSettings settings;
    settings.preferred_shell_filament = input.tower_input->shell_filament;
    for (const TowerAnchor &anchor : input.tower_input->anchors) {
        if (anchor.kind != TowerAnchorKind::Finish) continue;
        if (settings.finish_filament != invalid_tool)
            return failure(PlanErrorCode::InvalidReference, "Tower source contains more than one explicit finish request.");
        settings.finish_filament = anchor.filament_id;
        settings.finish_z = anchor.execution_z();
        for (const auto &demand : input.tower_input->demands)
            if (demand.before_event_id == anchor.event_id) settings.finish_volume += demand.required_volume;
        if (!std::isfinite(settings.finish_volume) || settings.finish_volume <= 0.)
            return failure(PlanErrorCode::InvalidTransaction, "A finishing anchor lacks an explicit positive purge budget.", anchor.event_id);
    }
    auto current = execution_tower_source_input(print, input, settings, cancel);
    if (const auto *error = std::get_if<PlanError>(&current)) return *error;
    const auto &current_source = std::get<TowerPlanningInput>(current);
    if (!same_tower_source(*input.tower_input, current_source))
        return failure(PlanErrorCode::StalePlan, "Frozen tower source differs from the current materials, source order, placement, bed or source geometry.");
    for (const auto &lifecycle : current_source.demands) {
        double required = 0.;
        for (const auto &demand : input.tower_input->demands)
            if (demand.before_event_id == lifecycle.before_event_id && demand.filament_id == lifecycle.filament_id)
                required += demand.required_volume;
        if (!std::isfinite(required) || required + EPSILON < lifecycle.required_volume)
            return failure(PlanErrorCode::InvalidTransaction, "An explicit priming/finish request lost its configured net purge demand.", lifecycle.id);
    }
    if (!freshly_frozen)
        if (auto error = validate_multi_diameter_tower_plan(*input.tower_input, *input.tower_plan, cancel)) return error;
    std::map<unsigned, const TowerMaterial *> materials;
    for (const auto &material : input.tower_input->materials) materials.emplace(material.nozzle.filament_id, &material);
    for (const auto &band : input.tower_plan->bands) {
        cancel();
        const auto material = materials.find(band.filament_id);
        if (material == materials.end())
            return failure(PlanErrorCode::InvalidMapping, "A tower band has no resolved material.", band.id);
        for (size_t i = 0; i < band.paths.size(); ++i)
            if (!catalog.emplace(TowerEntityKey{band.id, i}, TowerEntitySource{&band, &band.paths[i], material->second}).second)
                return failure(PlanErrorCode::DuplicateId, "A tower path source occurs twice.", band.id);
    }
    return std::nullopt;
}

ValidationResult tower_schedule(const Print &print, const PreparedExecutionInput &input)
{
    if (!input.has_model_plan()) return std::nullopt;
    std::map<PlanId, const TowerAnchor *> anchors;
    std::map<PlanId, const TowerBand *> bands;
    for (const auto &anchor : input.tower_input->anchors) anchors.emplace(anchor.event_id, &anchor);
    for (const auto &band : input.tower_plan->bands) bands.emplace(band.id, &band);
    size_t event_index = 0;
    const auto next_extrusion = [&]() -> const ExecutionEvent * {
        while (event_index < input.plan.events.size()) {
            const auto &event = input.plan.events[event_index++];
            if (event.kind == ExecutionEventKind::Extrusion) return &event;
        }
        return nullptr;
    };
    for (const auto &scheduled : input.tower_plan->schedule) {
        if (print.canceled()) throw CanceledException();
        if (scheduled.anchor_id) {
            const auto source = anchors.find(scheduled.anchor_id);
            if (source == anchors.end())
                return failure(PlanErrorCode::InvalidReference, "Tower schedule has an unknown source anchor.", scheduled.anchor_id);
            // Priming/finish anchors define lifecycle demands; only their real
            // deposited bands enter the exporter, never synthetic source paths.
            if (source->second->kind != TowerAnchorKind::Source) continue;
            const auto *event = next_extrusion();
            if (!event || !event->deposition || event->id != scheduled.anchor_id ||
                event->print_z != source->second->execution_z() || event->deposition->nozzle.filament_id != scheduled.filament_id ||
                input.paths[event->deposition->path.index].tower_source)
                return failure(PlanErrorCode::InvalidEvent, "Final export changes the frozen source/tower execution order.", scheduled.anchor_id);
        } else {
            const auto source = bands.find(scheduled.band_id);
            if (source == bands.end())
                return failure(PlanErrorCode::InvalidReference, "Tower schedule has an unknown band.", scheduled.band_id);
            for (size_t i = 0; i < source->second->paths.size(); ++i) {
                const auto *event = next_extrusion();
                if (!event || !event->deposition)
                    return failure(PlanErrorCode::MissingPath, "A scheduled tower band is absent from final export.", scheduled.band_id);
                const auto &binding = input.paths[event->deposition->path.index];
                if (!binding.tower_source || binding.tower_source->band_id != scheduled.band_id ||
                    binding.tower_source->path_index != i ||
                    binding.tower_source->purge != (source->second->paths[i].kind == TowerPathKind::Purge) ||
                    binding.tower_source->brim != (source->second->paths[i].kind == TowerPathKind::Brim) ||
                    binding.tower_source->lifecycle != (anchors.at(source->second->before_event_id)->kind != TowerAnchorKind::Source) ||
                    event->deposition_z() != source->second->span.top_z ||
                    event->print_z != tower_execution_z(*input.tower_input, scheduled.print_z) ||
                    event->deposition->nozzle.filament_id != scheduled.filament_id)
                    return failure(PlanErrorCode::InvalidEvent, "Final export reorders or changes a frozen tower band.", event->id);
            }
        }
    }
    if (next_extrusion()) return failure(PlanErrorCode::InvalidEvent, "Final export contains deposition absent from the tower/source schedule.");
    return std::nullopt;
}

ValidationResult check_real_path(const ExtrusionPath &path, const ExecutionDeposition &deposition,
                                 PlanId id, bool model)
{
    if (path.polyline.points.size() < 2 || path.has_path3() || (!model && path.is_force_no_extrusion()) ||
        !path.polyline.fitting_result.empty() || !std::isfinite(path.length()) || path.length() <= 0. ||
        !std::isfinite(path.width) || path.width <= 0.f || !std::isfinite(path.height) || path.height <= 0.f ||
        !std::isfinite(path.mm3_per_mm) || path.mm3_per_mm <= 0.)
        return failure(PlanErrorCode::MissingPath, "Path requires finite positive planar extrusion metadata, without arc/3D fitting.", id);
    if (!model && (deposition.cross_section != DepositionCrossSection::Ordinary ||
                  deposition.height_policy != ModelHeightPolicy::Normal ||
                  (deposition.role != RegionRole::Wall && deposition.role != RegionRole::Tower)))
        return failure(PlanErrorCode::UnsupportedMode, "Fixture paths remain ordinary walls/tower; recovered model paths require their immutable source.", id);
    const ExtrusionRole role = path.role();
    const bool matches = deposition.role == RegionRole::Wall ? (is_perimeter(role) || (model && role == erGapFill)) :
        deposition.role == RegionRole::SparseInfill ? (role == erInternalInfill || role == erSkinInfill || role == erGapFill) :
        deposition.role == RegionRole::SolidInfill ? (is_solid_infill(role) || role == erBottomSurface || role == erGapFill) :
        deposition.role == RegionRole::Bridge ? (role == erBridgeInfill || role == erInternalBridgeInfill || role == erGapFill) :
        deposition.role == RegionRole::SupportBase ? (role == erSupportMaterial || role == erSupportTransition) :
        deposition.role == RegionRole::SupportInterface ? role == erSupportMaterialInterface :
        deposition.role == RegionRole::Adhesion ? (role == erSkirt || role == erBrim) :
        deposition.role == RegionRole::Tower && role == erWipeTower;
    if (!matches || (!model && deposition.role == RegionRole::Wall && role != erPerimeter && role != erExternalPerimeter))
        return failure(PlanErrorCode::InvalidReference, "Bound native path role disagrees with the event.", id);
    if (!close(path.height, deposition.actual_height) ||
        (deposition.cross_section != DepositionCrossSection::RoundBridge && !close(path.height, deposition.span.height)) ||
        (deposition.cross_section == DepositionCrossSection::RoundBridge &&
         (!close(path.width, path.height) || path.height < deposition.span.height - EPSILON)))
        return failure(PlanErrorCode::InvalidHeight, "Real path cross-section disagrees with the event height or required span.", id);
    if (deposition.bed_contact != close(deposition.span.bottom_z, 0.))
        return failure(PlanErrorCode::InvalidHeight, "Bed-contact metadata disagrees with the real deposition bottom.", id);
    try {
        const Flow flow = deposition.cross_section == DepositionCrossSection::RoundBridge ?
            Flow::bridging_flow(path.width, float(deposition.nozzle.diameter)) :
            Flow(path.width, path.height, float(deposition.nozzle.diameter));
        if (!close(path.mm3_per_mm, flow.mm3_per_mm()))
            return failure(PlanErrorCode::InvalidHeight, "Real path volume per length disagrees with its actual Flow cross-section.", id);
    } catch (const FlowError &) {
        return failure(PlanErrorCode::InvalidHeight, "Real path cannot form its declared Flow cross-section.", id);
    }
    return std::nullopt;
}

ValidationResult check_path(const ExecutionPathBinding &binding, const ExecutionDeposition &deposition, PlanId id)
{
    if (binding.entity) {
        const bool model = binding.model_source.has_value() && !binding.support_source && !binding.adhesion_source && model_role(deposition.role);
        const bool support = binding.support_source.has_value() && !binding.model_source && !binding.adhesion_source && support_role(deposition.role);
        const bool adhesion = binding.adhesion_source.has_value() && !binding.model_source && !binding.support_source && deposition.role == RegionRole::Adhesion;
        if ((!model && !support && !adhesion) || binding.tower_source || binding.speed_mm_s != -1.)
            return failure(PlanErrorCode::InvalidReference, "Native model/support/adhesion entity requires one matching immutable source and native role speed.", id);
        std::vector<const ExtrusionPath *> paths;
        if (!collect_native_execution_paths(*binding.entity, paths))
            return failure(PlanErrorCode::UnsupportedMode, "Native binding must preserve a planar Path, Loop or MultiPath leaf.", id);
        bool extrudes = false;
        for (const auto *path : paths) {
            if (auto error = check_real_path(*path, deposition, id, true)) return error;
            extrudes |= !path->is_force_no_extrusion();
        }
        if (!extrudes)
            return failure(PlanErrorCode::MissingPath, "A native entity contains no real extrusion.", id);
        if (dynamic_cast<const ExtrusionLoop *>(binding.entity.get()) ||
            dynamic_cast<const ExtrusionMultiPath *>(binding.entity.get())) {
            for (size_t i = 1; i < paths.size(); ++i)
                if (paths[i - 1]->polyline.last_point() != paths[i]->polyline.first_point())
                    return failure(PlanErrorCode::InvalidReference, "Native loop/multipath continuity was lost.", id);
            if (binding.entity->is_loop() && paths.back()->polyline.last_point() != paths.front()->polyline.first_point())
                return failure(PlanErrorCode::InvalidReference, "Native loop is not closed.", id);
        }
        return std::nullopt;
    }
    if (binding.model_source || binding.support_source || binding.adhesion_source ||
        (binding.tower_source && deposition.role != RegionRole::Tower) ||
        !std::isfinite(binding.speed_mm_s) || binding.speed_mm_s <= 0.)
        return failure(PlanErrorCode::InvalidReference, "Fixture/tower path has an invalid source or explicit speed.", id);
    return check_real_path(binding.path, deposition, id, false);
}

const ExtrusionPath *first_wall_path(const ExtrusionEntity &entity)
{
    if (const auto *path = dynamic_cast<const ExtrusionPath *>(&entity))
        return (path->role() == erPerimeter || path->role() == erExternalPerimeter) &&
               dynamic_cast<const ExtrusionPathSloped *>(path) == nullptr &&
               !path->has_path3() && path->polyline.fitting_result.empty() ? path : nullptr;
    if (const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(&entity)) {
        for (const ExtrusionEntity *child : collection->entities)
            if (const ExtrusionPath *path = first_wall_path(*child))
                return path;
    } else if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(&entity)) {
        for (const ExtrusionPath &path : loop->paths)
            if (const ExtrusionPath *candidate = first_wall_path(path))
                return candidate;
    } else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath *>(&entity)) {
        for (const ExtrusionPath &path : multi->paths)
            if (const ExtrusionPath *candidate = first_wall_path(path))
                return candidate;
    }
    return nullptr;
}

struct SourceWall {
    const ExtrusionPath *path = nullptr;
    size_t region = invalid_index;
};

SourceWall find_wall(const Layer &layer, unsigned filament)
{
    for (size_t i = 0; i < layer.region_count(); ++i) {
        const LayerRegion &region = *layer.get_region(int(i));
        if (region.region().config().wall_filament.value != int(filament + 1))
            continue;
        if (const ExtrusionPath *path = first_wall_path(region.perimeters))
            return {path, i};
    }
    return {};
}


using ModelEntityKey = std::tuple<size_t, size_t, ModelPathKind, PlanId, size_t>;
struct ModelEntitySource {
    const ExtrusionEntity *entity = nullptr;
    size_t region = invalid_index;
    LayerBand band;
    NozzleAssignment nozzle;
    RegionRole role = RegionRole::Wall;
    ModelHeightPolicy height_policy = ModelHeightPolicy::Normal;
    std::optional<size_t> recovery_index;
    DepositionCrossSection cross_section = DepositionCrossSection::Ordinary;
    double actual_height = 0.;
    bool bed_contact = false;
};
using ModelEntityCatalog = std::map<ModelEntityKey, ModelEntitySource>;
ModelEntityKey model_key(const ExecutionLayerRef &layer, const ModelPathRef &reference)
{
    return {layer.object_id, layer.instance_index, reference.kind, reference.patch_id, reference.leaf_index};
}

ValidationResult validate_model_plan_geometry(const PrintObject &source, const ModelWallPlan &model,
                                              const std::function<void()> &cancel)
{
    const auto start = std::chrono::steady_clock::now();
    if (auto error = ModelPlanning::validate_model_geometry(model, true, cancel)) return error;
    const auto walls_done = std::chrono::steady_clock::now();
    if (auto error = ModelPlanning::validate_model_fill_plan(model, cancel, &source)) return error;
    const auto fill_done = std::chrono::steady_clock::now();
    BOOST_LOG_TRIVIAL(info) << "[K3 model geometry validation] object=" << source.id().id
        << " wall_ms=" << std::chrono::duration<double, std::milli>(walls_done - start).count()
        << " fill_ms=" << std::chrono::duration<double, std::milli>(fill_done - walls_done).count();
    return std::nullopt;
}

ValidationResult model_catalog(const Print &print, PlanStamp geometry_stamp,
                               const ExecutionObjectBinding &input, ModelEntityCatalog &catalog, bool check_model_domains)
{
    if (!input.model_plan)
        return failure(PlanErrorCode::MissingPath, "A planned object has no immutable model geometry.");
    const auto cancel = [&print]() { if (print.canceled()) throw CanceledException(); };
    const ModelWallPlan &model = *input.model_plan;
    const PrintObject *source = print.get_object(ObjectID(input.source_object_id));
    if (!source) return failure(PlanErrorCode::StalePlan, "A planned model object was removed.");
    const PrintObject &live = *source;
    if (auto error = validate_plan_stamp(model.stamp, geometry_stamp)) return error;
    if (auto error = validate_model_wall_plan_source(live, model)) return error;
    if (check_model_domains && !input.has_validated_model_geometry()) {
        if (auto error = validate_model_plan_geometry(live, model, cancel)) return error;
    }
    if (!input.export_object || input.export_object.get() == &live)
        return failure(PlanErrorCode::InvalidReference, "Real model export requires its separate final-geometry view.");
    const PrintObject &shadow = *input.export_object;
    if (shadow.print() != &print || !shadow.shared_regions() ||
        !shadow.config().diff(live.config()).empty() || shadow.center_offset() != live.center_offset() ||
        !shadow.trafo().matrix().isApprox(live.trafo().matrix(), 0.) ||
        shadow.num_printing_regions() != model.regions.size() || shadow.instances().size() != live.instances().size() ||
        shadow.layers().size() != model.grid.print_z.size())
        return failure(PlanErrorCode::StalePlan, "Derived export view differs from the live source configuration or pose.");
    for (size_t i = 0; i < live.instances().size(); ++i)
        if (shadow.instances()[i].shift != live.instances()[i].shift ||
            !shadow.instances()[i].model_instance || !live.instances()[i].model_instance ||
            shadow.instances()[i].model_instance->id() != live.instances()[i].model_instance->id())
            return failure(PlanErrorCode::StalePlan, "Derived export instances differ from their live placements.");
    if (model.walls.size() != model.wall_patches().size() || model.fills.size() != model.fill_patches.size())
        return failure(PlanErrorCode::MissingPath, "Final model does not contain every native wall/fill output.");

    using ShadowKey = std::tuple<size_t, size_t, ModelPathKind>;
    std::map<ShadowKey, std::vector<const ExtrusionEntity *>> shadow_expected;
    auto append_output = [&](const ExtrusionEntity &output, ModelPathKind kind, PlanId patch_id,
                             const ModelEntitySource &source) {
        std::vector<const ExtrusionEntity *> leaves;
        collect_execution_entities(output, leaves);
        auto &derived = shadow_expected[{source.band.top_layer, source.region, kind}];
        for (size_t i = 0; i < leaves.size(); ++i) {
            cancel();
            ModelEntitySource copy = source;
            copy.entity = leaves[i];
            for (size_t instance = 0; instance < input.instances.size(); ++instance)
                catalog.emplace(ModelEntityKey {input.source_object_id, instance, kind, patch_id, i}, copy);
            derived.push_back(leaves[i]);
        }
    };
    std::unordered_set<PlanId> wall_ids;
    for (const auto &patch : model.wall_patches()) wall_ids.insert(patch.id);
    for (size_t i = 0; i < model.walls.size(); ++i) {
        cancel();
        const auto &patch = model.wall_patches()[i];
        const auto &output = model.walls[i];
        if (output.patch_id != patch.id || !wall_ids.count(output.wall_carrier_patch_id) ||
            (output.wall_carrier_patch_id != patch.id && (!output.perimeters.empty() || !output.thin_fills.empty())))
            return failure(PlanErrorCode::InvalidReference, "Shared wall output has an invalid or duplicate carrier.", patch.id);
        ModelEntitySource source;
        source.region = patch.region;
        source.band = patch.band;
        source.nozzle = model.regions[patch.region].nozzle;
        source.height_policy = patch.height_policy;
        source.recovery_index = patch.recovery_index;
        source.actual_height = patch.band.span.height;
        source.bed_contact = patch.bed_contact;
        append_output(output.perimeters, ModelPathKind::WallPerimeter, patch.id, source);
        append_output(output.thin_fills, ModelPathKind::WallThinFill, patch.id, source);
    }
    std::unordered_map<PlanId, size_t> fill_indices;
    for (size_t i = 0; i < model.fill_patches.size(); ++i)
        fill_indices.emplace(model.fill_patches[i].id, i);
    for (size_t i = 0; i < model.fills.size(); ++i) {
        cancel();
        const auto &patch = model.fill_patches[i];
        const auto &output = model.fills[i];
        const auto carrier = fill_indices.find(output.fill_carrier_patch_id);
        if (output.patch_id != patch.id || carrier == fill_indices.end())
            return failure(PlanErrorCode::InvalidReference, "Native fill output has no final group carrier.", patch.id);
        const auto &source_patch = model.fill_patches[carrier->second];
        const auto &source_output = model.fills[carrier->second];
        if (source_output.fill_carrier_patch_id != source_patch.id || source_patch.region != patch.region ||
            source_patch.fill_band_id != patch.fill_band_id || source_patch.band.bottom_layer != patch.band.bottom_layer ||
            source_patch.band.top_layer != patch.band.top_layer ||
            !close(source_patch.band.span.bottom_z, patch.band.span.bottom_z) ||
            !close(source_patch.band.span.top_z, patch.band.span.top_z) ||
            !close(source_patch.band.span.height, patch.band.span.height) || source_patch.bed_contact != patch.bed_contact ||
            source_patch.nozzle.filament_id != patch.nozzle.filament_id ||
            source_patch.nozzle.physical_nozzle_id != patch.nozzle.physical_nozzle_id ||
            !close(source_patch.nozzle.diameter, patch.nozzle.diameter) ||
            source_patch.surface.surface_type != patch.surface.surface_type ||
            !close(source_patch.surface.bridge_angle, patch.surface.bridge_angle) ||
            source_patch.allow_round_bridge != patch.allow_round_bridge ||
            source_patch.height_policy != patch.height_policy || source_patch.recovery_index != patch.recovery_index ||
            source_output.cross_section != output.cross_section || !close(source_output.actual_height, output.actual_height) ||
            (source_patch.id != patch.id && !output.fills.empty()))
            return failure(PlanErrorCode::InvalidReference, "Native fill group mixes incompatible sources or emits duplicate paths.", patch.id);
        // Native sparse patterns may legitimately miss a small island. The
        // generator checks printable solid islands as a group before publication.
        // Empty group members do not create synthetic extrusion evidence.
        if (source_patch.id != patch.id || output.fills.empty()) continue;
        ModelEntitySource source;
        source.region = patch.region;
        source.band = patch.band;
        source.nozzle = patch.nozzle;
        source.role = patch.surface.is_bridge() ? RegionRole::Bridge :
            patch.surface.is_solid() ? RegionRole::SolidInfill : RegionRole::SparseInfill;
        source.height_policy = patch.height_policy;
        source.recovery_index = patch.recovery_index;
        source.cross_section = output.cross_section;
        source.actual_height = output.actual_height;
        source.bed_contact = patch.bed_contact;
        if (source.cross_section == DepositionCrossSection::RoundBridge && !patch.allow_round_bridge)
            return failure(PlanErrorCode::InvalidHeight, "Rounded bridge has no final geometry clearance decision.", patch.id);
        append_output(output.fills, ModelPathKind::Fill, patch.id, source);
    }
    const auto &settled = ModelPlanning::settled_model_geometry(model);
    for (size_t i = 0; i < shadow.layers().size(); ++i) {
        cancel();
        const Layer &layer = *shadow.layers()[i];
        const double bottom = i == 0 ? model.grid.bottom_z : model.grid.print_z[i - 1];
        if (layer.object() != &shadow || layer.region_count() != model.regions.size() ||
            layer.id() != live.layers()[i]->id() || !close(layer.print_z, model.grid.print_z[i]) ||
            !close(layer.slice_z, model.slice_z[i]) || !close(layer.height, layer.print_z - bottom) ||
            layer.lower_layer != (i == 0 ? nullptr : shadow.layers()[i - 1]) ||
            layer.upper_layer != (i + 1 == shadow.layers().size() ? nullptr : shadow.layers()[i + 1]))
            return failure(PlanErrorCode::StalePlan, "Derived export layers do not preserve the final source-grid view.");
        Polygons layer_polygons;
        for (size_t r = 0; r < model.regions.size(); ++r) {
            cancel();
            const LayerRegion &region = *layer.get_region(int(r));
            const Surfaces &slices = region.slices.surfaces;
            const ExPolygons &expected = settled[r][i];
            if (!region.region().config().diff(model.regions[r].config).empty() || region.raw_slices != expected ||
                !std::equal(slices.begin(), slices.end(), expected.begin(), expected.end(),
                    [](const Surface &s, const ExPolygon &island) { return s.surface_type == stInternal && s.expolygon == island; }))
                return failure(PlanErrorCode::StalePlan, "Derived export slices differ from final effective ownership.");
            const ModelFineSurfaces &fill = model.fine_surfaces[r][i];
            if (!same_export_fill_surfaces(region.fill_surfaces, fill.surfaces) || region.fill_no_overlap_expolygons != fill.no_overlap)
                return failure(PlanErrorCode::StalePlan, "Derived export fill surfaces differ from the classified model region.");
            polygons_append(layer_polygons, expected);
            for (ModelPathKind kind : {ModelPathKind::WallPerimeter, ModelPathKind::WallThinFill, ModelPathKind::Fill}) {
                const ExtrusionEntityCollection &collection = kind == ModelPathKind::WallPerimeter ? region.perimeters :
                    kind == ModelPathKind::WallThinFill ? region.thin_fills : region.fills;
                std::vector<const ExtrusionEntity *> actual;
                collect_execution_entities(collection, actual);
                const auto &original = shadow_expected[{i, r, kind}];
                if (actual.size() != original.size())
                    return failure(PlanErrorCode::MissingPath, "Derived export layer has missing or extra native entities.");
                for (size_t j = 0; j < actual.size(); ++j)
                    if (!same_native_entity(*actual[j], *original[j]))
                        return failure(PlanErrorCode::StalePlan, "Derived export path data differs from its immutable model output.");
            }
        }
        const ExPolygons expected = model.regions.size() == 1 ? settled.front()[i] :
            Layer::merge_region_slices(layer_polygons);
        if (!same_export_islands(layer.lslices, expected))
            return failure(PlanErrorCode::StalePlan, "Derived export islands do not match the final effective model.");
    }
    return std::nullopt;
}

using SupportEntityKey = std::tuple<size_t, size_t, PlanId, size_t>;
struct SupportEntitySource {
    const SupportTask *task = nullptr;
    const ExtrusionEntity *entity = nullptr;
    size_t layer_index = invalid_index;
};
using SupportEntityCatalog = std::map<SupportEntityKey, SupportEntitySource>;

ValidationResult support_catalog(const Print &print, PlanStamp geometry_stamp,
                                  const ExecutionObjectBinding &input, SupportEntityCatalog &catalog)
{
    if (!input.support_plan) {
        if (input.model_plan && print.get_object(ObjectID(input.source_object_id))->has_support_material())
            return failure(PlanErrorCode::MissingPath, "Enabled ordinary support has no resolved immutable plan.");
        return std::nullopt;
    }
    if (!input.model_plan || !input.export_object)
        return failure(PlanErrorCode::InvalidReference, "Support plan requires its final model and separate export geometry.");
    const auto cancel = [&print]() { if (print.canceled()) throw CanceledException(); };
    const PrintObject &live = *print.get_object(ObjectID(input.source_object_id));
    if (auto error = validate_support_merge_plan(live, *input.model_plan, *input.support_plan, cancel))
        return error;
    if (auto error = ModelPlanning::validate_model_support_contacts(*input.model_plan, *input.support_plan, cancel))
        return error;
    if (auto error = validate_plan_stamp(input.support_plan->stamp, geometry_stamp)) return error;
    const auto &layers = input.export_object->support_layers();
    std::vector<std::vector<const ExtrusionEntity *>> expected(layers.size());
    std::vector<ExPolygons> expected_areas(layers.size());
    std::vector<std::vector<PlanId>> expected_task_ids(layers.size());
    std::vector<double> expected_heights(layers.size(), std::numeric_limits<double>::max());
    // Reproduce the workspace's stable order, including same-Z native paths.
    std::vector<size_t> order(input.support_plan->tasks.size());
    std::iota(order.begin(), order.end(), size_t(0));
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        return input.support_plan->tasks[a].span.top_z < input.support_plan->tasks[b].span.top_z;
    });
    for (size_t task_index : order) {
        cancel();
        const SupportTask &task = input.support_plan->tasks[task_index];
        const auto layer = std::lower_bound(layers.begin(), layers.end(), task.span.top_z - EPSILON,
            [](const SupportLayer *item, double z) { return item->print_z < z; });
        if (layer == layers.end() || !close((*layer)->print_z, task.span.top_z))
            return failure(PlanErrorCode::InvalidReference, "Support task has no derived support layer at its own Z.", task.id);
        const size_t index = size_t(layer - layers.begin());
        append(expected_areas[index], task.area);
        expected_task_ids[index].push_back(task.id);
        expected_heights[index] = std::min(expected_heights[index], task.span.height);
        std::vector<const ExtrusionEntity *> leaves;
        collect_execution_entities(task.paths, leaves);
        for (size_t leaf = 0; leaf < leaves.size(); ++leaf) {
            for (size_t instance = 0; instance < input.instances.size(); ++instance)
                if (!catalog.emplace(SupportEntityKey{input.source_object_id, instance, task.id, leaf},
                    SupportEntitySource{&task, leaves[leaf], index}).second)
                    return failure(PlanErrorCode::DuplicateId, "Support native source is duplicated.", task.id);
            expected[index].push_back(leaves[leaf]);
        }
    }
    for (size_t i = 0; i < layers.size(); ++i) {
        cancel();
        const SupportLayer &layer = *layers[i];
        if (layer.object() != input.export_object.get() || layer.id() != i ||
            layer.region_count() != 0 || layer.support_type != stInnerNormal ||
            !close(layer.height, expected_heights[i]) ||
            layer.lower_layer != (i == 0 ? nullptr : layers[i - 1]) ||
            layer.upper_layer != (i + 1 == layers.size() ? nullptr : layers[i + 1]) ||
            (i > 0 && layer.print_z <= layers[i - 1]->print_z + EPSILON))
            return failure(PlanErrorCode::StalePlan, "Derived support layers differ from the resolved support task schedule.");
        const ExPolygons islands = union_ex(expected_areas[i]);
        // This is a deterministic derived copy, not an independently computed
        // coverage region. Compare coordinates directly: clipping even equal
        // integer polygons against themselves can create rounding fragments.
        // Keep real coordinate changes as errors; do not use an area tolerance.
        if (layer.support_islands != islands || layer.lslices != layer.support_islands) {
            std::ostringstream details;
            details << std::setprecision(17) << "object=" << input.support_plan->object_id
                    << " layer=" << i << " print_z=" << layer.print_z << " tasks=";
            for (PlanId id : expected_task_ids[i]) details << id << ',';
            details << " islands_match=" << (layer.support_islands == islands)
                    << " view_matches_islands=" << (layer.lslices == layer.support_islands)
                    << " expected_islands=" << islands.size()
                    << " actual_islands=" << layer.support_islands.size()
                    << " view_islands=" << layer.lslices.size()
                    << " missing_mm2=" << Slic3r::area(diff_ex(islands, layer.support_islands)) * SCALING_FACTOR * SCALING_FACTOR
                    << " extra_mm2=" << Slic3r::area(diff_ex(layer.support_islands, islands)) * SCALING_FACTOR * SCALING_FACTOR;
            BOOST_LOG_TRIVIAL(error) << "[K3 support export geometry mismatch] " << details.str();
            return failure(PlanErrorCode::StalePlan,
                "Derived support islands differ from the resolved task areas. " + details.str());
        }
        std::vector<const ExtrusionEntity *> actual;
        collect_execution_entities(layer.support_fills, actual);
        if (actual.size() != expected[i].size())
            return failure(PlanErrorCode::MissingPath, "Derived support layer has missing or extra native paths.");
        for (size_t j = 0; j < actual.size(); ++j)
            if (!same_native_entity(*actual[j], *expected[i][j]))
                return failure(PlanErrorCode::StalePlan, "Derived support path differs from its immutable output.");
    }
    BOOST_LOG_TRIVIAL(warning) << "[K3 support export validation] object=" << input.support_plan->object_id
        << " layers=" << layers.size() << " tasks=" << input.support_plan->tasks.size()
        << " paths=" << catalog.size() << " geometry=exact_copy_checked native_paths=unchanged";
    return std::nullopt;
}

ValidationResult check_support_binding(const ExecutionEvent &event, const ExecutionPathBinding &binding,
                                        const SupportEntitySource &source)
{
    const SupportTask &task = *source.task;
    const ExecutionDeposition &deposition = *event.deposition;
    if (!binding.entity || binding.model_source || !binding.support_source ||
        binding.support_source->task_id != task.id || !same_native_entity(*binding.entity, *source.entity) ||
        !event.layer || event.layer->kind != ExecutionLayerKind::Support ||
        event.layer->layer_index != source.layer_index || deposition.region ||
        deposition.role != task.role || deposition.cross_section != task.cross_section ||
        deposition.bed_contact != task.bed_contact || deposition.height_policy != ModelHeightPolicy::Normal ||
        deposition.height_recovery || !close(deposition.span.bottom_z, task.span.bottom_z) ||
        !close(deposition.span.top_z, task.span.top_z) || !close(deposition.span.height, task.span.height) ||
        !close(deposition.actual_height, task.actual_height) ||
        deposition.nozzle.filament_id != task.nozzle.filament_id ||
        deposition.nozzle.physical_nozzle_id != task.nozzle.physical_nozzle_id ||
        !close(deposition.nozzle.diameter, task.nozzle.diameter))
        return failure(PlanErrorCode::StalePlan, "Support event/entity differs from its resolved native task.", event.id);
    return std::nullopt;
}

using AdhesionEntityKey = std::pair<PlanId, size_t>;
struct AdhesionEntitySource {
    const AdhesionTask *task = nullptr;
    const ExtrusionEntity *entity = nullptr;
    size_t task_index = invalid_index;
};
using AdhesionEntityCatalog = std::map<AdhesionEntityKey, AdhesionEntitySource>;

ValidationResult adhesion_catalog(const Print &print, const PreparedExecutionInput &input,
                                  AdhesionEntityCatalog &catalog)
{
    if (!input.has_model_plan()) {
        if (input.adhesion_plan)
            return failure(PlanErrorCode::InvalidReference, "The manual fixture cannot own an adhesion plan.");
        return std::nullopt;
    }
    if (!input.adhesion_plan)
        return failure(PlanErrorCode::MissingPath, "Model execution requires its resolved adhesion plan, including an empty one when disabled.");
    const auto cancel = [&print]() { if (print.canceled()) throw CanceledException(); };
    std::vector<AdhesionObjectSource> sources;
    for (const auto &object : input.objects) {
        const auto *live = print.get_object(ObjectID(object.source_object_id));
        if (!live || !object.model_plan || !object.support_plan)
            return failure(PlanErrorCode::StalePlan, "Plate adhesion lost its current model/support source.");
        sources.push_back({live, object.model_plan.get(), object.support_plan.get()});
    }
    if (auto issue = validate_plate_adhesion_plan(sources, *input.adhesion_plan, cancel)) return issue;
    if (auto issue = validate_plan_stamp(input.adhesion_plan->stamp, input.geometry_stamp())) return issue;
    for (size_t index = 0; index < input.adhesion_plan->tasks.size(); ++index) {
        cancel();
        const AdhesionTask &task = input.adhesion_plan->tasks[index];
        std::vector<const ExtrusionEntity *> leaves;
        collect_execution_entities(task.paths, leaves);
        for (size_t leaf = 0; leaf < leaves.size(); ++leaf)
            if (!catalog.emplace(AdhesionEntityKey{task.id, leaf},
                AdhesionEntitySource{&task, leaves[leaf], index}).second)
                return failure(PlanErrorCode::DuplicateId, "Adhesion source is duplicated.", task.id);
    }
    return std::nullopt;
}

ValidationResult check_adhesion_binding(const PreparedExecutionInput &input, const ExecutionEvent &event,
                                        const ExecutionPathBinding &binding, const AdhesionEntitySource &source)
{
    const AdhesionTask &task = *source.task;
    const ExecutionDeposition &deposition = *event.deposition;
    if (!binding.entity || binding.model_source || binding.support_source || !binding.adhesion_source ||
        binding.adhesion_source->task_id != task.id || !same_native_entity(*binding.entity, *source.entity) ||
        !event.layer || event.layer->kind != ExecutionLayerKind::Adhesion ||
        event.layer->object_id != task.source_object_id || event.layer->instance_index != task.instance_index ||
        event.layer->layer_index != source.task_index ||
        deposition.region || deposition.role != RegionRole::Adhesion ||
        deposition.cross_section != DepositionCrossSection::Ordinary ||
        deposition.bed_contact != task.bed_contact || deposition.height_policy != ModelHeightPolicy::Normal ||
        deposition.height_recovery || !close(deposition.span.bottom_z, task.span.bottom_z) ||
        !close(deposition.span.top_z, task.span.top_z) || !close(deposition.span.height, task.span.height) ||
        !close(deposition.actual_height, task.actual_height) ||
        deposition.nozzle.filament_id != task.nozzle.filament_id ||
        deposition.nozzle.physical_nozzle_id != task.nozzle.physical_nozzle_id ||
        !close(deposition.nozzle.diameter, task.nozzle.diameter))
        return failure(PlanErrorCode::StalePlan, "Adhesion event/entity differs from its resolved native task.", event.id);
    return std::nullopt;
}

ValidationResult check_model_binding(const PreparedExecutionInput &input, const ExecutionEvent &event,
                                     const ExecutionPathBinding &binding, const ModelEntitySource &source)
{
    const auto *object = event.layer ? input.find_object(event.layer->object_id) : nullptr;
    if (!object || !object->model_plan)
        return failure(PlanErrorCode::InvalidReference, "Model event has no matching object plan.", event.id);
    const auto &model = *object->model_plan;
    const auto &reference = *binding.model_source;
    const auto &deposition = *event.deposition;
    const RegionRef &region = model.regions[source.region].source;
    if (!binding.entity || !same_native_entity(*binding.entity, *source.entity) ||
        !event.layer || event.layer->layer_index != source.band.top_layer || !deposition.region ||
        deposition.region->object_id != region.object_id || deposition.region->region_id != region.region_id ||
        deposition.role != source.role || deposition.height_policy != source.height_policy ||
        deposition.cross_section != source.cross_section || deposition.bed_contact != source.bed_contact ||
        !close(deposition.span.bottom_z, source.band.span.bottom_z) || !close(deposition.span.top_z, source.band.span.top_z) ||
        !close(deposition.span.height, source.band.span.height) || !close(deposition.actual_height, source.actual_height) ||
        deposition.nozzle.filament_id != source.nozzle.filament_id ||
        deposition.nozzle.physical_nozzle_id != source.nozzle.physical_nozzle_id ||
        !close(deposition.nozzle.diameter, source.nozzle.diameter))
        return failure(PlanErrorCode::StalePlan, "Event/entity differs from the final native model source.", event.id);
    if (source.height_policy == ModelHeightPolicy::ResidualDiameter) {
        const bool fill = reference.kind == ModelPathKind::Fill;
        const auto &records = fill ? model.fill_recoveries : model.recoveries;
        if (!source.recovery_index || *source.recovery_index >= records.size() || !deposition.height_recovery)
            return failure(PlanErrorCode::InvalidReference, "Recovered model event lacks its real local recovery.", event.id);
        const auto &actual = *deposition.height_recovery;
        const auto &record = records[*source.recovery_index];
        if (actual.patch_id != reference.patch_id || actual.recovery_index != *source.recovery_index || actual.fill != fill ||
            !close(actual.source_span.bottom_z, record.source_band.span.bottom_z) ||
            !close(actual.source_span.top_z, record.source_band.span.top_z) ||
            !close(actual.source_span.height, record.source_band.span.height))
            return failure(PlanErrorCode::InvalidReference, "Event diameter exception does not reference its final model recovery.", event.id);
    }
    return std::nullopt;
}

} // namespace

ValidationResult validate_model_execution_mode(const Print &print)
{
    return controlled_mode(print, true);
}

bool collect_native_execution_paths(const ExtrusionEntity &entity, std::vector<const ExtrusionPath *> &paths)
{
    if (dynamic_cast<const ExtrusionPathSloped *>(&entity) || dynamic_cast<const ExtrusionLoopSloped *>(&entity))
        return false;
    if (const auto *path = dynamic_cast<const ExtrusionPath *>(&entity)) paths.push_back(path);
    else if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(&entity)) {
        for (const auto &path : loop->paths) paths.push_back(&path);
    } else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath *>(&entity)) {
        for (const auto &path : multi->paths) paths.push_back(&path);
    } else return false;
    return !paths.empty();
}

void collect_execution_entities(const ExtrusionEntity &entity, std::vector<const ExtrusionEntity *> &entities)
{
    if (const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(&entity)) {
        for (const auto *child : collection->entities) {
            if (!child) throw InvalidArgument("A native model collection contains a null entity.");
            collect_execution_entities(*child, entities);
        }
    } else entities.push_back(&entity);
}


double execution_geometric_volume(const ExtrusionEntity &entity)
{
    if (const auto *path = dynamic_cast<const ExtrusionPath *>(&entity))
        return path->is_force_no_extrusion() ? 0. : path->total_volume();
    double volume = 0.;
    if (const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(&entity)) {
        for (const auto *child : collection->entities) {
            if (!child) throw InvalidArgument("A native collection contains a null volume source.");
            volume += execution_geometric_volume(*child);
        }
    } else if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(&entity)) {
        for (const auto &path : loop->paths) volume += execution_geometric_volume(path);
    } else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath *>(&entity)) {
        for (const auto &path : multi->paths) volume += execution_geometric_volume(path);
    } else throw InvalidArgument("Unknown native extrusion entity for volume accounting.");
    return volume;
}

namespace {

using TopologyById = std::unordered_map<PlanId, const ExecutionTransaction *>;
using DeviceById = std::unordered_map<PlanId, const WipeTower::ExecutionTransaction *>;

ValidationResult index_execution_transactions(const PrintConfig &config, const PreparedExecutionInput &input,
    TopologyById &topology_by_id, DeviceById &device_by_id)
{
    for (const ExecutionTransaction &transaction : input.plan.transactions)
        topology_by_id.emplace(transaction.id, &transaction);
    for (const WipeTower::ExecutionTransaction &transaction : input.transactions) {
        if (!topology_by_id.count(transaction.id) || !device_by_id.emplace(transaction.id, &transaction).second)
            return failure(PlanErrorCode::InvalidTransaction, "Device transaction is duplicated or has no topology.", transaction.id);
        if (!std::isfinite(transaction.device_flush_volume) || transaction.device_flush_volume < 0. ||
            !std::isfinite(transaction.tower_flush_volume) || transaction.tower_flush_volume < 0. ||
            (input.has_model_plan() && (!transaction.finalized_budget ||
             !std::isfinite(transaction.required_flush_volume) || transaction.required_flush_volume < 0. ||
             !std::isfinite(transaction.tower_brim_volume) || transaction.tower_brim_volume < 0. ||
             !std::isfinite(transaction.tower_purge_volume) || transaction.tower_purge_volume < 0. ||
             !std::isfinite(transaction.tower_flush_credit) || transaction.tower_flush_credit < 0.)) ||
            !valid_xy(transaction.wipe_start) || !valid_xy(transaction.wipe_max) ||
            !valid_xy(transaction.tool_change_pos) || (!input.has_model_plan() && transaction.outer_wall_wipe_segments.empty()))
            return failure(PlanErrorCode::InvalidTransaction, "Device transaction has invalid purge/position data or an incomplete fixture wipe binding.", transaction.id);
        for (const auto &segment : transaction.outer_wall_wipe_segments)
            if (!valid_xy(segment.first.cast<double>()) || !valid_xy(segment.second.cast<double>()) ||
                (segment.second - segment.first).norm() <= (input.has_model_plan() ? 0. : EPSILON))
                return failure(PlanErrorCode::InvalidTransaction, "Device transaction has an invalid wipe-wall segment.", transaction.id);
        const FilamentChangeTopology &topology = topology_by_id.at(transaction.id)->topology;
        const size_t filament = size_t(topology.next_filament_id);
        if (filament >= config.filament_diameter.size())
            return failure(PlanErrorCode::InvalidTransaction, "Device transaction material has no real filament diameter.", transaction.id);
        // Match the float conversions used by set_extruder_new, including the
        // template normalizer's strict flush_length_n > 1 mm threshold.
        const double diameter = config.filament_diameter.values[filament];
        const float device_diameter = float(diameter);
        const float device_area = float((M_PI / 4.f) * device_diameter * device_diameter);
        const float device_length = float(transaction.device_flush_volume) / device_area;
        if (!std::isfinite(diameter) || diameter <= 0. || !std::isfinite(device_area) ||
            device_area <= 0.f || !std::isfinite(device_length))
            return failure(PlanErrorCode::InvalidTransaction, "Device flush cannot be represented by the filament-change template.", transaction.id);
        if (!topology.requires_initialization_flush && transaction.device_flush_volume > 0. && device_length <= 1.f)
            return failure(PlanErrorCode::InvalidTransaction, "Positive device flush must exceed one millimetre after float conversion; smaller segments are discarded by the template.", transaction.id);
        if (topology.requires_initialization_flush) {
            if (!std::isfinite(diameter) || diameter <= 0. ||
                !close(transaction.device_flush_volume, 270. * (M_PI / 4.) * diameter * diameter))
                return failure(PlanErrorCode::InvalidTransaction, "K3 initialization requires the fixed three 90 mm flush segments, expressed in cubic millimetres.", transaction.id);
        } else if (!topology.has_action(FilamentChangeActionType::SameNozzleSwitch) &&
                   !close(transaction.device_flush_volume, 0.)) {
            return failure(PlanErrorCode::InvalidTransaction, "Returning to an already resident material must not invent device flush volume.", transaction.id);
        }
    }
    if (device_by_id.size() != topology_by_id.size())
        return failure(PlanErrorCode::InvalidTransaction, "A topology has no device transaction binding.");
    return std::nullopt;
}

std::vector<size_t> execution_step_timestamps(const PrintObject &object)
{
    std::vector<size_t> timestamps;
    timestamps.reserve(posCount);
    for (int step = 0; step < posCount; ++step)
        timestamps.push_back(object.step_state_with_timestamp(static_cast<PrintObjectStep>(step)).timestamp);
    return timestamps;
}

struct BedContacts {
    ExecutionBedContact plate;
    std::vector<ExecutionBedContact> objects; // Same order as PreparedExecutionInput::objects.
};

BedContacts collect_bed_contacts(const PreparedExecutionInput &input)
{
    struct Footprint {
        Polygons polygons;
        std::set<unsigned> filaments;

        ExecutionBedContact contact() const
        {
            return {Geometry::convex_hull(polygons), std::vector<unsigned>(filaments.begin(), filaments.end())};
        }
    };

    Footprint plate;
    std::vector<Footprint> objects(input.objects.size());
    std::unordered_map<size_t, size_t> object_index;
    for (size_t i = 0; i < input.objects.size(); ++i)
        object_index.emplace(input.objects[i].source_object_id, i);

    for (const ExecutionEvent &event : input.plan.events) {
        if (!event.deposition || !event.deposition->bed_contact) continue;
        const auto &binding = input.paths.at(event.deposition->path.index);
        const ExtrusionEntity &entity = binding.entity ? *binding.entity : binding.path;
        std::vector<const ExtrusionPath *> paths;
        if (!collect_native_execution_paths(entity, paths)) throw InvalidArgument("Bed-contact source is not a native planar entity.");
        Polygons local;
        for (const ExtrusionPath *path : paths)
            if (!path->is_force_no_extrusion()) path->polygons_covered_by_width(local, 0.f);

        Footprint *target = &plate;
        Point shift;
        if (event.layer) {
            const auto it = object_index.find(event.layer->object_id);
            if (it != object_index.end()) {
                target = &objects[it->second];
                shift = input.objects[it->second].instances.at(event.layer->instance_index).shift;
            } else {
                shift = input.source_instance_shift;
            }
        } else {
            // Tower and fixture paths without a layer are already plate-local.
            shift = Point::new_scale(input.source_plate_origin.head<2>());
        }
        for (Polygon &polygon : local) polygon.translate(shift);
        polygons_append(target->polygons, std::move(local));
        target->filaments.insert(event.deposition->nozzle.filament_id);
    }

    BedContacts contacts;
    contacts.objects.reserve(objects.size());
    for (Footprint &object : objects) {
        contacts.objects.emplace_back(object.contact());
        // Keep the original vertices for the plate hull, including degenerate object footprints.
        polygons_append(plate.polygons, std::move(object.polygons));
        plate.filaments.insert(object.filaments.begin(), object.filaments.end());
    }
    contacts.plate = plate.contact();
    return contacts;
}

} // namespace

bool ModelGeometryCache::matches(const Print &print) const
{
    if (objects.empty() || objects.size() != print.objects().size() ||
        plate_index != print.get_plate_index() || custom_gcodes != print.model().get_curr_plate_custom_gcodes())
        return false;
    for (size_t i = 0; i < objects.size(); ++i) {
        const auto &source = *print.objects()[i];
        // Detached walls and fills read the raw slices. Support painting may
        // invalidate support alone; native path post-processing is independent.
        // With support disabled this step also runs the advisory overhang
        // check. Refreshing its warning on apply does not create support paths.
        if (source.has_support() && source.step_state_with_timestamp(posSupportMaterial).timestamp != objects[i].support_timestamp)
            return false;
        if (auto error = validate_model_wall_plan_source(source, *objects[i].model)) {
            BOOST_LOG_TRIVIAL(warning) << "[K3 model cache] object=" << source.id().id << " reason=" << error->message;
            return false;
        }
    }
    return true;
}

void update_execution_bed_contacts(PreparedExecutionInput &input)
{
    BedContacts contacts = collect_bed_contacts(input);
    input.bed_contact = std::move(contacts.plate);
    for (size_t i = 0; i < input.objects.size(); ++i)
        input.objects[i].bed_contact = std::move(contacts.objects[i]);
}

ValidationResult capture_execution_input_source(const Print &print, PreparedExecutionInput &input,
                                                const CheckedModelPlans &checked)
{
    for (auto &object : input.objects)
        object.m_validated_model_plan.reset();

    if (auto error = controlled_mode(print, input.has_model_plan())) return error;
    const auto cancel = [&print]() { if (print.canceled()) throw CanceledException(); };
    const int source_modified_count = print.get_modified_count();
    if (input.has_model_plan()) {
        if (input.objects.size() != print.objects().size())
            return failure(PlanErrorCode::StalePlan, "Execution must snapshot every live plate object.");
        std::set<size_t> ids;
        for (auto &object : input.objects) {
            cancel();
            const PrintObject *live = print.get_object(ObjectID(object.source_object_id));
            if (!live || !ids.insert(object.source_object_id).second || !object.model_plan || !object.support_plan)
                return failure(PlanErrorCode::StalePlan, "Execution has a missing or duplicate plate source.");
            if (auto error = validate_model_wall_plan_source(*live, *object.model_plan)) return error;
            if (auto error = validate_support_merge_plan(*live, *object.model_plan, *object.support_plan, cancel)) return error;
            if (auto error = ModelPlanning::validate_model_support_contacts(*object.model_plan, *object.support_plan, cancel)) return error;
            object.source_step_timestamps = execution_step_timestamps(*live);
            object.source_perimeters_timestamp = live->step_state_with_timestamp(posPerimeters).timestamp;
            object.instances.clear();
            for (const auto &instance : live->instances()) {
                if (!instance.model_instance)
                    return failure(PlanErrorCode::InvalidIdentity, "A printable instance has no source identity.");
                object.instances.push_back({instance.model_instance->id().id, instance.shift});
            }
            if (checked.m_plans.count(object.model_plan)) {
                if (auto error = validate_plan_stamp(object.model_plan->stamp, input.geometry_stamp())) return error;
                if (auto error = ModelPlanning::validate_settled_model_geometry(*object.model_plan)) return error;
                BOOST_LOG_TRIVIAL(info) << "[K3 model validation reuse] object=" << live->id().id
                    << " revision=" << object.model_plan->stamp.revision;
            } else if (auto error = validate_model_plan_geometry(*live, *object.model_plan, cancel)) {
                return error;
            }
        }
    } else {
        const PrintObject &object = *print.objects().front();
        const auto state = object.step_state_with_timestamp(posPerimeters);
        if (state.state != PrintStateBase::DONE || state.timestamp == 0)
            return failure(PlanErrorCode::StalePlan, "Source perimeters must be completed before binding fixture paths.");
        input.source_perimeters_timestamp = state.timestamp;
        input.source_object_id = object.id().id;
        input.source_instance_shift = object.instances().front().shift;
    }
    input.source_print_config = print_config_snapshot(print);
    input.source_tower_print_flow_ratio = print.default_region_config().print_flow_ratio.value;
    input.source_plate_index = print.get_plate_index();
    input.source_no_check = print.get_no_check_flag();
    input.source_plate_origin = print.get_plate_origin();
    input.source_custom_gcodes = print.model().get_curr_plate_custom_gcodes();
    input.source_modified_count = print.get_modified_count();
    if (input.has_model_plan()) {
        cancel();
        if (input.source_modified_count != source_modified_count)
            return failure(PlanErrorCode::StalePlan, "The plate changed while binding validated model geometry.");
        for (auto &object : input.objects)
            object.m_validated_model_plan = object.model_plan;
    }
    return std::nullopt;
}

ValidationResult validate_execution_tower_candidate(const Print &print, const PreparedExecutionInput &input)
{
    // freeze_output has already checked the tower structure, bed and purge
    // before each material run. Check its bindings here while another candidate can win.
    if (!input.tower_plan || !input.tower_input || input.context.extrusion_path_count != input.paths.size())
        return failure(PlanErrorCode::InvalidReference, "Tower candidate lacks a frozen plan or path store.");
    if (auto error = validate_execution_plan_structure(print.config(), input.context, input.plan)) return error;
    TopologyById topology_by_id;
    DeviceById device_by_id;
    if (auto error = index_execution_transactions(print.config(), input, topology_by_id, device_by_id)) return error;
    return tower_schedule(print, input);
}

ValidationResult validate_execution_source_revision(const Print &print, const PreparedExecutionInput &input)
{
    if (auto error = controlled_mode(print, input.has_model_plan())) return error;
    if (input.context.stamp.owner_id != print.id().id)
        return failure(PlanErrorCode::StalePlan, "Execution input belongs to another live Print owner.");
    if (input.has_model_plan()) {
        if (input.objects.size() != print.objects().size())
            return failure(PlanErrorCode::StalePlan, "Printable objects were added or removed after execution binding.");
        std::set<size_t> ids;
        for (const auto &object : input.objects) {
            if (print.canceled()) throw CanceledException();
            const PrintObject *live = print.get_object(ObjectID(object.source_object_id));
            if (!live || !ids.insert(object.source_object_id).second || !object.model_plan ||
                object.instances.size() != live->instances().size() ||
                object.source_perimeters_timestamp != live->step_state_with_timestamp(posPerimeters).timestamp)
                return failure(PlanErrorCode::StalePlan, "Object identity, native paths or instance count changed after execution binding.");
            if (object.source_step_timestamps != execution_step_timestamps(*live))
                return failure(PlanErrorCode::StalePlan, "An object slicing step changed after execution binding.");
            if (auto error = validate_model_wall_plan_source(*live, *object.model_plan)) return error;
            for (size_t i = 0; i < object.instances.size(); ++i)
                if (!live->instances()[i].model_instance ||
                    object.instances[i].model_instance_id != live->instances()[i].model_instance->id().id ||
                    object.instances[i].shift != live->instances()[i].shift)
                    return failure(PlanErrorCode::StalePlan, "Instance identity, order or placement changed after execution binding.");
        }
        if (print.config().z_direction_outwall_speed_continuous.value)
            return failure(PlanErrorCode::UnsupportedMode, "Model execution requires native continuity nodes before enabling vertical wall-speed smoothing.");
    } else {
        const PrintObject &source_object = *print.objects().front();
        const auto source_state = source_object.step_state_with_timestamp(posPerimeters);
        if (input.adhesion_plan || input.tower_input || input.tower_plan || source_state.state != PrintStateBase::DONE ||
            input.source_perimeters_timestamp == 0 || input.source_perimeters_timestamp != source_state.timestamp ||
            input.source_object_id != source_object.id().id ||
            input.source_instance_shift != source_object.instances().front().shift)
            return failure(PlanErrorCode::StalePlan, "Fixture source perimeters or placement changed after path binding.");
    }
    if (input.source_print_config != print_config_snapshot(print) ||
        input.source_tower_print_flow_ratio != print.default_region_config().print_flow_ratio.value ||
        input.source_plate_index != print.get_plate_index() || input.source_no_check != print.get_no_check_flag() ||
        !input.source_plate_origin.isApprox(print.get_plate_origin(), 0.) ||
        input.source_custom_gcodes != print.model().get_curr_plate_custom_gcodes() ||
        input.source_modified_count != print.get_modified_count())
        return failure(PlanErrorCode::StalePlan, "Final config, plate controls or geometry revision changed after path binding.");
    return std::nullopt;
}

namespace {

ValidationResult execution_bed_polygon(const PrintConfig &config, Polygon &bed)
{
    for (const Vec2d &point : config.printable_area.values) {
        if (!valid_xy(point))
            return failure(PlanErrorCode::InvalidReference, "Printable-area coordinates are invalid.");
        bed.points.push_back(Point::new_scale(point));
    }
    if (bed.points.size() < 3)
        return failure(PlanErrorCode::InvalidReference, "Controlled execution requires a real printable-area polygon.");
    return std::nullopt;
}

ValidationResult check_placed_source_path(const Print &print, const ExtrusionEntity &entity, const Point &shift,
    const Polygon &bed, const BoundingBox *rectangular_bed, PlanId event_id)
{
    std::vector<const ExtrusionPath *> paths;
    if (!collect_native_execution_paths(entity, paths))
        return failure(PlanErrorCode::InvalidReference, "Source entity has no native planar geometry.", event_id);
    Polygons footprint;
    for (const ExtrusionPath *path : paths) {
        if (print.canceled()) throw CanceledException();
        if (rectangular_bed) {
            // Square joins fit in one full bead width about the centerline, including coordinate rounding.
            const double margin = path->is_force_no_extrusion() ? 0. : std::ceil(scaled<double>(path->width)) + 2.;
            const auto box = path->polyline.bounding_box();
            if (double(box.min.x()) + shift.x() - margin > rectangular_bed->min.x() &&
                double(box.min.y()) + shift.y() - margin > rectangular_bed->min.y() &&
                double(box.max.x()) + shift.x() + margin < rectangular_bed->max.x() &&
                double(box.max.y()) + shift.y() + margin < rectangular_bed->max.y())
                continue;
        }
        if (path->is_force_no_extrusion()) {
            Polyline travel = path->polyline;
            travel.translate(shift);
            if (!diff_pl(travel, Polygons{bed}).empty())
                return failure(PlanErrorCode::InvalidReference, "Source connection travel leaves the printable area.", event_id);
        } else path->polygons_covered_by_width(footprint, 0.f);
    }
    for (Polygon &polygon : footprint) polygon.translate(shift);
    if (!footprint.empty() && !diff(footprint, Polygons{bed}).empty())
        return failure(PlanErrorCode::InvalidReference, "Source extrusion leaves the printable area.", event_id);
    return std::nullopt;
}

ValidationResult validate_source_bindings(const Print &print, const PreparedExecutionInput &input, bool check_model_domains)
{
    Polygon bed;
    if (auto error = execution_bed_polygon(print.config(), bed)) return error;
    const BoundingBox bounds = get_extents(bed);
    // A concave or nonrectangular bed must use its actual polygon even well inside its bounding box.
    const bool rectangular = bounds.defined && bed.points.size() == 4 &&
        ((bed.points[0].x() == bed.points[1].x() && bed.points[1].y() == bed.points[2].y() &&
          bed.points[2].x() == bed.points[3].x() && bed.points[3].y() == bed.points[0].y()) ||
         (bed.points[0].y() == bed.points[1].y() && bed.points[1].x() == bed.points[2].x() &&
          bed.points[2].y() == bed.points[3].y() && bed.points[3].x() == bed.points[0].x()));
    const BoundingBox *rectangular_bed = rectangular ? &bounds : nullptr;
    ModelEntityCatalog native_entities;
    for (const auto &object : input.objects)
        if (auto error = model_catalog(print, input.geometry_stamp(), object, native_entities, check_model_domains)) return error;
    std::set<ModelEntityKey> used_native_entities;
    std::map<PlanId, ModelEntityKey> native_events;
    SupportEntityCatalog support_entities;
    for (const auto &object : input.objects)
        if (auto error = support_catalog(print, input.geometry_stamp(), object, support_entities)) return error;
    std::set<SupportEntityKey> used_support_entities;
    AdhesionEntityCatalog adhesion_entities;
    if (auto error = adhesion_catalog(print, input, adhesion_entities)) return error;
    std::set<AdhesionEntityKey> used_adhesion_entities;

    for (const ExecutionEvent &event : input.plan.events) {
        if (print.canceled()) throw CanceledException();
        if (!event.deposition || event.deposition->role == RegionRole::Tower) continue;
        const auto &deposition = *event.deposition;
        if (deposition.path.index >= input.paths.size())
            return failure(PlanErrorCode::InvalidReference, "Source event has no bound path.", event.id);
        const auto &binding = input.paths[deposition.path.index];
        if (auto error = check_path(binding, deposition, event.id)) return error;
        const auto *object = event.layer ? input.find_object(event.layer->object_id) : nullptr;
        if (input.has_model_plan() && (!object || event.layer->instance_index >= object->instances.size()))
            return failure(PlanErrorCode::InvalidReference, "Source path has no placed instance.", event.id);
        const Layer *layer = event.layer ? bound_layer(print, input, *event.layer) : nullptr;
        if (model_role(deposition.role)) {
            if (!layer || !deposition.region || deposition.region->region_id >= layer->region_count())
                return failure(PlanErrorCode::InvalidReference, "Model event has no current layer region.", event.id);
            const PrintRegionConfig &region = layer->get_region(int(deposition.region->region_id))->region().config();
            if (deposition.height_policy == ModelHeightPolicy::CombinedSparse && !region.infill_combination.value)
                return failure(PlanErrorCode::InvalidHeight, "Combined sparse infill is disabled in its source region.", event.id);
            const int material = deposition.role == RegionRole::Wall ? region.wall_filament.value :
                deposition.role == RegionRole::SparseInfill ? region.sparse_infill_filament.value : region.solid_infill_filament.value;
            if (material <= 0 || material != int(deposition.nozzle.filament_id + 1))
                return failure(PlanErrorCode::InvalidMapping, "Model material differs from its real region/role assignment.", event.id);
            if (input.has_model_plan()) {
                if (!binding.model_source || !binding.entity)
                    return failure(PlanErrorCode::InvalidReference, "Real model event has no immutable native entity binding.", event.id);
                const auto key = model_key(*event.layer, *binding.model_source);
                const auto found = native_entities.find(key);
                if (found == native_entities.end() || !used_native_entities.insert(key).second)
                    return failure(PlanErrorCode::InvalidReference, "Model entity source is invalid or emitted more than once.", event.id);
                if (auto error = check_model_binding(input, event, binding, found->second)) return error;
                native_events.emplace(event.id, key);
            } else if (binding.entity || binding.model_source) {
                return failure(PlanErrorCode::InvalidReference, "A native model entity has no owning final model plan.", event.id);
            }
        } else if (support_role(deposition.role)) {
            if (!layer || !object || !object->support_plan || !binding.support_source || !binding.entity || binding.model_source)
                return failure(PlanErrorCode::InvalidReference, "Support event has no immutable resolved task.", event.id);
            const SupportEntityKey key{event.layer->object_id, event.layer->instance_index,
                binding.support_source->task_id, binding.support_source->leaf_index};
            const auto found = support_entities.find(key);
            if (found == support_entities.end() || !used_support_entities.insert(key).second)
                return failure(PlanErrorCode::InvalidReference, "Support source is invalid or emitted more than once.", event.id);
            if (auto error = check_support_binding(event, binding, found->second)) return error;
        } else if (deposition.role == RegionRole::Adhesion) {
            if (!input.adhesion_plan || !binding.adhesion_source || !binding.entity)
                return failure(PlanErrorCode::InvalidReference, "Adhesion event has no immutable resolved task.", event.id);
            const AdhesionEntityKey key{binding.adhesion_source->task_id, binding.adhesion_source->leaf_index};
            const auto found = adhesion_entities.find(key);
            if (found == adhesion_entities.end() || !used_adhesion_entities.insert(key).second)
                return failure(PlanErrorCode::InvalidReference, "Adhesion source is invalid or emitted more than once.", event.id);
            if (auto error = check_adhesion_binding(input, event, binding, found->second)) return error;
            Polygons footprint;
            binding.entity->polygons_covered_by_width(footprint, 0.f);
            const Point shift = object->instances[event.layer->instance_index].shift -
                                Point::new_scale(print.get_plate_origin().head<2>());
            for (Polygon &polygon : footprint) polygon.translate(shift);
            if (!diff(footprint, Polygons{bed}).empty())
                return failure(PlanErrorCode::InvalidReference, "Adhesion extrusion leaves the printable area.", event.id);
        } else if (binding.support_source || binding.adhesion_source) {
            return failure(PlanErrorCode::InvalidReference, "An unrelated event claims a support/adhesion source.", event.id);
        }
        if (object && (model_role(deposition.role) || support_role(deposition.role))) {
            const Point shift = object->instances[event.layer->instance_index].shift -
                                Point::new_scale(input.source_plate_origin.head<2>());
            if (auto error = check_placed_source_path(print, *binding.entity, shift, bed, rectangular_bed, event.id))
                return error;
        }
    }
    if (used_adhesion_entities.size() != adhesion_entities.size())
        return failure(PlanErrorCode::MissingPath, "Resolved skirt/brim paths are missing from execution.");
    if (used_support_entities.size() != support_entities.size())
        return failure(PlanErrorCode::MissingPath, "Resolved native support paths are missing from execution.");
    if (input.has_model_plan()) {
        if (used_native_entities.size() != native_entities.size())
            return failure(PlanErrorCode::MissingPath, "Final native model entities are missing from the execution plan.");
        using CoverageKey = std::tuple<size_t, size_t, bool, PlanId, size_t>;
        std::set<CoverageKey> expected, actual;
        for (const auto &entry : native_entities)
            for (size_t i = entry.second.band.bottom_layer; i < entry.second.band.top_layer; ++i)
                expected.emplace(std::get<0>(entry.first), std::get<1>(entry.first),
                    std::get<2>(entry.first) == ModelPathKind::Fill, std::get<3>(entry.first), i);
        for (const auto &coverage : input.plan.merged_grid_coverage) {
            const auto event = native_events.find(coverage.extrusion_event_id);
            if (event == native_events.end())
                return failure(PlanErrorCode::InvalidReference, "Merged-grid coverage has no real final-model carrier.", coverage.extrusion_event_id);
            const auto *owner = input.find_object(std::get<0>(event->second));
            if (!owner || !owner->model_plan || coverage.grid_layer >= owner->model_plan->grid.print_z.size())
                return failure(PlanErrorCode::InvalidReference, "Merged-grid coverage has no matching object grid.", coverage.extrusion_event_id);
            const auto &grid = owner->model_plan->grid;
            const CoverageKey key {std::get<0>(event->second), std::get<1>(event->second),
                std::get<2>(event->second) == ModelPathKind::Fill, std::get<3>(event->second), coverage.grid_layer};
            const double bottom = coverage.grid_layer == 0 ? grid.bottom_z : grid.print_z[coverage.grid_layer - 1];
            if (!expected.count(key) || !actual.insert(key).second ||
                !close(coverage.grid_span.bottom_z, bottom) ||
                !close(coverage.grid_span.top_z, grid.print_z[coverage.grid_layer]) ||
                !close(coverage.grid_span.height, grid.print_z[coverage.grid_layer] - bottom))
                return failure(PlanErrorCode::InvalidReference, "Merged-grid evidence is duplicated or differs from its actual source cell.", coverage.extrusion_event_id);
        }
        if (actual != expected)
            return failure(PlanErrorCode::MissingPath, "A swallowed final-model grid interval lacks its real extrusion carrier.");
    }
    return std::nullopt;
}

} // namespace

ValidationResult resolve_execution_pauses(const PreparedExecutionInput &input, std::vector<ResolvedPause> &pauses)
{
    pauses.clear();
    const auto &controls = input.source_custom_gcodes.gcodes;
    if (controls.empty()) return std::nullopt;

    std::vector<double> layers;
    for (const auto &event : input.plan.events) {
        if (!event.deposition || !event.layer || event.layer->kind == ExecutionLayerKind::Adhesion) continue;
        if (layers.empty() || event.print_z > layers.back() + EPSILON)
            layers.push_back(event.print_z);
    }
    if (layers.empty())
        return failure(PlanErrorCode::MissingPath, "No model or support layer is available for a pause.");

    for (size_t i = 0; i < controls.size(); ++i) {
        const auto &item = controls[i];
        if (item.type != CustomGCode::PausePrint || !std::isfinite(item.print_z))
            return failure(PlanErrorCode::UnsupportedMode, "Only ordinary pauses at finite heights are supported.");
        // Bambu Studio assigns the nearest layer, preferring the upper one
        // on a tie. An unreachable pause must not be clamped to the last layer.
        if (item.print_z > layers.back() + EPSILON) continue;
        auto it = std::upper_bound(layers.begin(), layers.end(), item.print_z);
        if (it == layers.end() || (it != layers.begin() && item.print_z - *(it - 1) < *it - item.print_z))
            --it;
        pauses.push_back({i, *it});
    }
    // Preserve every authored event, including controls mapped to the same layer.
    std::stable_sort(pauses.begin(), pauses.end(), [](const ResolvedPause &a, const ResolvedPause &b) {
        return a.print_z < b.print_z;
    });
    return std::nullopt;
}

ValidationResult validate_bound_execution_paths(const Print &print, const PreparedExecutionInput &input)
{
    return validate_source_bindings(print, input, false);
}

namespace {

ValidationResult validate_execution_schedule(const Print &print, const PreparedExecutionInput &input, bool sources_already_checked)
{
    if (auto error = validate_execution_source_revision(print, input)) return error;
    if (input.context.extrusion_path_count != input.paths.size())
        return failure(PlanErrorCode::InvalidReference, "Path store size differs from its current context.");
    if (auto error = validate_execution_plan_structure(print.config(), input.context, input.plan))
        return error;
    if (input.plan.events.empty())
        return failure(PlanErrorCode::MissingPath, "Execution input contains no events.");
    if (!sources_already_checked)
        if (auto error = validate_source_bindings(print, input, true)) return error;
    TowerEntityCatalog tower_entities;
    if (auto error = tower_catalog(print, input, tower_entities, sources_already_checked)) return error;
    if (auto error = tower_schedule(print, input)) return error;
    std::set<TowerEntityKey> used_tower_entities;
    std::map<PlanId, PlanId> tower_demand_transactions;
    if (input.tower_input) {
        for (const auto &demand : input.tower_input->demands)
            tower_demand_transactions.emplace(demand.id, demand.transaction_id);
        for (const auto &demand : input.tower_input->auxiliary_demands)
            tower_demand_transactions.emplace(demand.id, demand.transaction_id);
    }

    const PrintConfig &config = print.config();
    Polygon bed;
    if (auto error = execution_bed_polygon(config, bed)) return error;
    const NozzleResolution initial = resolve_nozzle_assignment(config, input.initial_filament);
    if (const auto *error = std::get_if<PlanError>(&initial))
        return *error;
    const NozzleAssignment initial_nozzle = std::get<NozzleAssignment>(initial);
    if (input.initial_residents.size() != config.nozzle_diameter.size())
        return failure(PlanErrorCode::InvalidTransaction, "Initial residency requires one row per physical nozzle.");
    PhysicalNozzleStateRecorder recorder(input.initial_residents.size());
    for (size_t i = 0; i < input.initial_residents.size(); ++i) {
        const int filament = input.initial_residents[i];
        if (filament < -1 || (input.has_model_plan() && filament != -1))
            return failure(PlanErrorCode::InvalidTransaction, "Initial residency is invalid; model export must initialize every used nozzle from unknown state.");
        if (filament < 0)
            continue;
        const NozzleResolution resident = resolve_nozzle_assignment(config, unsigned(filament));
        if (const auto *error = std::get_if<PlanError>(&resident))
            return *error;
        if (std::get<NozzleAssignment>(resident).physical_nozzle_id != i || !recorder.seed(int(i), filament))
            return failure(PlanErrorCode::InvalidTransaction, "Initial resident material is mapped to another nozzle.");
    }

    TopologyById topology_by_id;
    DeviceById device_by_id;
    if (auto error = index_execution_transactions(config, input, topology_by_id, device_by_id)) return error;

    std::unordered_map<PlanId, const ExecutionMoveBinding *> moves;
    for (const ExecutionMoveBinding &move : input.moves)
        if (!valid_xy(move.target) || !moves.emplace(move.event_id, &move).second)
            return failure(PlanErrorCode::InvalidReference, "Travel binding is invalid or duplicated.", move.event_id);
    std::unordered_set<PlanId> used_moves, used_transactions;
    std::vector<ResolvedPause> pauses;
    if (input.has_model_plan())
        if (auto error = resolve_execution_pauses(input, pauses)) return error;
    size_t next_pause = 0;
    std::optional<double> last_deposition_z;
    std::vector<bool> used_paths(input.paths.size(), false);
    std::unordered_map<PlanId, double> tower_volume, tower_purge_volume, tower_brim_volume, tower_pre_source_purge, demand_purge_volume;
    std::unordered_map<PlanId, double> planned_pre_source_purge;
    std::unordered_set<PlanId> transactions_with_source;
    struct TowerSurface { double top_z; Polygons footprint; };
    std::vector<TowerSurface> tower_surfaces;
    std::map<PlanId, size_t> deposited_wall_path_counts;
    const TowerBand *last_completed_wall = nullptr;
    double previous_z = 0.;
    unsigned current_filament = input.initial_filament;
    int current_nozzle = int(initial_nozzle.physical_nozzle_id);
    std::optional<PlanId> current_transaction, started_transaction;
    size_t checked_starts = 0;
    PlanId startup_transaction_id = 0;
    bool has_wall = false;
    bool has_extrusion = false;
    double schedule_z = -1.;
    int schedule_phase = -1;
    const auto support_start = thin_support_start_z(input, print.full_print_config());

    for (const ExecutionEvent &event : input.plan.events) {
        if (print.canceled()) throw CanceledException();
        if (event.print_z < previous_z - EPSILON || event.print_z > config.printable_height.value + EPSILON)
            return failure(PlanErrorCode::InvalidEvent, "Execution event Z decreases or exceeds the printable height.", event.id);
        previous_z = event.print_z;
        const ExecutionObjectBinding *object = event.layer ? input.find_object(event.layer->object_id) : nullptr;
        if (input.has_model_plan() && event.layer &&
            (!object || event.layer->instance_index >= object->instances.size()))
            return failure(PlanErrorCode::InvalidReference, "Event refers to a missing object or instance.", event.id);
        const Layer *layer = event.layer ? bound_layer(print, input, *event.layer) : nullptr;
        if (event.layer && event.layer->kind != ExecutionLayerKind::Adhesion &&
            (!layer || !std::isfinite(layer->print_z) || std::abs(layer->print_z - event.print_z) > EPSILON))
            return failure(PlanErrorCode::InvalidReference, "Event does not bind a verified model/support layer at the same Z.", event.id);
        if (event.kind == ExecutionEventKind::Travel) {
            if (!moves.count(event.id))
                return failure(PlanErrorCode::InvalidReference, "Travel event has no XY binding.", event.id);
            if (!bed.contains(Point::new_scale(moves.at(event.id)->target)))
                return failure(PlanErrorCode::InvalidReference, "Controlled travel leaves the printable area.", event.id);
            used_moves.insert(event.id);
            continue;
        }
        if (event.kind == ExecutionEventKind::Pause) {
            if (input.has_model_plan()) {
                if (event.layer || !event.pause_index || next_pause >= pauses.size() ||
                    *event.pause_index != pauses[next_pause].source_index)
                    return failure(PlanErrorCode::InvalidEvent, "Pause has a missing, duplicate or out-of-order plate-control binding.", event.id);
                if (std::abs(event.print_z - pauses[next_pause++].print_z) > EPSILON)
                    return failure(PlanErrorCode::StalePlan, "Pause differs from its nearest printable layer.", event.id);
                if (last_deposition_z && *last_deposition_z >= event.print_z - EPSILON)
                    return failure(PlanErrorCode::InvalidEvent, "Pause must precede all deposition at its layer, including the prime tower.", event.id);
                continue;
            } else if (!layer || event.pause_index) {
                return failure(PlanErrorCode::InvalidEvent, "Fixture pause requires its source model layer.", event.id);
            }
            // Legacy fixtures explicitly pause after a completed model layer.
            bool completed_boundary = false;
            bool after_pause = false;
            for (const ExecutionEvent &other : input.plan.events) {
                if (other.id == event.id) { after_pause = true; continue; }
                if (!other.deposition) continue;
                const auto &deposition = *other.deposition;
                if (model_role(deposition.role)) {
                    completed_boundary |= !after_pause && std::abs(other.print_z - event.print_z) <= EPSILON;
                    const double bottom = deposition.cross_section == DepositionCrossSection::RoundBridge ?
                        std::min(deposition.span.bottom_z, deposition.span.top_z - deposition.actual_height) : deposition.span.bottom_z;
                    if (bottom < event.print_z - EPSILON && deposition.span.top_z > event.print_z + EPSILON)
                        return failure(PlanErrorCode::HardBoundaryCrossed, "A model deposition spans the requested pause height; move the pause to a completed whole-plate boundary.", event.id);
                }
                if (after_pause && std::abs(other.print_z - event.print_z) <= EPSILON)
                    return failure(PlanErrorCode::HardBoundaryCrossed, "The pause precedes unfinished same-Z plate deposition.", event.id);
            }
            if (!completed_boundary)
                return failure(PlanErrorCode::InvalidEvent, "Pause requires a completed model boundary at its exact authored Z.", event.id);
            continue;
        }

        const ExecutionDeposition &deposition = *event.deposition;
        last_deposition_z = event.print_z;
        if (!has_extrusion && !event.transaction_id)
            return failure(PlanErrorCode::InvalidTransaction, "First extrusion requires an explicit startup transaction.", event.id);
        const size_t path_index = deposition.path.index;
        if (used_paths[path_index])
            return failure(PlanErrorCode::DuplicateId, "A real path is bound to multiple extrusion events.", event.id);
        used_paths[path_index] = true;
        const ExecutionPathBinding &binding = input.paths[path_index];
        if (deposition.role == RegionRole::Tower)
            if (auto error = check_path(binding, deposition, event.id)) return error;
        const TowerEntitySource *tower_source = nullptr;
        if (deposition.role == RegionRole::Tower && input.has_model_plan()) {
            if (!binding.tower_source || binding.entity || event.layer || deposition.region)
                return failure(PlanErrorCode::InvalidReference, "Production tower path lacks its plate-local immutable band source.", event.id);
            const TowerEntityKey key{binding.tower_source->band_id, binding.tower_source->path_index};
            const auto found = tower_entities.find(key);
            if (found == tower_entities.end() || !used_tower_entities.insert(key).second)
                return failure(PlanErrorCode::InvalidReference, "Tower source path is absent or emitted more than once.", event.id);
            tower_source = &found->second;
            const auto &band = *tower_source->band;
            const ExtrusionPath &planned = tower_source->path->path;
            std::optional<ExtrusionPath> clipped;
            if (tower_source->path->kind == TowerPathKind::Purge && event.transaction_id &&
                started_transaction != event.transaction_id) {
                started_transaction = event.transaction_id;
                if (auto expected = execution_tower_start(config, band, binding, deposition)) {
                    const auto *actual = input.tower_start(event.id);
                    if (!actual || !(*actual == *expected))
                        return failure(PlanErrorCode::StalePlan, "Tower entry or ironing differs from the first purge line.", event.id);
                    clipped = planned;
                    clipped->polyline.points.front() = expected->entry;
                    ++checked_starts;
                }
            }
            if (!same_native_entity(binding.path, clipped ? *clipped : planned) ||
                !same_tower_nozzle(deposition.nozzle, tower_source->material->nozzle) ||
                deposition.span.bottom_z != band.span.bottom_z || deposition.span.top_z != band.span.top_z ||
                deposition.span.height != band.span.height || event.deposition_z() != band.span.top_z ||
                deposition.actual_height != double(tower_source->path->path.height) || deposition.height_recovery ||
                deposition.cross_section != DepositionCrossSection::Ordinary || deposition.height_policy != ModelHeightPolicy::Normal)
                return failure(PlanErrorCode::StalePlan, "Tower path, material, Flow or actual band thickness differs from its validated source.", event.id);
            if (band.demand_id) {
                const auto demand = tower_demand_transactions.find(band.demand_id);
                if (demand == tower_demand_transactions.end() || !event.transaction_id || *event.transaction_id != demand->second)
                    return failure(PlanErrorCode::InvalidTransaction, "Tower band purge demand is bound to another physical change transaction.", event.id);
            }
        } else if (binding.tower_source) {
            return failure(PlanErrorCode::InvalidReference, "Only a production tower event may claim a tower band source.", event.id);
        }
        has_wall |= model_role(deposition.role);

        if (input.has_model_plan() && deposition.role != RegionRole::Tower) {
            const int phase = execution_source_phase(input, event, support_start);
            if (event.print_z == schedule_z && phase < schedule_phase) {
                // Only independent support may pass a model to join a matching
                // support/model pair on one side of the move in automatic tower mode.
                if (phase != 2 || schedule_phase != 3 || !input.tower_input || !input.tower_input->enabled ||
                    input.object_path_conflict || print.get_no_check_flag() || config.machine_is_belt ||
                    !automatic_filament_order(print.full_print_config(), false) ||
                    !valid_deferred_support(input, size_t(&event - input.plan.events.data()),
                        [&print] { if (print.canceled()) throw CanceledException(); }))
                    return failure(PlanErrorCode::InvalidEvent, "The order of adhesion, support and model paths at this Z is invalid.", event.id);
            }
            schedule_z = event.print_z;
            schedule_phase = phase;
        }

        if (event.transaction_id && current_transaction != event.transaction_id) {
            const ExecutionTransaction &transaction = *topology_by_id.at(*event.transaction_id);
            if (input.has_model_plan()) {
                Vec2d return_point;
                if (tower_source) return_point = unscale(input.tower_entry(event));
                else {
                    if (!object || !event.layer || !binding.entity)
                        return failure(PlanErrorCode::InvalidReference, "Transaction lost its actual placed return path.", event.id);
                    const Point placed_point = binding.entity->first_point() + object->instances[event.layer->instance_index].shift;
                    return_point = unscale(placed_point) - input.source_plate_origin.head<2>();
                }
                const Vec2d nozzle_offset = config.extruder_offset.get_at(deposition.nozzle.physical_nozzle_id);
                return_point -= nozzle_offset;
                std::vector<std::pair<Vec2f, Vec2f>> expected_wall;
                if (last_completed_wall && last_completed_wall->span.top_z == event.deposition_z())
                    expected_wall = execution_tower_wall_segments(*last_completed_wall, nozzle_offset);
                Vec2d wipe_max = return_point;
                if (!expected_wall.empty()) wipe_max = expected_wall.front().first.cast<double>();
                const auto &device = *device_by_id.at(transaction.id);
                bool same_wall = device.outer_wall_wipe_segments.size() == expected_wall.size();
                for (size_t i = 0; same_wall && i < expected_wall.size(); ++i)
                    same_wall = device.outer_wall_wipe_segments[i].first.isApprox(expected_wall[i].first, 0.) &&
                        device.outer_wall_wipe_segments[i].second.isApprox(expected_wall[i].second, 0.);
                if (!device.tool_change_pos.isApprox(return_point, 0.) ||
                    !device.wipe_start.isApprox(return_point, 0.) || !device.wipe_max.isApprox(wipe_max, 0.) || !same_wall)
                    return failure(PlanErrorCode::InvalidTransaction, "Transaction return/wipe coordinates differ from its actual path or its completed same-Z tower wall.", event.id);
            }
            const auto expected = recorder.evaluate(transaction.topology.next_filament_id, current_nozzle,
                                                    transaction.topology.next_physical_nozzle_id);
            if (!expected || !same_topology(*expected, transaction.topology) ||
                (has_extrusion && transaction.topology.actions.empty()) ||
                !used_transactions.insert(transaction.id).second || !recorder.commit(transaction.topology))
                return failure(PlanErrorCode::InvalidTransaction, "Transaction does not match replay from the declared initial residency.", event.id);
            if (!has_extrusion) startup_transaction_id = transaction.id;
            current_transaction = transaction.id;
            current_filament = unsigned(transaction.topology.next_filament_id);
            current_nozzle = transaction.topology.next_physical_nozzle_id;
        }
        if (deposition.nozzle.filament_id != current_filament ||
            int(deposition.nozzle.physical_nozzle_id) != current_nozzle ||
            recorder.resident_filament(current_nozzle) != int(current_filament))
            return failure(PlanErrorCode::InvalidTransaction, "Extrusion changes material/nozzle or uses uninitialized residency without a transaction.", event.id);
        has_extrusion = true;

        if (deposition.role == RegionRole::Tower) {
            if (current_transaction && !event.transaction_id)
                return failure(PlanErrorCode::InvalidTransaction, "Tower segments after a transaction must explicitly bind its purge ledger.", event.id);
            const auto consumed = tower_consumed_volume(print, binding.path, deposition.nozzle.filament_id, event.id);
            if (const auto *error = std::get_if<PlanError>(&consumed))
                return *error;
            if (event.transaction_id) {
                double &volume = tower_volume[*event.transaction_id];
                volume += std::get<double>(consumed);
                if (!std::isfinite(volume))
                    return failure(PlanErrorCode::InvalidTransaction, "Accumulated tower material volume is not finite.", event.id);
            }
            if (tower_source) {
                // Step 10 checks support from lower bands, bed boundaries and exclusions.
                // Final placed obstacles are checked at export.
                if (tower_source->path->kind == TowerPathKind::Brim) {
                    if (!event.transaction_id || !deposition.bed_contact)
                        return failure(PlanErrorCode::InvalidTransaction, "Tower brim must belong to a bed-facing visit.", event.id);
                    tower_brim_volume[*event.transaction_id] += std::get<double>(consumed);
                }
                if (tower_source->path->kind == TowerPathKind::Purge) {
                    if (!event.transaction_id || !tower_source->band->demand_id)
                        return failure(PlanErrorCode::InvalidTransaction, "Creditable tower purge has no explicit demand and transaction.", event.id);
                    const double volume = std::get<double>(consumed);
                    tower_purge_volume[*event.transaction_id] += volume;
                    // Reservations describe the full plan. Only the validated, clipped
                    // output counts towards material consumption and device credit.
                    const double planned = tower_source->path->path.total_volume() * tower_source->material->extrusion_multiplier;
                    demand_purge_volume[tower_source->band->demand_id] += planned;
                    if (!transactions_with_source.count(*event.transaction_id)) {
                        planned_pre_source_purge[*event.transaction_id] += planned;
                        tower_pre_source_purge[*event.transaction_id] += volume;
                    }
                }
                // Publish a wiping surface only after every distinct path of
                // the real closed wall has appeared earlier in this replay.
                // A reservation, unfinished wall or a wall at another Z cannot
                // supply the next transaction's wiping segment list.
                if (tower_source->band->kind == TowerBandKind::OuterWall &&
                    ++deposited_wall_path_counts[tower_source->band->id] == tower_source->band->paths.size())
                    last_completed_wall = tower_source->band;
            } else {
                const Polygons footprint = binding.path.polygons_covered_by_width();
                if (!diff(footprint, Polygons {bed}).empty())
                    return failure(PlanErrorCode::InvalidReference, "Tower extrusion leaves the printable area.", event.id);
                if (deposition.span.bottom_z > EPSILON) {
                    Polygons support;
                    for (const TowerSurface &surface : tower_surfaces)
                        if (close(surface.top_z, deposition.span.bottom_z))
                            support.insert(support.end(), surface.footprint.begin(), surface.footprint.end());
                    if (support.empty() || !diff(footprint, union_(support)).empty())
                        return failure(PlanErrorCode::InvalidReference, "Tower path has no complete prior deposited footprint at its bottom Z.", event.id);
                }
                tower_surfaces.push_back({event.print_z, binding.path.polygons_covered_by_width(float(scale_(0.001)))});
            }
        } else if (current_transaction) {
            // Subsequent purge cannot retroactively clean material already
            // deposited in a model, support, brim or skirt.
            transactions_with_source.insert(*current_transaction);
        }
    }
    if (next_pause != pauses.size())
        return failure(PlanErrorCode::MissingPath, "An authored plate pause is missing from execution.");
    if (!has_wall || used_moves.size() != moves.size() || used_transactions.size() != topology_by_id.size() ||
        std::find(used_paths.begin(), used_paths.end(), false) != used_paths.end())
        return failure(PlanErrorCode::InvalidReference, "Execution input has no real model output or contains unused bindings.");
    if (input.has_model_plan() && !sources_already_checked) {
        const BedContacts actual = collect_bed_contacts(input);
        if (actual.plate.hull != input.bed_contact.hull || actual.plate.filaments != input.bed_contact.filaments)
            return failure(PlanErrorCode::StalePlan, "Prepared bed-contact footprint/materials differ from actual deposition events.");
        for (size_t i = 0; i < input.objects.size(); ++i) {
            const ExecutionBedContact &local = actual.objects[i];
            const ExecutionBedContact &saved = input.objects[i].bed_contact;
            if (local.hull != saved.hull || local.filaments != saved.filaments)
                return failure(PlanErrorCode::StalePlan, "Object bed-contact footprint/materials differ from its placed deposition events.");
        }
    }
    if (checked_starts != input.tower_starts.size())
        return failure(PlanErrorCode::InvalidTransaction, "Unexpected or duplicate tower start motion.");
    if (used_tower_entities.size() != tower_entities.size())
        return failure(PlanErrorCode::MissingPath, "Validated tower paths are missing from final execution.");
    if (input.tower_plan) {
        for (const auto &entry : input.tower_plan->purge) {
            if (!device_by_id.count(entry.transaction_id) ||
                !close(demand_purge_volume[entry.demand_id], entry.actual_volume) ||
                demand_purge_volume[entry.demand_id] + EPSILON < entry.required_volume)
                return failure(PlanErrorCode::InvalidTransaction, "Planned tower purge differs from its unique net demand ledger.", entry.demand_id);
        }
    }
    const auto flush_policy = input.tower_input ? ExecutionTowerFlushPolicy(*input.tower_input) : ExecutionTowerFlushPolicy{};
    for (const auto &entry : device_by_id) {
        const auto &device = *entry.second;
        if (!close(tower_volume[entry.first], device.tower_flush_volume))
            return failure(PlanErrorCode::InvalidTransaction, "Tower consumed material volume does not match its transaction budget.", entry.first);
        if (input.has_model_plan()) {
            // Device commands were finalized before the output-only inset.
            const auto budget_result = execution_flush_budget(config, topology_by_id.at(entry.first)->topology,
                flush_policy, planned_pre_source_purge[entry.first], entry.first == startup_transaction_id);
            if (const auto *error = std::get_if<PlanError>(&budget_result)) return *error;
            const auto &budget = std::get<ExecutionFlushBudget>(budget_result);
            if (!close(device.required_flush_volume, budget.required_flush_volume) ||
                !close(device.device_flush_volume, budget.device_flush_volume) ||
                !close(device.tower_flush_credit, std::min(budget.tower_flush_credit, tower_pre_source_purge[entry.first])) ||
                !close(device.tower_purge_volume, tower_purge_volume[entry.first]) ||
                !close(device.tower_brim_volume, tower_brim_volume[entry.first]) ||
                planned_pre_source_purge[entry.first] + EPSILON < budget.requested_tower_volume)
                return failure(PlanErrorCode::InvalidTransaction, "Finalized flush budget differs from current nozzle residency, actual pre-source purge or net device flush.", entry.first);
        }
    }
    if (print.canceled()) throw CanceledException();
    if (input.source_modified_count != print.get_modified_count() ||
        input.source_custom_gcodes != print.model().get_curr_plate_custom_gcodes())
        return failure(PlanErrorCode::StalePlan, "Plate revision or pause controls changed during execution validation.");
    return std::nullopt;
}

} // namespace

ValidationResult validate_frozen_execution_schedule(const Print &print, const PreparedExecutionInput &input)
{
    return validate_execution_schedule(print, input, true);
}

ValidationResult validate_prepared_execution_input(const Print &print, const PreparedExecutionInput &input)
{
    return validate_execution_schedule(print, input, false);
}

PreparedExecutionResult make_prepared_execution_fixture(const Print &print, const ExecutionFixtureSettings &settings)
{
    if (auto error = controlled_mode(print))
        return *error;
    const NozzleResolution first_result = resolve_nozzle_assignment(print.config(), settings.initial_filament);
    const NozzleResolution second_result = resolve_nozzle_assignment(print.config(), settings.second_filament);
    if (const auto *error = std::get_if<PlanError>(&first_result))
        return *error;
    if (const auto *error = std::get_if<PlanError>(&second_result))
        return *error;
    const NozzleAssignment first = std::get<NozzleAssignment>(first_result);
    const NozzleAssignment second = std::get<NozzleAssignment>(second_result);
    const PrintObject &object = *print.objects().front();
    if (object.layers().size() < 2 || first.physical_nozzle_id == second.physical_nozzle_id ||
        first.diameter <= second.diameter || !valid_xy(settings.tower_origin) ||
        !valid_xy(settings.tower_origin + Vec2d(10., 0.)))
        return failure(PlanErrorCode::UnsupportedMode, "Fixture needs two real layers and a larger initial nozzle plus a smaller second nozzle on distinct physical tools.");
    const Layer &lower = *object.layers()[0];
    const SourceWall first_wall = find_wall(lower, first.filament_id);
    if (!first_wall.path)
        return failure(PlanErrorCode::MissingPath, "Fixture first layer has no ordinary wall for the initial material.");
    if (!close(lower.bottom_z(), 0.) || !close(first_wall.path->height, lower.height) ||
        lower.height < first.heights.minimum - EPSILON || lower.height > first.heights.maximum + EPSILON)
        return failure(PlanErrorCode::InvalidHeight,
            "Fixture needs a real bed-contact wall within the initial nozzle height limits; actual first layer is " +
            std::to_string(lower.height) + " mm, allowed range is " + std::to_string(first.heights.minimum) +
            " to " + std::to_string(first.heights.maximum) + " mm.");

    // The source is a fine grid: the next layer may not leave enough room for
    // two legal, distinct tower heights. Select a later existing wall without
    // changing its actual thickness or synthesizing a model layer/path.
    size_t upper_index = invalid_index;
    SourceWall second_wall;
    double h1 = 0., h2 = 0.;
    for (size_t index = 1; index < object.layers().size(); ++index) {
        const Layer &candidate = *object.layers()[index];
        const SourceWall wall = find_wall(candidate, second.filament_id);
        if (!wall.path || !close(wall.path->height, candidate.height) ||
            candidate.height < second.heights.minimum - EPSILON ||
            candidate.height > second.heights.maximum + EPSILON ||
            candidate.bottom_z() < lower.print_z - EPSILON)
            continue;
        const double gap = candidate.print_z - lower.print_z;
        const double first_height = std::max(second.heights.minimum, gap / 3.);
        const double second_height = gap - first_height;
        if (close(first_height, second_height) || first_height > second.heights.maximum ||
            second_height < second.heights.minimum || second_height > second.heights.maximum)
            continue;
        upper_index = index;
        second_wall = wall;
        h1 = first_height;
        h2 = second_height;
        break;
    }
    if (upper_index == invalid_index)
        return failure(PlanErrorCode::MissingPath,
            "Fixture needs a later real wall for the second material with a legal source height and room for two distinct tower heights.");
    const Layer &upper = *object.layers()[upper_index];

    PreparedExecutionInput input;
    if (auto error = capture_execution_input_source(print, input))
        return *error;
    input.context.stamp = settings.stamp;
    input.plan.stamp = settings.stamp;
    input.initial_filament = first.filament_id;
    input.initial_residents.assign(print.config().nozzle_diameter.size(), -1);
    input.initial_residents[first.physical_nozzle_id] = int(first.filament_id);
    PhysicalNozzleStateRecorder recorder(input.initial_residents.size());
    recorder.seed(int(first.physical_nozzle_id), int(first.filament_id));
    const FilamentChangeTopology startup_topology = *recorder.evaluate(int(first.filament_id),
        int(first.physical_nozzle_id), int(first.physical_nozzle_id));
    const FilamentChangeTopology topology = *recorder.evaluate(int(second.filament_id),
        int(first.physical_nozzle_id), int(second.physical_nozzle_id));
    constexpr PlanId startup_transaction_id = 1;
    constexpr PlanId transaction_id = 2;
    input.plan.transactions.push_back({startup_transaction_id, startup_topology});
    input.plan.transactions.push_back({transaction_id, topology});
    PlanId next_id = 3;
    auto add_path = [&](ExtrusionPath path, const NozzleAssignment &nozzle, ZSpan span, RegionRole role,
                        std::optional<size_t> layer_index, std::optional<size_t> region_index,
                        std::optional<PlanId> transaction) {
        ExecutionEvent event;
        event.id = next_id++;
        event.kind = ExecutionEventKind::Extrusion;
        event.print_z = span.top_z;
        if (layer_index)
            event.layer = ExecutionLayerRef {ExecutionLayerKind::Model, object.id().id, *layer_index};
        ExecutionDeposition deposition;
        if (region_index)
            deposition.region = RegionRef {object.id().id, *region_index};
        deposition.role = role;
        deposition.path = {GeometryKind::ExtrusionPath, input.paths.size(), settings.stamp};
        deposition.nozzle = nozzle;
        deposition.span = span;
        deposition.actual_height = path.height;
        deposition.bed_contact = close(span.bottom_z, 0.);
        event.deposition = deposition;
        event.transaction_id = transaction;
        input.paths.push_back({std::move(path), settings.speed_mm_s});
        input.plan.events.push_back(std::move(event));
    };
    auto tower_path = [&](const NozzleAssignment &nozzle, double height) {
        const Flow flow(float(1.125 * nozzle.diameter), float(height), float(nozzle.diameter));
        ExtrusionPath path(erWipeTower, flow.mm3_per_mm(), flow.width(), flow.height());
        path.polyline.points = {Point::new_scale(settings.tower_origin),
                                Point::new_scale(settings.tower_origin + Vec2d(10., 0.))};
        return path;
    };
    add_path(tower_path(first, lower.print_z), first, {0., lower.print_z, lower.print_z},
             RegionRole::Tower, std::nullopt, std::nullopt, startup_transaction_id);
    add_path(*first_wall.path, first, {lower.bottom_z(), lower.print_z, lower.height},
             RegionRole::Wall, 0, first_wall.region, std::nullopt);
    ExecutionEvent travel;
    travel.id = next_id++;
    travel.kind = ExecutionEventKind::Travel;
    travel.print_z = lower.print_z;
    input.moves.push_back({travel.id, settings.tower_origin});
    input.plan.events.push_back(travel);
    add_path(tower_path(second, h1), second, {lower.print_z, lower.print_z + h1, h1},
             RegionRole::Tower, std::nullopt, std::nullopt, transaction_id);
    add_path(tower_path(second, h2), second, {lower.print_z + h1, upper.print_z, h2},
             RegionRole::Tower, std::nullopt, std::nullopt, transaction_id);
    add_path(*second_wall.path, second, {upper.bottom_z(), upper.print_z, upper.height},
             RegionRole::Wall, upper_index, second_wall.region, std::nullopt);
    ExecutionEvent pause;
    pause.id = next_id++;
    pause.kind = ExecutionEventKind::Pause;
    pause.print_z = upper.print_z;
    pause.layer = ExecutionLayerRef {ExecutionLayerKind::Model, object.id().id, upper_index};
    input.plan.events.push_back(pause);

    WipeTower::ExecutionTransaction transaction;
    transaction.id = transaction_id;
    if (second.filament_id >= print.config().filament_diameter.size())
        return failure(PlanErrorCode::InvalidTransaction, "Fixture second material has no real filament diameter.");
    const double diameter = print.config().filament_diameter.values[second.filament_id];
    transaction.device_flush_volume = 270. * M_PI * diameter * diameter / 4.;
    for (const ExecutionEvent &event : input.plan.events)
        if (event.transaction_id == transaction_id) {
            const auto volume = tower_consumed_volume(print, input.paths[event.deposition->path.index].path,
                                                      event.deposition->nozzle.filament_id, event.id);
            if (const auto *error = std::get_if<PlanError>(&volume))
                return *error;
            transaction.tower_flush_volume += std::get<double>(volume);
        }
    transaction.wipe_start = settings.tower_origin;
    transaction.wipe_max = settings.tower_origin + Vec2d(10., 0.);
    transaction.tool_change_pos = settings.tower_origin;
    transaction.outer_wall_wipe_segments.push_back({settings.tower_origin.cast<float>(),
        (settings.tower_origin + Vec2d(10., 0.)).cast<float>()});
    WipeTower::ExecutionTransaction startup = transaction;
    startup.id = startup_transaction_id;
    startup.device_flush_volume = 0.;
    const auto startup_volume = tower_consumed_volume(print, input.paths.front().path, first.filament_id,
                                                      startup_transaction_id);
    if (const auto *error = std::get_if<PlanError>(&startup_volume))
        return *error;
    startup.tower_flush_volume = std::get<double>(startup_volume);
    input.transactions.push_back(std::move(startup));
    input.transactions.push_back(std::move(transaction));
    input.context.extrusion_path_count = input.paths.size();
    if (auto error = validate_prepared_execution_input(print, input))
        return *error;
    return input;
}

} // namespace MultiDiameter
} // namespace Slic3r
