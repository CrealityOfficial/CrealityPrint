#include "MultiDiameterModel.hpp"

#include "Layer.hpp"
#include "ModelObject.hpp"
#include "ModelVolume.hpp"
#include "Print.hpp"
#include "SupportMergePlan.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <unordered_map>
#include <boost/log/trivial.hpp>

namespace Slic3r {
namespace MultiDiameter {

bool requests_interlocking_wall_shells(const ModelObject &object, bool object_default)
{
    return std::any_of(object.volumes.begin(), object.volumes.end(), [object_default](const ModelVolume *part) {
        if (!part->is_model_part())
            return false;
        const auto *setting = part->config.get().option<ConfigOptionBool>("interlocking_beam");
        return setting ? setting->value : object_default;
    });
}

bool is_tower_placement_option(const std::string &key)
{
    return key == "wipe_tower_x" || key == "wipe_tower_y" || key == "wipe_tower_rotation_angle";
}

namespace {

PlanError input_error(const PrintObject &object, PlanErrorCode code, const char *message,
                      size_t region = invalid_index, std::optional<double> z = std::nullopt)
{
    PlanError result {code, message, std::nullopt, std::nullopt, z, 0};
    if (region != invalid_index)
        result.region = RegionRef {object.id().id, region};
    return result;
}

void check_cancel(const PrintObject &object, const std::function<void()> &cancel = {})
{
    if (object.print() && object.print()->canceled())
        throw CanceledException();
    if (cancel)
        cancel();
    if (object.print() && object.print()->canceled())
        throw CanceledException();
}

ConfigEvidence config_evidence(const ConfigBase &config, bool ignore_material = false)
{
    ConfigEvidence result;
    for (const std::string &key : config.keys()) {
        // The release paint path also projects the wall color onto the inner wall.
        // A material-only difference must not split coordinated wall regions.
        if (ignore_material && (key == "wall_filament" ||
                                key == "sparse_infill_filament" || key == "solid_infill_filament"))
            continue;
        result.emplace_back(key, config.opt_serialize(key));
    }
    std::sort(result.begin(), result.end());
    return result;
}

// Native slicing has already applied volume precedence, modifiers and height overrides.
bool has_fixed_volume_materials(const PrintObject &object)
{
    if (object.is_mm_painted())
        return false;
    bool has_model_part = false;
    for (const auto &range : object.shared_regions()->layer_ranges) {
        if (!range.painted_regions.empty())
            return false;
        // Native modifiers refer to an earlier entry in this height range.
        // Following those links must end at a model part with an assigned region.
        for (size_t i = 0; i < range.volume_regions.size(); ++i) {
            const auto &volume = range.volume_regions[i];
            const ModelVolume *part = volume.model_volume;
            if (!part || part->get_object() != object.model_object())
                return false;
            if (part->is_negative_volume()) {
                if (volume.region || volume.parent != -1)
                    return false;
            } else if (part->is_model_part()) {
                if (!volume.region || volume.parent != -1)
                    return false;
                has_model_part = true;
            } else if (!part->is_modifier() || !volume.region || volume.parent < 0 ||
                       size_t(volume.parent) >= i || !range.volume_regions[volume.parent].region) {
                return false;
            }
        }
        // A fuzzy-skin region inherits its parent's material assignments.
        for (const auto &fuzzy : range.fuzzy_skin_painted_regions)
            if (fuzzy.parent_type != PrintObjectRegions::FuzzySkinPaintedRegion::ParentType::VolumeRegion ||
                fuzzy.parent < 0 || size_t(fuzzy.parent) >= range.volume_regions.size() ||
                !range.volume_regions[fuzzy.parent].region)
                return false;
    }
    return has_model_part;
}

ModelSourceEvidence source_evidence(const PrintObject &object)
{
    ModelSourceEvidence result;
    result.print_id = object.print()->id().id;
    result.object_id = object.id().id;
    result.slice_timestamp = object.step_state_with_timestamp(posSlice).timestamp;
    result.print_config = config_evidence(object.print()->config());
    result.print_config.erase(std::remove_if(result.print_config.begin(), result.print_config.end(),
        [](const auto &option) { return is_tower_placement_option(option.first); }), result.print_config.end());
    result.object_config = config_evidence(object.config());
    result.interlocking_wall_shells = requests_interlocking_wall_shells(*object.model_object(), object.config().interlocking_beam.value);
    result.fixed_volume_materials = has_fixed_volume_materials(object);
    result.region_configs.reserve(object.num_printing_regions());
    for (size_t i = 0; i < object.num_printing_regions(); ++i)
        result.region_configs.push_back(config_evidence(object.printing_region(i).config()));
    const auto &matrix = object.trafo().matrix();
    result.transform.reserve(18);
    for (int row = 0; row < 4; ++row)
        for (int column = 0; column < 4; ++column)
            result.transform.push_back(matrix(row, column));
    result.transform.push_back(double(object.center_offset().x()));
    result.transform.push_back(double(object.center_offset().y()));
    // A placed neighbor can constrain this object's coarse walls even when
    // the object's own mesh, transform and fine slices are unchanged.
    for (const PrintObject *source : object.print()->objects()) {
        const auto state = source->step_state_with_timestamp(posSlice);
        for (const PrintInstance &instance : source->instances())
            result.placed_slices.push_back({source->id().id, state.state == PrintStateBase::DONE ? state.timestamp : 0,
                                            instance.shift});
    }
    return result;
}

bool same_evidence(const ModelSourceEvidence &left, const ModelSourceEvidence &right)
{
    return left.print_id == right.print_id && left.object_id == right.object_id &&
           left.slice_timestamp == right.slice_timestamp && left.print_config == right.print_config &&
           left.object_config == right.object_config && left.region_configs == right.region_configs &&
           left.transform == right.transform && left.placed_slices == right.placed_slices &&
           left.interlocking_wall_shells == right.interlocking_wall_shells &&
           left.fixed_volume_materials == right.fixed_volume_materials;
}

ValidationResult supported_source(const PrintObject &object)
{
    const Print *print = object.print();
    if (!print || print->get_object(ObjectID(object.id().id)) != &object)
        return input_error(object, PlanErrorCode::InvalidIdentity, "Wall planning requires a live Print-owned object.");
    const PrintConfig &config = print->config();
    if (print->single_diameter_layering_nozzle() > EPSILON)
        return input_error(object, PlanErrorCode::UnsupportedMode, "Direct single-diameter layers use native slicing, not fine-grid band planning.");
    if (!multi_nozzle_diameter_mode_enabled(config) || print->is_BBL_printer() ||
        config.print_sequence.value != PrintSequence::ByLayer || config.spiral_mode.value || object.belt())
        return input_error(object, PlanErrorCode::UnsupportedMode, "Wall planning requires ordinary non-BBL by-layer multi-diameter mode.");
    if (object.get_shared_object())
        return input_error(object, PlanErrorCode::UnsupportedMode, "A shared follower must be rebound to independently owned source geometry before wall planning.");
    if (object.has_raft() || (object.has_support() && is_tree(object.config().support_type.value) &&
                              !supports_tree_merge_plan(object)))
        return input_error(object, PlanErrorCode::UnsupportedMode, "Raft and Organic support (including a Default style resolving to Organic) require their later planners. Select a conventional tree style such as Slim, Strong or Hybrid.");
    if (object.config().zaa_enabled.value || print->calib_mode() != CalibMode::Calib_None)
        return input_error(object, PlanErrorCode::UnsupportedMode, "Z-layer anti-aliasing and calibration are not part of this wall-planning stage.");
    if (object.config().flush_into_skeleton.value || print->has_prime_volume_solid_skeleton())
        return input_error(object, PlanErrorCode::UnsupportedMode, "Model-purge geometry is not part of this wall-planning stage.");
    if (!object.shared_regions() || object.num_printing_regions() == 0 || object.shared_regions()->layer_ranges.empty())
        return input_error(object, PlanErrorCode::InvalidReference, "Wall planning requires current object regions and configuration ranges.");
    return std::nullopt;
}

using ActiveRegions = std::vector<std::vector<unsigned char>>;

ValidationResult collect_active_regions(const PrintObject &object, ActiveRegions &active,
                                        const std::function<void()> &cancel = {})
{
    const size_t region_count = object.num_printing_regions();
    active.assign(region_count, std::vector<unsigned char>(object.layers().size(), 0));
    std::unordered_map<const PrintRegion *, size_t> region_indices;
    for (size_t i = 0; i < region_count; ++i) {
        const PrintRegion &region = object.printing_region(i);
        if (region.print_object_region_id() != int(i))
            return input_error(object, PlanErrorCode::InvalidReference, "Object-region indices do not match their current configuration table.", i);
        region_indices.emplace(&region, i);
    }
    const auto &ranges = object.shared_regions()->layer_ranges;
    std::vector<std::vector<size_t>> range_regions(ranges.size());
    for (size_t i = 0; i < ranges.size(); ++i) {
        check_cancel(object, cancel);
        const auto &range = ranges[i];
        const double bottom = range.layer_height_range.first;
        const double top = range.layer_height_range.second;
        if (!std::isfinite(bottom) || !std::isfinite(top) || bottom < 0. || top <= bottom ||
            (i > 0 && std::abs(bottom - ranges[i - 1].layer_height_range.second) > EPSILON))
            return input_error(object, PlanErrorCode::InvalidGrid, "Object configuration ranges must be finite, ordered and contiguous.");
        const auto append_region = [&](const PrintRegion *region) -> bool {
            if (!region)
                return false;
            const auto found = region_indices.find(region);
            if (found == region_indices.end())
                return false;
            range_regions[i].push_back(found->second);
            return true;
        };
        for (const auto &volume : range.volume_regions)
            if (volume.region && !append_region(volume.region))
                return input_error(object, PlanErrorCode::InvalidReference, "A volume range refers to a foreign region.");
        for (const auto &paint : range.painted_regions)
            if (!append_region(paint.region))
                return input_error(object, PlanErrorCode::InvalidReference, "A painted range refers to a missing or foreign region.");
        for (const auto &fuzzy : range.fuzzy_skin_painted_regions)
            if (!append_region(fuzzy.region))
                return input_error(object, PlanErrorCode::InvalidReference, "A fuzzy-skin range refers to a missing or foreign region.");
        std::sort(range_regions[i].begin(), range_regions[i].end());
        range_regions[i].erase(std::unique(range_regions[i].begin(), range_regions[i].end()), range_regions[i].end());
    }
    size_t range_index = 0;
    double previous_slice_z = -1.;
    for (size_t layer_index = 0; layer_index < object.layers().size(); ++layer_index) {
        check_cancel(object, cancel);
        const Layer *layer = object.layers()[layer_index];
        if (!layer || !std::isfinite(layer->slice_z) || layer->slice_z < 0. || layer->slice_z <= previous_slice_z)
            return input_error(object, PlanErrorCode::InvalidGrid, "Source slice planes must be finite, nonnegative and strictly increasing.");
        const double z = layer->slice_z;
        // Follow slice_volumes' range traversal: a boundary sample belongs to
        // the next configuration interval, including its shared tolerance.
        while (range_index + 1 < ranges.size() && ranges[range_index].layer_height_range.second <= z + EPSILON)
            ++range_index;
        const auto &range = ranges[range_index].layer_height_range;
        if (z < range.first - EPSILON || z > range.second + EPSILON)
            return input_error(object, PlanErrorCode::InvalidGrid, "A source slice plane has no active configuration interval.", invalid_index, z);
        for (size_t region : range_regions[range_index])
            active[region][layer_index] = 1;
        previous_slice_z = z;
    }
    return std::nullopt;
}

// Polygon clipping can return a reversed needle already in a painted
// slice. Normalize only the copy used by the planner. A negative net area
// alone is not evidence of a small shape: bound the entire convex hull.
bool normalize_source(ExPolygons &shape, double &charged)
{
    const double budget = ModelPlanning::sub_bead_area_budget(multi_diameter_grid_nozzle_diameter / SCALING_FACTOR);
    const auto needle = [&](const ExPolygon &part) {
        if (part.is_valid() && part.area() > 0.) return false;
        if (!part.holes.empty() || !std::isfinite(part.area())) return false;
        const double bound = ModelPlanning::collapsed_ring_bound(part.contour);
        if (!(charged + bound <= budget)) return false;
        charged += bound;
        return true;
    };
    shape.erase(std::remove_if(shape.begin(), shape.end(), needle), shape.end());
    return ModelPlanning::valid_footprint(shape);
}

std::vector<size_t> transfer_groups(const PrintObject &object)
{
    std::map<ConfigEvidence, size_t> groups;
    std::vector<size_t> result;
    result.reserve(object.num_printing_regions());
    for (size_t i = 0; i < object.num_printing_regions(); ++i) {
        ConfigEvidence key = config_evidence(object.printing_region(i).config(), true);
        auto inserted = groups.emplace(std::move(key), groups.size());
        result.push_back(inserted.first->second);
    }
    return result;
}

} // namespace

ValidationResult validate_model_wall_plan_source(const PrintObject &object, const ModelWallPlan &plan)
{
    if (auto error = supported_source(object))
        return error;
    check_cancel(object);
    if (auto error = validate_plan_stamp(plan.stamp, plan.stamp))
        return error;
    if (plan.stamp.owner_id != object.print()->id().id)
        return input_error(object, PlanErrorCode::StalePlan, "The wall draft belongs to another live Print owner.");
    const auto state = object.step_state_with_timestamp(posSlice);
    if (state.state != PrintStateBase::DONE || state.timestamp == 0 ||
        !same_evidence(plan.evidence, source_evidence(object)))
        return input_error(object, PlanErrorCode::StalePlan, "Source slicing, configuration or object placement changed after wall planning.");
    if (object.layers().empty() || plan.grid.print_z.size() != object.layers().size() ||
        plan.slice_z.size() != object.layers().size() || plan.outer_wall_width.size() != object.layers().size() ||
        plan.regions.size() != object.num_printing_regions())
        return input_error(object, PlanErrorCode::StalePlan, "The wall draft no longer matches the live layer/region shape.");
    if (auto error = validate_layer_grid(plan.grid))
        return error;
    ActiveRegions active;
    if (auto error = collect_active_regions(object, active))
        return error;
    const auto groups = transfer_groups(object);
    for (size_t region = 0; region < plan.regions.size(); ++region) {
        check_cancel(object);
        const ModelRegionGeometry &geometry = plan.regions[region];
        if (geometry.source.object_id != object.id().id || geometry.source.region_id != region ||
            config_evidence(geometry.config) != plan.evidence.region_configs[region] ||
            geometry.original.size() != object.layers().size() || geometry.active != active[region] ||
            geometry.transfer_group != groups[region])
            return input_error(object, PlanErrorCode::StalePlan, "A wall draft region differs from its source identity, configuration or active interval.", region);
        const bool used = std::any_of(geometry.original.begin(), geometry.original.end(),
                                     [](const ExPolygons &area) { return !area.empty(); });
        if (used) {
            const int filament = geometry.config.wall_filament.value;
            if (filament <= 0 || geometry.nozzle.filament_id != unsigned(filament - 1))
                return input_error(object, PlanErrorCode::InvalidMapping, "A source wall region has no matching real material.", region);
            if (auto error = validate_nozzle_assignment(object.print()->config(), geometry.nozzle)) {
                error->region = geometry.source;
                return error;
            }
        }
    }
    for (size_t layer_index = 0; layer_index < object.layers().size(); ++layer_index) {
        check_cancel(object);
        const Layer &layer = *object.layers()[layer_index];
        const double bottom = layer_index == 0 ? plan.grid.bottom_z : plan.grid.print_z[layer_index - 1];
        if (layer.object() != &object || layer.region_count() != plan.regions.size() ||
            layer.print_z != plan.grid.print_z[layer_index] || layer.slice_z != plan.slice_z[layer_index] ||
            layer.outer_perimeter_width() != plan.outer_wall_width[layer_index] ||
            !std::isfinite(layer.height) || layer.height <= EPSILON ||
            std::abs(layer.bottom_z() - bottom) > EPSILON ||
            std::abs(layer.height - (layer.print_z - bottom)) > EPSILON)
            return input_error(object, PlanErrorCode::StalePlan, "The live source grid differs from the captured wall grid.", invalid_index, layer.print_z);
        double charged = 0.;
        for (size_t region = 0; region < plan.regions.size(); ++region) {
            const LayerRegion *layer_region = layer.get_region(int(region));
            if (!layer_region || &layer_region->region() != &object.printing_region(region) ||
                (!layer_region->raw_slices.empty() && !active[region][layer_index]))
                return input_error(object, PlanErrorCode::StalePlan, "Raw source geometry or its active ownership changed after capture.", region, layer.print_z);
            const ExPolygons &original = plan.regions[region].original[layer_index];
            // Apply the same bounded projection when checking a normalized
            // layer. Timestamp, active interval and region identity stay exact.
            if (layer_region->raw_slices != original) {
                ExPolygons current = layer_region->raw_slices;
                if (!normalize_source(current, charged) || current != original)
                    return input_error(object, PlanErrorCode::StalePlan, "Raw source geometry changed after capture.", region, layer.print_z);
            } else if (!ModelPlanning::valid_footprint(original)) {
                return input_error(object, PlanErrorCode::InvalidReference, "The captured source contains invalid contours.", region, layer.print_z);
            }
        }
    }
    check_cancel(object);
    const auto final_state = object.step_state_with_timestamp(posSlice);
    if (final_state.state != PrintStateBase::DONE || final_state.timestamp != state.timestamp)
        return input_error(object, PlanErrorCode::StalePlan, "Source slicing changed while validating the wall draft.");
    return std::nullopt;
}

namespace ModelPlanning {

ValidationResult validate_source_request(const PrintObject &object, PlanStamp stamp,
                                         const std::function<void()> &cancel)
{
    if (auto error = supported_source(object))
        return error;
    if (auto error = validate_plan_stamp(stamp, stamp))
        return error;
    if (stamp.owner_id != object.print()->id().id)
        return input_error(object, PlanErrorCode::StalePlan, "The wall draft stamp must identify the owning Print.");
    check_cancel(object, cancel);
    return std::nullopt;
}

ValidationResult capture_source(PrintObject &object, ModelWallPlan &plan,
                                const std::function<void()> &cancel)
{
    if (auto error = validate_source_request(object, plan.stamp, cancel)) return error;
    return capture_validated_source(object, plan, cancel);
}

ValidationResult capture_validated_source(PrintObject &object, ModelWallPlan &plan,
                                         const std::function<void()> &cancel)
{
    object.slice();
    check_cancel(object, cancel);
    const auto state = object.step_state_with_timestamp(posSlice);
    if (state.state != PrintStateBase::DONE || state.timestamp == 0 || object.layers().empty())
        return input_error(object, PlanErrorCode::InvalidGrid, "Wall planning requires completed nonempty source slicing.");

    ModelWallPlan captured;
    captured.stamp = plan.stamp;
    captured.evidence = source_evidence(object);
    if (std::any_of(captured.evidence.transform.begin(), captured.evidence.transform.end(),
                    [](double value) { return !std::isfinite(value); }))
        return input_error(object, PlanErrorCode::InvalidReference, "Object transform and center offset must be finite.");
    ActiveRegions active;
    if (auto error = collect_active_regions(object, active, cancel))
        return error;
    const auto groups = transfer_groups(object);
    captured.regions.resize(object.num_printing_regions());
    for (size_t region = 0; region < captured.regions.size(); ++region) {
        ModelRegionGeometry &geometry = captured.regions[region];
        geometry.source = RegionRef {object.id().id, region};
        geometry.config = object.printing_region(region).config();
        geometry.transfer_group = groups[region];
        geometry.active = std::move(active[region]);
        geometry.original.resize(object.layers().size());
    }
    captured.grid.bottom_z = object.layers().front()->bottom_z();
    for (size_t layer_index = 0; layer_index < object.layers().size(); ++layer_index) {
        check_cancel(object, cancel);
        const Layer &layer = *object.layers()[layer_index];
        if (layer.object() != &object || layer.region_count() != captured.regions.size() ||
            !std::isfinite(layer.outer_perimeter_width()) || layer.outer_perimeter_width() < 0.)
            return input_error(object, PlanErrorCode::InvalidReference, "Source layers must own the current regions and finite wall-width metadata.", invalid_index, layer.print_z);
        captured.grid.print_z.push_back(layer.print_z);
        captured.slice_z.push_back(layer.slice_z);
        captured.outer_wall_width.push_back(float(layer.outer_perimeter_width()));
        double charged = 0.;
        for (size_t region = 0; region < captured.regions.size(); ++region) {
            const LayerRegion *source = layer.get_region(int(region));
            if (!source || &source->region() != &object.printing_region(region))
                return input_error(object, PlanErrorCode::InvalidReference, "A source layer has a foreign region binding.", region, layer.print_z);
            // Empty raw geometry is a real empty source, never a cue to read
            // slices already modified by classification or legacy merging.
            auto &original = captured.regions[region].original[layer_index];
            original = source->raw_slices;
            if (!valid_footprint(original) && !normalize_source(original, charged))
                return input_error(object, PlanErrorCode::ObjectGeometryConflict, "Invalid source contour exceeds the clipping tolerance.", region, layer.print_z);
        }
        if (charged > 0.)
            BOOST_LOG_TRIVIAL(info) << "[K3 source needle] object=" << object.id().id << " layer=" << layer_index
                << " bound_mm2=" << charged * SCALING_FACTOR * SCALING_FACTOR;
    }
    bool has_geometry = false;
    for (ModelRegionGeometry &geometry : captured.regions) {
        check_cancel(object, cancel);
        geometry.effective = geometry.original;
        const bool used = std::any_of(geometry.original.begin(), geometry.original.end(),
                                     [](const ExPolygons &area) { return !area.empty(); });
        if (!used)
            continue;
        has_geometry = true;
        const int filament = geometry.config.wall_filament.value;
        if (filament <= 0)
            return input_error(object, PlanErrorCode::InvalidMapping, "A nonempty wall region must select a real material.", geometry.source.region_id);
        const NozzleResolution resolved = resolve_nozzle_assignment(object.print()->config(), unsigned(filament - 1));
        if (const auto *error = std::get_if<PlanError>(&resolved)) {
            PlanError located = *error;
            located.region = geometry.source;
            return located;
        }
        geometry.nozzle = std::get<NozzleAssignment>(resolved);
    }
    if (!has_geometry)
        return input_error(object, PlanErrorCode::MissingPath, "The source contains no raw model geometry for wall planning.");
    check_cancel(object, cancel);
    if (auto error = validate_model_wall_plan_source(object, captured))
        return error;
    check_cancel(object, cancel);
    plan = std::move(captured);
    return std::nullopt;
}

} // namespace ModelPlanning
} // namespace MultiDiameter
} // namespace Slic3r
