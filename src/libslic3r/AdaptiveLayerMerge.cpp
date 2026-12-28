#include "AdaptiveLayerMerge.hpp"

#include "PrintConfig.hpp"
#include "libslic3r.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace Slic3r {
namespace MultiDiameter {
namespace {

PlanError error(PlanErrorCode code, const char *message)
{
    return PlanError{code, message, std::nullopt, std::nullopt, std::nullopt, 0};
}

bool positive_finite(double value)
{
    return std::isfinite(value) && value > 0.;
}

bool valid_range(const LayerHeightRange &range)
{
    return positive_finite(range.minimum) && positive_finite(range.maximum) &&
           range.minimum <= range.maximum;
}

bool same(double a, double b)
{
    return std::isfinite(a) && std::isfinite(b) && std::abs(a - b) <= EPSILON;
}

// Grid boundary 0 is the lower anchor; boundary i + 1 is print_z[i].
// Ambiguous matches are rejected, not snapped to whichever endpoint comes first.
size_t grid_boundary_index(const LayerGrid &grid, double z)
{
    size_t found = same(grid.bottom_z, z) ? 0 : invalid_index;
    auto it = std::lower_bound(grid.print_z.begin(), grid.print_z.end(), z - EPSILON);
    for (; it != grid.print_z.end() && *it <= z + EPSILON; ++it) {
        if (!same(*it, z))
            continue;
        if (found != invalid_index)
            return invalid_index;
        found = size_t(it - grid.print_z.begin()) + 1;
    }
    return found;
}

double grid_boundary_z(const LayerGrid &grid, size_t boundary)
{
    return boundary == 0 ? grid.bottom_z : grid.print_z[boundary - 1];
}

PlanError locate_band_error(const LayerBandRequest &request, PlanError failure)
{
    failure.region = request.source;
    if (request.nozzle.filament_id != invalid_tool)
        failure.filament_id = request.nozzle.filament_id;
    return failure;
}

// The grid has already been validated. Keep this separate so a complete plan
// does not rescan all source layers and hard boundaries for every output band.
ValidationResult validate_band_extent(const LayerBand &band, const LayerGrid &grid,
                                      const LayerHeightRange &range)
{
    if (!valid_range(range))
        return error(PlanErrorCode::InvalidHeight, "The layer-height window is invalid.");
    if (band.bottom_layer > band.top_layer || band.top_layer >= grid.print_z.size())
        return error(PlanErrorCode::InvalidBand, "The inclusive band indices do not refer to the layer grid.");
    if (auto failure = validate_z_span(band.span))
        return failure;
    const double bottom_z = grid_boundary_z(grid, band.bottom_layer);
    const double top_z = grid.print_z[band.top_layer];
    const double height = top_z - bottom_z;
    if (!same(band.span.bottom_z, bottom_z) || !same(band.span.top_z, top_z) ||
        !same(band.span.height, height))
        return error(PlanErrorCode::InvalidBand, "The band Z interval differs from its grid indices.");
    // Use canonical grid thickness, just as the planner does. Comparing only
    // the submitted span would compound endpoint and height tolerances.
    if (height < range.minimum - EPSILON || height > range.maximum + EPSILON)
        return error(PlanErrorCode::InvalidHeight, "The band thickness is outside the selected nozzle window.");
    return std::nullopt;
}

ValidationResult validate_band_request(const LayerGrid &grid, const LayerBandRequest &request)
{
    if (auto failure = validate_layer_grid(grid))
        return locate_band_error(request, *failure);
    if (request.nozzle.filament_id == invalid_tool || request.nozzle.physical_nozzle_id == invalid_tool ||
        !positive_finite(request.nozzle.diameter))
        return locate_band_error(request, error(PlanErrorCode::InvalidNozzle, "Band planning requires a resolved nozzle assignment."));
    if (!valid_range(request.nozzle.heights))
        return locate_band_error(request, error(PlanErrorCode::InvalidHeight, "The layer-height window is invalid."));
    if (request.source && (request.source->object_id == 0 || request.source->region_id == invalid_index))
        return locate_band_error(request, error(PlanErrorCode::InvalidIdentity, "The supplied band source identity is invalid."));
    if (request.bottom_layer > request.top_layer || request.top_layer >= grid.print_z.size())
        return locate_band_error(request, error(PlanErrorCode::InvalidBand, "The requested material interval is outside the grid."));
    if (request.preferred_layer_count == 0)
        return locate_band_error(request, error(PlanErrorCode::InvalidBand, "The preferred band layer count must be positive."));
    if (request.bed_contact && !same(grid_boundary_z(grid, request.bottom_layer), 0.))
        return locate_band_error(request, error(PlanErrorCode::InvalidBand, "A bed-contact band must be anchored at the bed."));
    return std::nullopt;
}

// All boundaries have unique grid matches after validate_band_request(). Multiple
// reasons at one height close the same span once. Request ends are also mandatory.
std::vector<size_t> band_request_cuts(const LayerGrid &grid, const LayerBandRequest &request)
{
    std::vector<size_t> cuts;
    cuts.reserve(grid.hard_boundaries.size() + 1);
    for (const HardBoundary &boundary : grid.hard_boundaries) {
        const size_t index = grid_boundary_index(grid, boundary.print_z);
        if (index > request.bottom_layer && index <= request.top_layer)
            cuts.push_back(index);
    }
    cuts.push_back(request.top_layer + 1);
    std::sort(cuts.begin(), cuts.end());
    cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
    return cuts;
}

ValidationResult validate_band_coverage(const LayerGrid &grid, const LayerBandRequest &request,
                                        const LayerBandPlan &plan, const std::vector<size_t> &cuts)
{
    if (plan.bands.empty() || plan.band_for_layer.size() != request.top_layer - request.bottom_layer + 1)
        return locate_band_error(request, error(PlanErrorCode::InvalidBand, "A band plan must cover every requested source layer."));
    size_t expected_bottom = request.bottom_layer;
    size_t cut = 0;
    for (size_t i = 0; i < plan.bands.size(); ++i) {
        const LayerBand &band = plan.bands[i];
        if (band.bottom_layer != expected_bottom || band.top_layer > request.top_layer)
            return locate_band_error(request, error(PlanErrorCode::InvalidBand, "Band coverage has a gap, overlap or out-of-range interval."));
        if (auto failure = validate_band_extent(band, grid, request.nozzle.heights))
            return locate_band_error(request, *failure);
        while (cut < cuts.size() && cuts[cut] <= band.bottom_layer)
            ++cut;
        if (cut < cuts.size() && cuts[cut] <= band.top_layer) {
            PlanError failure = error(PlanErrorCode::HardBoundaryCrossed, "A band crosses a mandatory grid boundary.");
            failure.print_z = grid_boundary_z(grid, cuts[cut]);
            return locate_band_error(request, std::move(failure));
        }
        for (size_t layer = band.bottom_layer; layer <= band.top_layer; ++layer)
            if (plan.band_for_layer[layer - request.bottom_layer] != i)
                return locate_band_error(request, error(PlanErrorCode::InvalidReference, "The source-layer coverage map disagrees with the bands."));
        expected_bottom = band.top_layer + 1;
    }
    if (expected_bottom != request.top_layer + 1)
        return locate_band_error(request, error(PlanErrorCode::InvalidBand, "The final band does not reach the requested top."));
    return std::nullopt;
}

} // namespace

NozzleResolution resolve_nozzle_assignment(const PrintConfig &config, unsigned filament_id)
{
    const auto fail = [filament_id](PlanErrorCode code, const char *message) -> NozzleResolution {
        PlanError result = error(code, message);
        result.filament_id = filament_id;
        return result;
    };
    if (!multi_nozzle_diameter_mode_enabled(config))
        return fail(PlanErrorCode::UnsupportedMode, "Multi-diameter runtime mode is not enabled.");

    const size_t filament_count = std::max(config.filament_colour.size(), config.filament_diameter.size());
    if (filament_id >= filament_count || filament_id >= config.filament_map.size() ||
        config.filament_map.values[filament_id] <= 0)
        return fail(PlanErrorCode::InvalidMapping, "The requested filament has no explicit physical-nozzle mapping.");

    // Validate before either helper can apply its legacy/index-zero fallback.
    const unsigned nozzle = get_physical_nozzle_index(config, filament_id);
    if (nozzle >= config.nozzle_diameter.size())
        return fail(PlanErrorCode::InvalidMapping, "The mapped physical nozzle does not exist.");
    const double diameter = get_physical_nozzle_diameter(config, filament_id);
    if (!positive_finite(diameter))
        return fail(PlanErrorCode::InvalidNozzle, "The mapped nozzle diameter must be finite and positive.");

    // A single effective value is broadcast by existing config semantics. A
    // missing row in a multi-value vector must not silently reuse the first row.
    const auto has_row = [nozzle](const ConfigOptionFloats &option) {
        return option.size() == 1 || nozzle < option.size();
    };
    if (!has_row(config.min_layer_height) || !has_row(config.max_layer_height))
        return fail(PlanErrorCode::InvalidHeight, "The mapped nozzle has incomplete layer-height parameters.");
    const double preset_min = config.min_layer_height.get_at(nozzle);
    const double preset_max = config.max_layer_height.get_at(nozzle);
    if (!std::isfinite(preset_min) || !std::isfinite(preset_max) || preset_min < 0. || preset_max < 0.)
        return fail(PlanErrorCode::InvalidHeight, "Layer-height parameters must be finite and non-negative.");

    const LayerHeightRange heights{multi_nozzle_min_layer_height(diameter, preset_min),
                                   multi_nozzle_max_layer_height(diameter, preset_max)};
    if (!valid_range(heights))
        return fail(PlanErrorCode::InvalidHeight, "The effective nozzle layer-height window is invalid.");
    return NozzleAssignment{filament_id, nozzle, diameter, heights};
}

ValidationResult validate_nozzle_assignment(const PrintConfig &config, const NozzleAssignment &assignment)
{
    const NozzleResolution resolved = resolve_nozzle_assignment(config, assignment.filament_id);
    if (const auto *failure = std::get_if<PlanError>(&resolved))
        return *failure;
    const NozzleAssignment &current = std::get<NozzleAssignment>(resolved);
    if (assignment.physical_nozzle_id != current.physical_nozzle_id ||
        !same(assignment.diameter, current.diameter) ||
        !same(assignment.heights.minimum, current.heights.minimum) ||
        !same(assignment.heights.maximum, current.heights.maximum)) {
        PlanError result = error(PlanErrorCode::InvalidMapping, "The planned nozzle assignment differs from the final runtime input.");
        result.filament_id = assignment.filament_id;
        return result;
    }
    return std::nullopt;
}

ValidationResult validate_plan_stamp(PlanStamp actual, PlanStamp expected)
{
    if (expected.schema_version != plan_schema_version || expected.revision == 0 || expected.owner_id == 0 ||
        actual.schema_version != expected.schema_version || actual.revision != expected.revision ||
        actual.owner_id != expected.owner_id)
        return error(PlanErrorCode::StalePlan, "The plan belongs to a different owner, input revision or schema.");
    return std::nullopt;
}

ValidationResult validate_geometry_ref(const GeometryRef &reference, GeometryKind expected_kind,
                                       const PlanValidationContext &context)
{
    if (auto failure = validate_plan_stamp(reference.stamp, context.stamp))
        return failure;
    if (reference.kind != expected_kind)
        return error(PlanErrorCode::InvalidReference, "Source geometry, planned area and extrusion paths are not interchangeable.");
    size_t count = 0;
    switch (expected_kind) {
    case GeometryKind::SourceSlice:   count = context.source_slice_count; break;
    case GeometryKind::PlannedArea:   count = context.planned_area_count; break;
    case GeometryKind::ExtrusionPath: count = context.extrusion_path_count; break;
    default: return error(PlanErrorCode::InvalidReference, "Unknown geometry store kind.");
    }
    if (reference.index >= count)
        return error(PlanErrorCode::InvalidReference, "The referenced geometry or path is not present in the current store.");
    return std::nullopt;
}

ValidationResult validate_z_span(const ZSpan &span)
{
    if (!std::isfinite(span.bottom_z) || span.bottom_z < 0. ||
        !std::isfinite(span.top_z) || span.top_z <= span.bottom_z || !positive_finite(span.height) ||
        !same(span.top_z - span.bottom_z, span.height)) {
        PlanError result = error(PlanErrorCode::InvalidHeight, "A deposition span must have finite, positive and consistent thickness.");
        result.print_z = span.top_z;
        return result;
    }
    return std::nullopt;
}


bool is_direct_grid_layer(const NozzleAssignment &nozzle, const LayerBand &band)
{
    return band.bottom_layer != invalid_index && band.bottom_layer == band.top_layer &&
           band.span.height > nozzle.heights.maximum + EPSILON &&
           band.span.height <= nozzle.diameter + EPSILON;
}

ValidationResult validate_height_policy(const ZSpan &span, const NozzleAssignment &nozzle,
                                        ModelHeightPolicy policy,
                                        const std::optional<HeightRecoveryRef> &recovery)
{
    if (auto failure = validate_z_span(span)) return failure;
    if (!positive_finite(nozzle.diameter) || !valid_range(nozzle.heights))
        return error(PlanErrorCode::InvalidNozzle, "Height policy requires a resolved normal nozzle window.");
    double maximum = nozzle.heights.maximum;
    if (policy == ModelHeightPolicy::ResidualDiameter) {
        if (!recovery || recovery->patch_id == 0 || recovery->recovery_index == invalid_index)
            return error(PlanErrorCode::InvalidReference, "Diameter-height deposition requires its exact local recovery.");
        if (auto failure = validate_z_span(recovery->source_span)) return failure;
        if (recovery->source_span.bottom_z < span.bottom_z - EPSILON ||
            recovery->source_span.top_z > span.top_z + EPSILON)
            return error(PlanErrorCode::InvalidHeight, "Residual recovery is outside the final deposition span.");
        maximum = nozzle.diameter;
    } else if (policy == ModelHeightPolicy::DirectGrid) {
        // The source model validates the exact grid indices before binding the path.
        if (recovery || span.height <= nozzle.heights.maximum + EPSILON)
            return error(PlanErrorCode::InvalidHeight, "Direct grid deposition must be a single unmerged model layer.");
        maximum = nozzle.diameter;
    } else if (policy == ModelHeightPolicy::CombinedSparse) {
        if (recovery || span.bottom_z <= EPSILON)
            return error(PlanErrorCode::InvalidHeight, "Combined sparse infill cannot use the first layer or a height recovery.");
        maximum = nozzle.diameter;
    } else if (policy != ModelHeightPolicy::Normal || recovery) {
        return error(PlanErrorCode::InvalidHeight, "Normal height policy must not carry a diameter recovery.");
    }
    const double height = span.top_z - span.bottom_z;
    if (height < nozzle.heights.minimum - EPSILON || height > maximum + EPSILON)
        return error(PlanErrorCode::InvalidHeight, "Deposition is outside its normal or locally recovered height window.");
    return std::nullopt;
}

ValidationResult validate_layer_grid(const LayerGrid &grid)
{
    if (!std::isfinite(grid.bottom_z) || grid.bottom_z < 0. || grid.print_z.empty())
        return error(PlanErrorCode::InvalidGrid, "The layer grid must have a finite bottom and at least one layer.");
    double previous = grid.bottom_z;
    for (double z : grid.print_z) {
        if (!std::isfinite(z) || z - previous <= EPSILON) {
            PlanError result = error(PlanErrorCode::InvalidGrid, "Layer tops must be finite and separated by more than the Z tolerance.");
            result.print_z = z;
            return result;
        }
        previous = z;
    }
    for (const HardBoundary &boundary : grid.hard_boundaries) {
        if (!std::isfinite(boundary.print_z) || boundary.print_z < grid.bottom_z - EPSILON ||
            boundary.print_z > grid.print_z.back() + EPSILON) {
            PlanError result = error(PlanErrorCode::InvalidGrid, "A hard boundary is outside the layer grid.");
            result.print_z = boundary.print_z;
            return result;
        }
        if (boundary.reason != BoundaryReason::Material && boundary.reason != BoundaryReason::GeometryConfig &&
            boundary.reason != BoundaryReason::Structure) {
            PlanError result = error(PlanErrorCode::InvalidGrid, "Unknown hard-boundary reason.");
            result.print_z = boundary.print_z;
            return result;
        }
        if (grid_boundary_index(grid, boundary.print_z) == invalid_index) {
            PlanError result = error(PlanErrorCode::InvalidGrid, "A hard boundary must match exactly one existing grid boundary within the Z tolerance.");
            result.print_z = boundary.print_z;
            return result;
        }
    }
    return std::nullopt;
}

LayerBandPlanningResult plan_layer_bands(const LayerGrid &grid, const LayerBandRequest &request,
                                        const std::function<void()> &throw_if_canceled)
{
    return plan_layer_bands(grid, request, throw_if_canceled, {});
}

// A simplified retry on an authored curve should follow its local thickness even
// when a common nozzle window requires the materials to share a band schedule.
static double band_target_height(const LayerGrid &grid, size_t layer, const LayerHeightRange &range,
                                 double fixed_target, size_t variable_target_steps)
{
    if (variable_target_steps == 0) return fixed_target;
    const double step = grid.print_z[layer] - grid_boundary_z(grid, layer);
    return std::clamp(step * variable_target_steps, range.minimum, range.maximum);
}

static LayerBandPlanningResult plan_bands(const LayerGrid &grid, const LayerBandRequest &request,
    const std::function<void()> &throw_if_canceled, const std::function<bool(size_t, size_t)> &span_allowed,
    double target_height = 0., bool validated_hard_span = false, size_t variable_target_steps = 0)
{
    const auto check_cancel = [&throw_if_canceled]() {
        if (throw_if_canceled)
            throw_if_canceled();
    };
    check_cancel();
    if (!validated_hard_span)
        if (auto failure = validate_band_request(grid, request))
            return *failure;
    check_cancel();
    const std::vector<size_t> cuts = validated_hard_span ? std::vector<size_t>{request.top_layer + 1} :
                                                           band_request_cuts(grid, request);
    LayerBandPlan plan;
    plan.band_for_layer.resize(request.top_layer - request.bottom_layer + 1, invalid_index);
    const LayerHeightRange &heights = request.nozzle.heights;
    size_t span_bottom = request.bottom_layer;
    for (size_t span_end : cuts) {
        check_cancel();
        const size_t count = span_end - span_bottom;
        // A preference larger than the entire span ranks all possible covers by
        // band count. Capping it at count preserves that ordering without letting
        // an unbounded preference overflow the dynamic-programming cost.
        const size_t preferred = std::min(request.preferred_layer_count, count);
        const size_t unreachable = std::numeric_limits<size_t>::max();
        std::vector<size_t> cost(count + 1, unreachable);
        std::vector<size_t> next(count + 1, invalid_index);
        cost[count] = 0;
        for (size_t begin = count; begin-- > 0;) {
            check_cancel();
            const double bottom_z = grid_boundary_z(grid, span_bottom + begin);
            const double target = band_target_height(grid, span_bottom + begin, heights, target_height, variable_target_steps);
            for (size_t end = begin + 1; end <= count; ++end) {
                if ((end - begin) % 256 == 0)
                    check_cancel();
                const double height = grid.print_z[span_bottom + end - 1] - bottom_z;
                if (height > heights.maximum + EPSILON)
                    break;
                if (height < heights.minimum - EPSILON || cost[end] == unreachable)
                    continue;
                if (span_allowed && !span_allowed(span_bottom + begin, span_bottom + end - 1))
                    continue;
                const size_t layers = end - begin;
                size_t penalty = layers > preferred ? layers - preferred : preferred - layers;
                if (target > 0.) {
                    // Compare physical layer heights on variable grids at micron precision.
                    const double microns = std::round(std::abs(height - target) * 1000.);
                    if (microns >= double(unreachable))
                        return locate_band_error(request, error(PlanErrorCode::InvalidHeight, "The layer height is too large."));
                    penalty = size_t(microns);
                }
                if (cost[end] >= unreachable - penalty)
                    return locate_band_error(request, error(PlanErrorCode::InvalidGrid, "The band-planning cost exceeds its index range."));
                const size_t total = cost[end] + penalty;
                const size_t previous_layers = next[begin] == invalid_index ? 0 : next[begin] - begin;
                if (total < cost[begin] || (total == cost[begin] && previous_layers != preferred &&
                    (layers == preferred || layers > previous_layers))) {
                    cost[begin] = total;
                    next[begin] = end;
                }
            }
        }
        if (cost.front() == unreachable) {
            PlanError failure = error(PlanErrorCode::NoLegalBandCover, "");
            failure.message = "No complete band cover for source layers [" + std::to_string(span_bottom) + ", " +
                std::to_string(span_end - 1) + "], Z [" + std::to_string(grid_boundary_z(grid, span_bottom)) + ", " +
                std::to_string(grid_boundary_z(grid, span_end)) + "] within nozzle heights [" +
                std::to_string(heights.minimum) + ", " + std::to_string(heights.maximum) +
                "]. Hard boundaries and material interval ends cannot be crossed.";
            failure.print_z = grid_boundary_z(grid, span_end);
            return locate_band_error(request, std::move(failure));
        }
        for (size_t begin = 0; begin < count;) {
            check_cancel();
            const size_t end = next[begin];
            const size_t bottom = span_bottom + begin;
            const size_t top = span_bottom + end - 1;
            const double bottom_z = grid_boundary_z(grid, bottom);
            const double top_z = grid.print_z[top];
            const size_t band_index = plan.bands.size();
            plan.bands.push_back(LayerBand{bottom, top, ZSpan{bottom_z, top_z, top_z - bottom_z}});
            for (size_t layer = bottom; layer <= top; ++layer)
                plan.band_for_layer[layer - request.bottom_layer] = band_index;
            begin = end;
        }
        span_bottom = span_end;
    }
    check_cancel();
    if (auto failure = validate_band_coverage(grid, request, plan, cuts))
        return *failure;
    check_cancel();
    return plan;
}

LayerBandPlanningResult plan_layer_bands(const LayerGrid &grid, const LayerBandRequest &request,
    const std::function<void()> &cancel, const std::function<bool(size_t, size_t)> &span_allowed)
{
    return plan_bands(grid, request, cancel, span_allowed);
}

std::variant<ObjectBandSchedule, PlanError> ModelPlanning::plan_simplified_object_bands(
    const LayerGrid &grid, const std::vector<NozzleAssignment> &nozzles, double target_height,
    const std::function<void()> &cancel, size_t variable_target_steps)
{
    if (cancel) cancel();
    if (auto issue = validate_layer_grid(grid)) return *issue;
    if (nozzles.empty()) return error(PlanErrorCode::InvalidMapping, "The object has no assigned material.");
    if (!positive_finite(target_height)) return error(PlanErrorCode::InvalidHeight, "The object layer height is invalid.");
    ObjectBandSchedule schedule;
    NozzleAssignment shared = nozzles.front();
    LayerBandRequest whole;
    whole.top_layer = grid.print_z.size() - 1;
    for (const NozzleAssignment &nozzle : nozzles) {
        whole.nozzle = nozzle;
        if (auto issue = validate_band_request(grid, whole)) return *issue;
        if (!schedule.try_emplace(nozzle.filament_id).second)
            return locate_band_error(whole, error(PlanErrorCode::InvalidMapping, "The object schedule repeats a material."));
        shared.heights.minimum = std::max(shared.heights.minimum, nozzle.heights.minimum);
        shared.heights.maximum = std::min(shared.heights.maximum, nozzle.heights.maximum);
    }

    const auto cover = [&](const NozzleAssignment &nozzle, size_t begin, size_t end) {
        LayerBandRequest request {nozzle, begin, end};
        const double target = std::clamp(target_height, nozzle.heights.minimum, nozzle.heights.maximum);
        const double first = grid.print_z.front() - grid.bottom_z;
        // Keep the authored bed layer whenever this tool can deposit it.
        const bool pin_first = begin == 0 && same(grid.bottom_z, 0.) &&
            first >= nozzle.heights.minimum - EPSILON && first <= nozzle.heights.maximum + EPSILON;
        return plan_bands(grid, request, cancel,
            [pin_first](size_t bottom, size_t top) { return !pin_first || bottom != 0 || top == 0; }, target, true, variable_target_steps);
    };
    const double first_height = grid.print_z.front() - grid.bottom_z;
    const auto accepts_first = [first_height](const LayerHeightRange &window) {
        return first_height >= window.minimum - EPSILON && first_height <= window.maximum + EPSILON;
    };
    const bool separate_bed = same(grid.bottom_z, 0.) && !accepts_first(shared.heights) &&
        std::any_of(nozzles.begin(), nozzles.end(), [&](const auto &nozzle) { return accepts_first(nozzle.heights); });
    size_t begin = 0;
    for (size_t cut : band_request_cuts(grid, whole)) {
        if (cancel) cancel();
        if (valid_range(shared.heights) && (begin != 0 || !separate_bed)) {
            auto common = cover(shared, begin, cut - 1);
            if (auto *plan = std::get_if<LayerBandPlan>(&common)) {
                for (auto &entry : schedule)
                    entry.second.insert(entry.second.end(), plan->bands.begin(), plan->bands.end());
                begin = cut;
                continue;
            }
            if (const auto &issue = std::get<PlanError>(common); issue.code != PlanErrorCode::NoLegalBandCover)
                return issue;
        }
        for (const NozzleAssignment &nozzle : nozzles) {
            auto local = cover(nozzle, begin, cut - 1);
            auto &bands = schedule.at(nozzle.filament_id);
            if (auto *plan = std::get_if<LayerBandPlan>(&local)) {
                bands.insert(bands.end(), plan->bands.begin(), plan->bands.end());
                continue;
            }
            if (const auto &issue = std::get<PlanError>(local); issue.code != PlanErrorCode::NoLegalBandCover)
                return issue;
            // A short remainder may be empty for this tool. Keep legal bands
            // and leave uncovered cells to the existing geometric residual planner.
            for (size_t bottom = begin; bottom < cut;) {
                if (cancel) cancel();
                const double z = grid_boundary_z(grid, bottom);
                const double target = band_target_height(grid, bottom, nozzle.heights, target_height, variable_target_steps);
                size_t best_end = bottom;
                double best_distance = std::numeric_limits<double>::max();
                for (size_t end = bottom + 1; end <= cut; ++end) {
                    const double height = grid_boundary_z(grid, end) - z;
                    if (height > nozzle.heights.maximum + EPSILON) {
                        if (is_direct_grid_layer(nozzle, {bottom, end - 1, {z, z + height, height}}))
                            best_end = end;
                        break;
                    }
                    if (height < nozzle.heights.minimum - EPSILON) continue;
                    const double distance = std::abs(height - target);
                    if (distance < best_distance) { best_end = end; best_distance = distance; }
                    if (bottom == 0 && same(grid.bottom_z, 0.) && end == 1) break;
                }
                if (best_end == bottom) { ++bottom; continue; }
                const double top_z = grid_boundary_z(grid, best_end);
                bands.push_back({bottom, best_end - 1, {z, top_z, top_z - z}});
                bottom = best_end;
            }
        }
        begin = cut;
    }
    return schedule;
}

} // namespace MultiDiameter
} // namespace Slic3r
