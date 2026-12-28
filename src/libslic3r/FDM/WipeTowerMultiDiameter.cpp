#include "WipeTowerMultiDiameterSupport.hpp"
#include "WipeTowerWidth.hpp"

#include "../ClipperUtils.hpp"
#include "../libslic3r.h"

#include <boost/log/trivial.hpp>

#include <algorithm>
#include <cmath>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <string_view>
#include <type_traits>
#include <tuple>
#include <utility>

namespace Slic3r::MultiDiameter {
namespace {

// Process-local equality key. Keep exact numeric values and field separators
// without invoking iostream formatting for every coordinate in every trial.
struct TowerSignatureWriter {
    std::string bytes;

    TowerSignatureWriter &operator<<(std::string_view text) { bytes.append(text); return *this; }
    TowerSignatureWriter &operator<<(char ch) { bytes.push_back(ch); return *this; }

    template<class T, std::enable_if_t<std::is_integral_v<T>, int> = 0>
    TowerSignatureWriter &operator<<(T value)
    {
        append_integer(+value, 10); // Promote bool and narrow integer types.
        return *this;
    }

    TowerSignatureWriter &operator<<(double value)
    {
        static_assert(sizeof(value) == sizeof(uint64_t) && std::numeric_limits<double>::is_iec559);
        uint64_t bits;
        std::memcpy(&bits, &value, sizeof(bits));
        append_integer(bits, 16);
        return *this;
    }

private:
    template<class T> void append_integer(T value, int base)
    {
        char buffer[std::numeric_limits<T>::digits10 + 3];
        const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value, base);
        bytes.append(buffer, result.ptr);
    }
};

bool positive(double value) { return std::isfinite(value) && value > 0.; }

void check_cancel(const std::function<void()> &cancel)
{
    if (cancel)
        cancel();
}

PlanError reported_failure(const PlanError &failure)
{
    BOOST_LOG_TRIVIAL(warning) << "[K3 tower plan] stage=failed code=" << int(failure.code)
        << " id=" << failure.task_id << " filament=" << failure.filament_id.value_or(invalid_tool)
        << " z=" << failure.print_z.value_or(-1.) << " cause=" << failure.message;
    return failure;
}

ValidationResult validate_input(const TowerPlanningInput &input,
    const std::function<void()> &cancel)
{
    if (auto failure = validate_plan_stamp(input.stamp, input.stamp))
        return failure;
    const TowerLayout &layout = input.layout;
    if (!std::isfinite(layout.origin.x()) || !std::isfinite(layout.origin.y()) ||
        !std::isfinite(layout.rotation_degrees) || !positive(layout.width) ||
        ((layout.automatic_width || layout.configured_width != 0.) && !positive(layout.configured_width)) ||
        (!layout.automatic_width && layout.configured_width != 0. && layout.configured_width != layout.width) ||
        !positive(layout.minimum_slot_depth) || !positive(layout.maximum_depth) ||
        layout.minimum_slot_depth > layout.maximum_depth ||
        !layout.purge.valid() || !std::isfinite(layout.brim_width) || layout.brim_width < -1. || layout.brim_width > 100. ||
        (layout.corner_rib_length && (!std::isfinite(*layout.corner_rib_length) || *layout.corner_rib_length < 0.)) ||
        !std::isfinite(layout.slot_gap) || layout.slot_gap < 0. ||
        layout.max_slots_per_group == 0 || layout.max_slots_per_group > 16 ||
        layout.max_layout_attempts == 0 || layout.max_bands == 0 || layout.max_path_points == 0 ||
        layout.max_bands > std::numeric_limits<size_t>::max() / 4 ||
        layout.max_path_points > std::numeric_limits<size_t>::max() / 4)
        return TowerPlanning::error(PlanErrorCode::InvalidBand, "Tower layout dimensions or planning limits are invalid.");
    const double coordinate_limit = double(std::numeric_limits<coord_t>::max() / 2) * SCALING_FACTOR;
    const double extent = std::max(std::abs(layout.origin.x()), std::abs(layout.origin.y())) +
        layout.width + layout.maximum_depth + (layout.brim_width < 0. ? 8. : layout.brim_width) +
        (layout.corner_rib_length ? std::max(2., *layout.corner_rib_length) : 0.);
    if (!positive(SCALING_FACTOR) || !std::isfinite(extent) || extent >= coordinate_limit ||
        std::abs(layout.rotation_degrees) > std::numeric_limits<double>::max() / PI)
        return TowerPlanning::error(PlanErrorCode::InvalidBand, "Tower placement exceeds the scaled-coordinate range.");

    std::set<unsigned> filaments;
    std::map<unsigned, const NozzleAssignment *> physical_nozzles;
    for (const TowerMaterial &entry : input.materials) {
        check_cancel(cancel);
        const NozzleAssignment &nozzle = entry.nozzle;
        if (nozzle.filament_id == invalid_tool || nozzle.physical_nozzle_id == invalid_tool ||
            !filaments.insert(nozzle.filament_id).second)
            return TowerPlanning::error(PlanErrorCode::InvalidMapping,
                "Tower materials must have unique, resolved filament and physical-nozzle identities.", 0, nozzle.filament_id);
        if (!positive(nozzle.diameter) || !positive(nozzle.heights.minimum) ||
            !positive(nozzle.heights.maximum) || nozzle.heights.minimum > nozzle.heights.maximum ||
            !positive(entry.line_width) || !positive(entry.preferred_height) ||
            !positive(entry.extrusion_multiplier) || entry.adhesion_category < 0 ||
            entry.preferred_height < nozzle.heights.minimum - EPSILON ||
            entry.preferred_height > nozzle.heights.maximum + EPSILON ||
            entry.line_width <= nozzle.heights.maximum * (1. - PI / 4.) ||
            entry.line_width >= coordinate_limit || nozzle.diameter > std::numeric_limits<float>::max() ||
            nozzle.heights.maximum > std::numeric_limits<float>::max())
            return TowerPlanning::error(PlanErrorCode::InvalidNozzle,
                "Tower material dimensions, height window or extrusion multiplier are invalid.", 0, nozzle.filament_id);
        const auto inserted = physical_nozzles.emplace(nozzle.physical_nozzle_id, &nozzle);
        if (!inserted.second && (inserted.first->second->diameter != nozzle.diameter ||
            inserted.first->second->heights.minimum != nozzle.heights.minimum ||
            inserted.first->second->heights.maximum != nozzle.heights.maximum))
            return TowerPlanning::error(PlanErrorCode::InvalidMapping,
                "One physical tower nozzle has conflicting diameter or height identities.", 0, nozzle.filament_id);
    }

    for (const auto &[nozzle, height] : input.bed_layer_heights)
        if (!physical_nozzles.count(nozzle) || !positive(height))
            return TowerPlanning::error(PlanErrorCode::InvalidHeight, "Tower bed-layer reference has an unknown nozzle or invalid height.");
    if (auto failure = TowerPlanning::validate_shell_options(input)) return failure;
    if (input.independent_mixed_walls &&
        (!input.common_shell || input.shell_adhesion_category < 0 || input.wall_filament != invalid_tool))
        return TowerPlanning::error(PlanErrorCode::InvalidMapping,
            "An independent mixed tower fallback requires an automatic common wall with a selected shell category.");
    if (input.wall_filament != invalid_tool) {
        const TowerMaterial *wall = TowerPlanning::material(input, input.wall_filament);
        if (!wall || (input.common_shell && input.shell_adhesion_category >= 0 &&
                      wall->adhesion_category != input.shell_adhesion_category))
            return TowerPlanning::error(PlanErrorCode::InvalidMapping,
                "Fixed tower wall material is unresolved or incompatible with the selected shell category.", 0, input.wall_filament);
    }
    std::map<PlanId, const TowerAnchor *> anchors;
    double previous_z = 0.;
    int previous_phase = 0;
    for (const TowerAnchor &anchor : input.anchors) {
        check_cancel(cancel);
        if (anchor.event_id == 0 || !anchors.emplace(anchor.event_id, &anchor).second)
            return TowerPlanning::error(PlanErrorCode::DuplicateId, "Tower anchors have a missing or duplicate identity.", anchor.event_id);
        if (!positive(anchor.execution_z()) || !std::isfinite(anchor.print_z) || anchor.print_z < previous_z)
            return TowerPlanning::error(PlanErrorCode::InvalidEvent,
                "The immutable tower anchor sequence must have finite, nondecreasing positive Z.", anchor.event_id,
                anchor.filament_id, anchor.print_z);
        if (!TowerPlanning::material(input, anchor.filament_id))
            return TowerPlanning::error(PlanErrorCode::InvalidMapping,
                "A tower anchor refers to an unresolved material.", anchor.event_id, anchor.filament_id, anchor.print_z);
        const int phase = anchor.kind == TowerAnchorKind::Priming ? 0 : anchor.kind == TowerAnchorKind::Source ? 1 :
            anchor.kind == TowerAnchorKind::Finish ? 2 : -1;
        if (phase < previous_phase)
            return TowerPlanning::error(PlanErrorCode::InvalidEvent, "Tower priming/source/finish anchors are out of lifecycle order.", anchor.event_id);
        previous_phase = phase;
        previous_z = anchor.print_z;
    }

    if (!input.enabled && (!input.demands.empty() || !input.auxiliary_demands.empty()))
        return TowerPlanning::error(PlanErrorCode::UnsupportedMode, "A disabled tower cannot satisfy a positive tower purge demand.");
    if (input.demands.empty() && !input.auxiliary_demands.empty())
        return TowerPlanning::error(PlanErrorCode::InvalidReference,
            "Auxiliary tower purge feedback requires an existing primary tower structure.");
    if (!input.demands.empty() && input.bed_area.empty())
        return TowerPlanning::error(PlanErrorCode::InvalidBand, "Tower planning requires a nonempty usable bed area.");
    if (input.demands.size() > input.layout.max_bands ||
        input.auxiliary_demands.size() > input.layout.max_bands - input.demands.size())
        return TowerPlanning::order_error(TowerOrderFailure::Capacity, PlanErrorCode::InvalidBand,
            "Tower purge demands exceed the band budget.");
    std::set<PlanId> demand_ids;
    std::map<PlanId, unsigned> transactions;
    for (const TowerPurgeDemand &demand : input.demands) {
        check_cancel(cancel);
        if (demand.id == 0 || !demand_ids.insert(demand.id).second)
            return TowerPlanning::error(PlanErrorCode::DuplicateId, "Tower purge demands have a missing or duplicate identity.", demand.id);
        const auto anchor = anchors.find(demand.before_event_id);
        if (anchor == anchors.end() || anchor->second->filament_id != demand.filament_id)
            return TowerPlanning::error(PlanErrorCode::InvalidReference,
                "Tower purge demand does not match its destination anchor and material.", demand.id, demand.filament_id);
        if (demand.transaction_id == 0 || !std::isfinite(demand.required_volume) || demand.required_volume < 0. ||
            (demand.required_volume == 0. && anchor->second->kind != TowerAnchorKind::Source))
            return TowerPlanning::error(PlanErrorCode::InvalidTransaction,
                "Tower demands require a transaction identity and a finite net purge budget. Only a source anchor may retain structure with zero purge.",
                demand.id, demand.filament_id, anchor->second->print_z);
        const auto inserted = transactions.emplace(demand.transaction_id, demand.filament_id);
        if (!inserted.second && inserted.first->second != demand.filament_id)
            return TowerPlanning::error(PlanErrorCode::InvalidTransaction,
                "Segments of one tower transaction must share its target material.", demand.id, demand.filament_id);
    }
    std::set<PlanId> auxiliary_targets;
    for (const TowerAuxiliaryPurgeDemand &demand : input.auxiliary_demands) {
        check_cancel(cancel);
        const TowerBandReference &target = demand.target;
        if (demand.id == 0 || !demand_ids.insert(demand.id).second)
            return TowerPlanning::error(PlanErrorCode::DuplicateId,
                "Primary and auxiliary tower purge demands must have unique nonzero identities.", demand.id);
        if (target.band_id == 0 || !auxiliary_targets.insert(target.band_id).second)
            return TowerPlanning::error(PlanErrorCode::DuplicateId,
                "Auxiliary tower purge feedback must name each structural band only once.", demand.id, target.filament_id);
        const TowerMaterial *spec = TowerPlanning::material(input, target.filament_id);
        const bool shell_wall = input.fixed_shell && target.kind == TowerBandKind::OuterWall;
        if (!spec || (!shell_wall && target.adhesion_category != spec->adhesion_category) ||
            !positive(target.nozzle_diameter) ||
            (target.kind == TowerBandKind::Interior && target.nozzle_diameter != spec->nozzle.diameter) ||
            target.lane >= input.layout.max_slots_per_group ||
            (target.kind != TowerBandKind::Interior && target.kind != TowerBandKind::OuterWall))
            return TowerPlanning::error(PlanErrorCode::InvalidReference,
                "Auxiliary tower purge feedback has an unresolved material or invalid structural group.", demand.id, target.filament_id);
        if (auto failure = validate_z_span(target.span))
            return failure;
        if (target.span.height + EPSILON < spec->nozzle.heights.minimum ||
            target.span.height > spec->nozzle.heights.maximum + EPSILON)
            return TowerPlanning::error(PlanErrorCode::InvalidHeight,
                "Auxiliary tower purge feedback is outside its target nozzle height window.",
                demand.id, target.filament_id, target.span.top_z);
        if (demand.transaction_id == 0 || !positive(demand.required_volume))
            return TowerPlanning::error(PlanErrorCode::InvalidTransaction,
                "Auxiliary tower purge feedback requires a transaction and positive net budget.",
                demand.id, target.filament_id, target.span.top_z);
        const auto inserted = transactions.emplace(demand.transaction_id, target.filament_id);
        if (!inserted.second && inserted.first->second != target.filament_id)
            return TowerPlanning::error(PlanErrorCode::InvalidTransaction,
                "Primary and auxiliary segments of a tower transaction disagree on its target material.",
                demand.id, target.filament_id, target.span.top_z);
    }
    for (const TowerObstacle &obstacle : input.obstacles) {
        check_cancel(cancel);
        if (obstacle.area.empty())
            return TowerPlanning::error(PlanErrorCode::InvalidBand, "A tower obstacle has no geometry.");
        if (auto failure = validate_z_span(obstacle.span))
            return failure;
    }
    return std::nullopt;
}

// Continuous-height partition, independent of the model's fine grid. Keep
// preferred lower bands while leaving a feasible min/max cover for the tail.
bool cover_span(double bottom, double top, const TowerMaterial &material, size_t limit,
    std::vector<ZSpan> &result, const std::function<void()> &cancel)
{
    result.clear();
    const double height = top - bottom;
    const double minimum = material.nozzle.heights.minimum;
    const double maximum = material.nozzle.heights.maximum;
    if (!positive(height) || height + EPSILON < minimum || limit == 0)
        return false;
    const double least = std::max(1., std::ceil((height - EPSILON) / maximum));
    const double most = std::floor((height + EPSILON) / minimum);
    if (!std::isfinite(least) || least > most || least > double(limit))
        return false;
    const double preferred = std::clamp(material.preferred_height, minimum, maximum);
    const double ideal = std::round(height / preferred);
    const size_t count = size_t(std::clamp(ideal, least, std::min(most, double(limit))));
    result.reserve(count);
    double surface = bottom;
    for (size_t i = 0; i < count; ++i) {
        check_cancel(cancel);
        const double remaining = top - surface;
        const size_t after = count - i - 1;
        const double low = std::max(minimum, remaining - double(after) * maximum);
        const double high = std::min(maximum, remaining - double(after) * minimum);
        if (low > high + EPSILON)
            return false;
        const double band_height = after == 0 ? remaining : std::max(low, std::min(preferred, high));
        const double next = after == 0 ? top : surface + band_height;
        const double actual = next - surface;
        if (!positive(actual) || actual + EPSILON < minimum || actual > maximum + EPSILON)
            return false;
        result.push_back(ZSpan{surface, next, actual});
        surface = next;
    }
    return true;
}

PlanId first_structure_event(const TowerPlanningInput &input, double z)
{
    const auto found = TowerPlanning::first_structure_anchor(input, z);
    return found == input.anchors.end() ? 0 : found->event_id;
}

// Exact source Z and first real use of each material. A relocated structural
// boundary can join that actual material visit without extending the Z ladder.
using SourceVisits = std::map<unsigned, std::map<double, PlanId>>;

PlanId structure_anchor(const TowerPlanningInput &input, const SourceVisits &visits, unsigned filament, double z)
{
    const auto material = visits.find(filament);
    if (material != visits.end()) {
        const auto at_z = material->second.find(z);
        if (at_z != material->second.end()) return at_z->second;
    }
    return first_structure_event(input, z);
}

void align_structure_to_source(const TowerPlanningInput &input, const SourceVisits &visits,
    const TowerMaterial &material, std::vector<ZSpan> &spans)
{
    const auto source = visits.find(material.nozzle.filament_id);
    if (source == visits.end()) return;
    double minimum = material.nozzle.heights.minimum, maximum = material.nozzle.heights.maximum;
    if (input.wall_filament != invalid_tool &&
        (input.shell_adhesion_category < 0 || material.adhesion_category == input.shell_adhesion_category)) {
        // Preserve a common wall ladder when the fixed wall uses a different nozzle.
        const auto &wall = TowerPlanning::material(input, input.wall_filament)->nozzle.heights;
        minimum = std::max(minimum, wall.minimum);
        maximum = std::min(maximum, wall.maximum);
    }
    // Both neighbours must be structure. The last span is a primary
    // reservation: keep its bottom, top and capacity exactly as allocated.
    for (size_t i = 0; i + 2 < spans.size(); ++i) {
        ZSpan &lower = spans[i], &upper = spans[i + 1];
        if (lower.bottom_z == 0.) continue; // Preserve the original bed-facing band.
        const auto occupied = std::lower_bound(input.anchors.begin(), input.anchors.end(), lower.top_z - EPSILON,
            [](const TowerAnchor &anchor, double z) { return anchor.print_z < z; });
        if (occupied != input.anchors.end() && occupied->print_z <= lower.top_z + EPSILON) continue;
        const double low = std::max(lower.bottom_z + minimum, upper.top_z - maximum);
        const double high = std::min(lower.bottom_z + maximum, upper.top_z - minimum);
        const auto first = source->second.lower_bound(low - EPSILON);
        const auto end = source->second.upper_bound(high + EPSILON);
        if (low > high + EPSILON || first == end) continue;
        auto nearest = source->second.lower_bound(std::clamp(lower.top_z, first->first, std::prev(end)->first));
        if (nearest != first) {
            const auto previous = std::prev(nearest);
            if (lower.top_z - previous->first <= nearest->first - lower.top_z)
                nearest = previous;
        }
        lower.top_z = upper.bottom_z = nearest->first;
        lower.height = lower.top_z - lower.bottom_z;
        upper.height = upper.top_z - upper.bottom_z;
    }
}

// Only the structure between fixed levels can move. Keep the bed, each fill
// already carried by a source visit and the entire final purge span intact.
void merge_structure_layers(const TowerPlanningInput &input, const SourceVisits &visits,
    const std::set<PlanId> &purge_anchors, const TowerMaterial &material, std::vector<ZSpan> &spans,
    const std::function<void()> &cancel)
{
    if (spans.size() < 3) return;
    const unsigned filament = material.nozzle.filament_id;
    const auto source = visits.find(filament);
    const auto occupied = [&](double z) {
        if (source == visits.end()) return false;
        const auto it = source->second.lower_bound(z - TowerPlanning::schedule_z_tolerance);
        return it != source->second.end() && it->first <= z + TowerPlanning::schedule_z_tolerance;
    };
    const auto interrupts_source = [&](double z) {
        const auto next = TowerPlanning::first_structure_anchor(input, z);
        if (next == input.anchors.begin() || next == input.anchors.end()) return true;
        // Inserting B into a continuous A run would force an extra purge back to A.
        return next->filament_id != filament && std::prev(next)->filament_id == next->filament_id &&
               !purge_anchors.count(next->event_id);
    };

    const auto &limits = material.nozzle.heights;
    std::vector<ZSpan> merged;
    merged.reserve(spans.size());
    size_t begin = 0;
    for (size_t i = 0; i < spans.size(); ++i) {
        check_cancel(cancel);
        if (i + 1 == spans.size() || spans[i].bottom_z <= EPSILON || occupied(spans[i].top_z)) {
            merged.insert(merged.end(), spans.begin() + begin, spans.begin() + i + 1);
            begin = i + 1;
            continue;
        }

        // Use the shortest interval that can lose one layer. This leaves the
        // original Z grid intact on both sides and bounds the effect of a rejection.
        const size_t count = i - begin;
        const double bottom = spans[begin].bottom_z, top = spans[i].top_z;
        if (!count || top - bottom > count * limits.maximum + EPSILON) continue;
        const size_t saved = merged.size();
        double z = bottom;
        for (size_t step = 1; step <= count; ++step) {
            check_cancel(cancel);
            // Round only the new boundaries to G-code precision and check the actual heights.
            const double next = step == count ? top : std::round((bottom + (top - bottom) * step / count) * 1000.) / 1000.;
            if (next - z < limits.minimum - EPSILON || next - z > limits.maximum + EPSILON ||
                (step < count && interrupts_source(next))) {
                merged.resize(saved);
                merged.push_back(spans[begin++]);
                break;
            }
            merged.push_back({z, next, next - z});
            z = next;
            if (step == count) begin = i + 1;
        }
    }
    spans.swap(merged);
}

struct PurgeColumn {
    size_t lane = invalid_index;
    // A column may cross several model runs before reaching its purge.
    std::vector<bool> source_support;
    bool aligned(size_t i) const { return i < source_support.size() && source_support[i]; }
    std::vector<const TowerPurgeDemand *> visits;
    std::vector<ZSpan> spans;
    std::vector<double> interior_depths;
};

struct GroupDepth {
    double depth = 0.;
    size_t lanes = 0;
    // All lanes have the same X width. This area times that width is the
    // enclosing column volume occupied by dense foundations at all heights.
    double depth_times_height = 0.;

    void add_lane(double lane_depth, double top_z) {
        depth += lane_depth;
        depth_times_height += lane_depth * top_z;
        ++lanes;
    }

    bool improves_on(const GroupDepth &old, double gap) const {
        // The difference is the same if the common trailing gap is included.
        return depth <= old.depth + EPSILON && depth_times_height <= old.depth_times_height + EPSILON &&
            depth + lanes * gap + EPSILON < old.depth + old.lanes * gap;
    }
};

struct GroupColumns {
    std::vector<PurgeColumn> columns;
    std::vector<double> peak_depths;
    std::vector<double> tops;

    GroupDepth cost() const {
        GroupDepth footprint;
        for (size_t i = 0; i < tops.size(); ++i)
            footprint.add_lane(peak_depths[i], tops[i]);
        return footprint;
    }
};

// The group has already won the shared/independent comparison. An isolated
// peak may use a thicker purge slab without changing any lane, visit or top Z.
void reduce_independent_peaks(const TowerPlanningInput &input, const SourceVisits &visits,
    const TowerSlotGroup &group, double interior_width, double wall_width, GroupColumns &layout)
{
    if (!input.compact_structure || layout.tops.size() < 2 ||
        std::any_of(layout.columns.begin(), layout.columns.end(), [](const auto &col) { return col.visits.size() != 1; }))
        return;
    struct Peak { PurgeColumn *column = nullptr; double other_depth; };
    std::vector<Peak> peaks(layout.tops.size(), {nullptr, input.layout.minimum_slot_depth});
    for (auto &col : layout.columns) {
        auto &peak = peaks[col.lane];
        const double depth = 2. * wall_width + col.interior_depths.front();
        if (!peak.column && std::abs(depth - layout.peak_depths[col.lane]) <= EPSILON)
            peak.column = &col;
        else
            peak.other_depth = std::max(peak.other_depth, depth);
        const auto &spec = *TowerPlanning::material(input, col.visits.front()->filament_id);
        for (size_t i = 0; i + 1 < col.spans.size(); ++i)
            peak.other_depth = std::max(peak.other_depth, TowerPlanning::required_slot_depth(spec, input.layout,
                wall_width, interior_width, col.spans[i].height, 0., col.spans[i].bottom_z <= EPSILON));
    }
    for (const auto &peak : peaks) {
        if (!peak.column || peak.column->spans.size() < 2) continue;
        auto &col = *peak.column;
        double &lane_depth = layout.peak_depths[col.lane];
        if (peak.other_depth + EPSILON >= lane_depth) continue; // A second peak fixes the footprint.
        const auto &visit = *col.visits.front();
        // A different fixed wall would have to visit the moved height too.
        if (input.wall_filament != invalid_tool && input.wall_filament != visit.filament_id &&
            (input.shell_adhesion_category < 0 || group.first == input.shell_adhesion_category)) continue;
        const auto source = visits.find(visit.filament_id);
        if (source == visits.end()) continue;
        ZSpan &purge = col.spans.back(), &support = col.spans[col.spans.size() - 2];
        if (support.bottom_z <= EPSILON) continue;
        const auto anchored = std::lower_bound(input.anchors.begin(), input.anchors.end(), support.top_z - EPSILON,
            [](const TowerAnchor &anchor, double z) { return anchor.print_z < z; });
        if (anchored != input.anchors.end() && anchored->print_z <= support.top_z + EPSILON) continue;
        const bool fixed_debt = std::any_of(input.auxiliary_demands.begin(), input.auxiliary_demands.end(),
            [&](const TowerAuxiliaryPurgeDemand &demand) {
                const auto &t = demand.target;
                return t.adhesion_category == group.first && t.nozzle_diameter == group.second && t.lane == col.lane &&
                    (t.span.bottom_z == support.bottom_z && t.span.top_z == support.top_z ||
                     t.span.bottom_z == purge.bottom_z && t.span.top_z == purge.top_z);
            });
        if (fixed_debt) continue;
        const auto &spec = *TowerPlanning::material(input, visit.filament_id);
        const auto &window = spec.nozzle.heights;
        const double low = std::max(support.bottom_z + window.minimum, purge.top_z - window.maximum);
        const double high = std::min(support.bottom_z + window.maximum, purge.top_z - window.minimum);
        double best_depth = lane_depth, best_purge_depth = 0., boundary = support.top_z;
        // Closest previous actual use wins ties. No new material visit or
        // tower-only Z is needed; both bands keep their original material.
        auto it = source->second.lower_bound(support.top_z - EPSILON);
        while (it != source->second.begin()) {
            const double z = (--it)->first;
            if (z < low - EPSILON) break;
            if (z > high + EPSILON) continue;
            const double demand_depth = TowerPlanning::required_slot_depth(spec, input.layout, wall_width,
                interior_width, purge.top_z - z, visit.required_volume, z <= EPSILON);
            const double support_depth = TowerPlanning::required_slot_depth(spec, input.layout, wall_width,
                interior_width, z - support.bottom_z, 0., support.bottom_z <= EPSILON);
            const double depth = std::max({peak.other_depth, support_depth, demand_depth});
            if (depth + EPSILON < best_depth) {
                best_depth = depth;
                best_purge_depth = demand_depth;
                boundary = z;
            }
        }
        if (!best_purge_depth) continue;
        support.top_z = purge.bottom_z = boundary;
        support.height = boundary - support.bottom_z;
        purge.height = purge.top_z - boundary;
        col.interior_depths.front() = best_purge_depth - 2. * wall_width;
        // The lane top and every other lane are unchanged: lowering this one
        // peak reduces both total depth and height-weighted group cost.
        lane_depth = best_depth;
    }
}

// Reserve the thickest common legal purge slab. The space below it must
// still admit a continuous legal cover in the supporting material.
bool cover_shared_span(double bottom, double top, const TowerMaterial &support, double minimum,
    double maximum, size_t limit, std::vector<ZSpan> &spans, const std::function<void()> &cancel)
{
    const double height = top - bottom;
    if (limit == 0 || minimum > maximum || height + EPSILON < minimum)
        return false;
    if (height <= maximum + EPSILON) {
        spans = {{bottom, top, height}};
        return true;
    }
    const auto &window = support.nozzle.heights;
    const double below = std::max(1., std::ceil((height - maximum - EPSILON) / window.maximum));
    const double purge_height = std::min(maximum, height - below * window.minimum);
    if (below >= double(limit) || purge_height + EPSILON < minimum)
        return false;
    const double split = top - purge_height;
    if (!cover_span(bottom, split, support, limit - 1, spans, cancel))
        return false;
    spans.push_back({split, top, top - split});
    return true;
}

bool cover_tower_span(const TowerPlanningInput &input, double bottom, double top, const TowerMaterial &material,
    const LayerHeightRange &purge, bool shared, size_t limit, std::vector<ZSpan> &spans, const std::function<void()> &cancel)
{
    const auto cover_above = [&](double surface, size_t available, std::vector<ZSpan> &result) {
        return shared ? cover_shared_span(surface, top, material, purge.minimum, purge.maximum, available, result, cancel) :
                        cover_span(surface, top, material, available, result, cancel);
    };
    if (!cover_above(bottom, limit, spans))
        return false;
    if (bottom != 0. || spans.size() == 1)
        return true;

    const auto &window = material.nozzle.heights;
    const auto bed = input.bed_layer_heights.find(material.nozzle.physical_nozzle_id);
    const double target = std::clamp(bed == input.bed_layer_heights.end() ? material.preferred_height : bed->second,
                                     window.minimum, window.maximum);
    if (spans.front().height == target)
        return true;
    // With n structural layers between the bed and the purge, their combined
    // height plus the purge window bounds the legal thickness of the bed layer.
    const double first_count = std::max(0., std::ceil((top - window.maximum - purge.maximum - EPSILON) / window.maximum));
    if (first_count > double(limit - 2))
        return true;
    double best = spans.front().height;
    double distance = std::abs(best - target);
    for (size_t n = size_t(first_count); n <= limit - 2; ++n) {
        const double low = std::max(window.minimum, top - purge.maximum - n * window.maximum);
        const double high = std::min(window.maximum, top - purge.minimum - n * window.minimum);
        if (low <= high + EPSILON) {
            const double candidate = std::max(low, std::min(target, high));
            if (std::abs(candidate - target) < distance) {
                best = candidate;
                distance = std::abs(candidate - target);
            }
        }
        // More intermediate layers can only move this interval down.
        if (low <= target)
            break;
    }
    if (best != spans.front().height) {
        std::vector<ZSpan> upper;
        if (cover_above(best, limit - 1, upper)) {
            spans = std::move(upper);
            spans.insert(spans.begin(), {0., best, best});
        }
    }
    return true;
}

struct WallSpan { ZSpan span; unsigned filament; PlanId before_event; };

ValidationResult fixed_shell_spans(const TowerPlanningInput &input, const MultiDiameterTowerPlan &plan,
    const TowerMaterial &owner, double top, const SourceVisits &source_visits, std::vector<WallSpan> &walls,
    const std::function<void()> &cancel)
{
    const size_t limit = input.layout.max_bands - plan.bands.size();
    std::map<double, const TowerBand *> visits;
    std::set<double> levels;
    for (const TowerBand &band : plan.bands) {
        check_cancel(cancel);
        if (band.kind != TowerBandKind::Interior) continue;
        if (input.per_layer_shell || band.slot == plan.shell_slot ||
            (input.source_aligned_support && band.filament_id == owner.nozzle.filament_id))
            levels.insert(band.span.top_z);
        const TowerMaterial &visitor = *TowerPlanning::material(input, band.filament_id);
        if (visitor.nozzle.filament_id != owner.nozzle.filament_id &&
            (input.wall_filament != invalid_tool || visitor.adhesion_category != owner.adhesion_category ||
             visitor.nozzle.diameter != owner.nozzle.diameter || visitor.line_width != owner.line_width))
            continue;
        auto [it, added] = visits.emplace(band.span.top_z, &band);
        if (!added && band.filament_id == owner.nozzle.filament_id &&
            it->second->filament_id != owner.nozzle.filament_id) it->second = &band;
    }
    levels.insert(top);
    const auto append = [&](const ZSpan &span) {
        const auto visit = visits.find(span.top_z);
        if (visit != visits.end()) {
            const TowerBand &band = *visit->second;
            const auto &nozzle = TowerPlanning::material(input, band.filament_id)->nozzle;
            if (!validate_height_policy(span, nozzle, ModelHeightPolicy::Normal, std::nullopt)) {
                walls.push_back({span, band.filament_id, band.before_event_id});
                return true;
            }
        }
        if (validate_height_policy(span, owner.nozzle, ModelHeightPolicy::Normal, std::nullopt)) return false;
        walls.push_back({span, owner.nozzle.filament_id, structure_anchor(input, source_visits, owner.nozzle.filament_id, span.top_z)});
        return true;
    };
    const auto cover = [&](double bottom, double end) {
        std::vector<ZSpan> spans;
        if (!cover_tower_span(input, bottom, end, owner, owner.nozzle.heights, false, limit - walls.size(), spans, cancel))
            return false;
        for (const ZSpan &span : spans)
            if (!append(span)) return false;
        return true;
    };
    double previous = 0.;
    for (auto it = levels.begin(); it != levels.end(); ++it) {
        check_cancel(cancel);
        const double z = *it;
        // Adjacent lanes may compute the same physical top with different floating-point arithmetic.
        if (std::next(it) != levels.end() && *std::next(it) <= z + EPSILON) continue;
        if (walls.size() < limit && (append({previous, z, z - previous}) || cover(previous, z))) {
            previous = z;
            continue;
        }
        // A compressed wall may choose its own complete nozzle-height ladder. The
        // per-layer fallback must visit every actual interior top, even if that fails.
        if (!input.per_layer_shell) {
            walls.clear();
            if (cover(0., top)) return {};
        }
        return TowerPlanning::error(PlanErrorCode::NoLegalBandCover,
            "The fixed tower perimeter cannot cover the required heights with its selected material.",
            0, owner.nozzle.filament_id, z);
    }
    return {};
}

// Split only the structural part of a column. Use the actual source Zs in
// each selected run and solve the intervening gaps with the native nozzle.
ValidationResult align_support_to_runs(const TowerPlanningInput &input, const std::vector<TowerPlanning::SourceSupportRun> &runs,
    const TowerMaterial &native, const SourceVisits &visits, const TowerPurgeDemand &owner,
    PurgeColumn &column, size_t limit, const std::function<void()> &cancel)
{
    const auto &anchors = input.anchors;
    double z = column.spans.front().bottom_z;
    const double top = column.spans.back().top_z;
    auto run = std::lower_bound(runs.begin(), runs.end(), z + EPSILON, [&](const auto &r, double height) {
        return anchors[r.last].print_z < height;
    });
    if (run == runs.end() || anchors[run->first].print_z >= top - EPSILON) return {};

    const auto &support = *TowerPlanning::material(input, input.shell_filament);
    std::vector<ZSpan> spans;
    const auto fill = [&](double end) {
        if (std::abs(end - z) <= EPSILON) return true;
        std::vector<ZSpan> gap;
        if (end < z || !cover_tower_span(input, z, end, native, native.nozzle.heights, false, limit - spans.size(), gap, cancel))
            return false;
        // Before a run there is no terminal purge. Spread a thin remainder
        // over unanchored structure, keeping the bed layer and any native
        // model visits intact. A short last band can otherwise set the peak
        // depth when residency feedback assigns it a purge.
        const size_t first = z == 0. ? 1 : 0;
        const auto source = visits.find(native.nozzle.filament_id);
        if (end < top - EPSILON && gap.size() > first + 1 && gap.back().height + EPSILON < native.preferred_height &&
            (source == visits.end() || source->second.lower_bound(z + EPSILON) == source->second.upper_bound(end + EPSILON))) {
            const double start = gap[first].bottom_z;
            const double height = (end - start) / double(gap.size() - first);
            double bottom = start;
            for (size_t i = first; i < gap.size(); ++i) {
                check_cancel(cancel);
                const double next = i + 1 == gap.size() ? end : start + height * double(i + 1 - first);
                gap[i] = {bottom, next, next - bottom};
                bottom = next;
            }
        } else {
            align_structure_to_source(input, visits, native, gap);
        }
        spans.insert(spans.end(), gap.begin(), gap.end());
        z = end;
        return true;
    };
    bool terminal = false;
    for (; run != runs.end() && anchors[run->first].print_z < top - EPSILON; ++run) {
        check_cancel(cancel);
        const double begin = anchors[run->first].print_z;
        if (anchors[run->last].print_z >= top - EPSILON || !fill(begin))
            return TowerPlanning::error(PlanErrorCode::NoLegalBandCover, "Tower support cannot reach its model interval.");
        column.source_support.resize(spans.size(), false);
        for (size_t i = run->first + 1; i <= run->last; ++i) {
            check_cancel(cancel);
            const double next = anchors[i].print_z;
            if (next == z) continue;
            const ZSpan span{z, next, next - z};
            if (auto error = validate_height_policy(span, support.nozzle, ModelHeightPolicy::Normal, std::nullopt)) return error;
            if (spans.size() + 1 >= limit)
                return TowerPlanning::error(PlanErrorCode::InvalidBand, "Tower support exceeds the band limit.");
            spans.push_back(span);
            column.source_support.push_back(true);
            z = next;
        }
        terminal = owner.before_event_id == anchors[run->last + 1].event_id;
    }
    // The first purge after a run must land directly on its last model Z.
    const size_t before = spans.size();
    if (!fill(top) || (terminal && spans.size() != before + 1))
        return TowerPlanning::error(PlanErrorCode::NoLegalBandCover, "Tower support cannot join the next purge.");
    column.spans = std::move(spans);
    return {};
}

// Plan one adhesion/diameter group across all heights before comparing lane
// peaks. A shared peak at the wrong height could cost more than separate lanes.
std::variant<GroupColumns, PlanError> allocate_group(const TowerPlanningInput &input,
    const std::map<PlanId, size_t> &anchor_indices, const std::vector<const TowerPurgeDemand *> &demands,
    double interior_width, double wall_width, bool share, const SourceVisits &source_visits,
    const std::vector<TowerPlanning::SourceSupportRun> &support_runs, const std::function<void()> &cancel)
{
    GroupColumns result;
    auto &tops = result.tops;
    size_t remaining = input.layout.max_bands;
    const auto z_of = [&](const TowerPurgeDemand *d) { return input.anchors[anchor_indices.at(d->before_event_id)].print_z; };
    for (size_t first = 0; first < demands.size();) {
        check_cancel(cancel);
        const TowerPurgeDemand &owner = *demands[first];
        const TowerMaterial &material = *TowerPlanning::material(input, owner.filament_id);
        const double z = z_of(&owner);
        size_t end = first + 1;
        double minimum = material.nozzle.heights.minimum, maximum = material.nozzle.heights.maximum;
        while (share && end < demands.size() && z_of(demands[end]) == z) {
            const auto &window = TowerPlanning::material(input, demands[end]->filament_id)->nozzle.heights;
            minimum = std::max(minimum, window.minimum);
            maximum = std::min(maximum, window.maximum);
            ++end;
        }
        const size_t extra_segments = end - first - 1;
        if (extra_segments >= remaining)
            return TowerPlanning::order_error(TowerOrderFailure::Capacity, PlanErrorCode::NoLegalBandCover,
                "Tower interior exceeds the band limit.", owner.id, owner.filament_id, z);
        const auto cover = [&](double from, std::vector<ZSpan> &spans) {
            return cover_tower_span(input, from, z, material, {minimum, maximum}, extra_segments != 0,
                                    remaining - extra_segments, spans, cancel);
        };
        PurgeColumn column;
        for (size_t lane = 0; lane < tops.size(); ++lane) {
            if (column.lane != invalid_index && tops[lane] <= tops[column.lane])
                continue;
            std::vector<ZSpan> candidate;
            if (cover(tops[lane], candidate)) {
                column.lane = lane;
                column.spans = std::move(candidate);
            }
        }
        if (column.lane == invalid_index) {
            const bool new_lane_reaches_anchor = cover(0., column.spans);
            if (!new_lane_reaches_anchor || tops.size() >= input.layout.max_slots_per_group)
                return TowerPlanning::order_error(new_lane_reaches_anchor ? TowerOrderFailure::Capacity : TowerOrderFailure::None,
                    PlanErrorCode::NoLegalBandCover,
                    "No tower lane can reach the purge height with legal bands within the configured limits.",
                    owner.id, owner.filament_id, z);
            column.lane = tops.size();
            tops.push_back(0.);
            result.peak_depths.push_back(input.layout.minimum_slot_depth);
        }
        align_structure_to_source(input, source_visits, material, column.spans);
        if (!support_runs.empty())
            if (auto error = align_support_to_runs(input, support_runs, material, source_visits, owner, column,
                                                   remaining - extra_segments, cancel)) return *error;
        const auto &support = column.source_support.empty() ? material : *TowerPlanning::material(input, input.shell_filament);
        remaining -= column.spans.size() + extra_segments;
        tops[column.lane] = z;
        double &peak = result.peak_depths[column.lane];
        for (size_t i = 0; i + 1 < column.spans.size(); ++i) {
            const bool aligned = column.aligned(i);
            const double depth = TowerPlanning::required_slot_depth(aligned ? support : material, input.layout, wall_width,
                aligned ? support.line_width : interior_width, column.spans[i].height, 0., column.spans[i].bottom_z <= EPSILON);
            if (!positive(depth))
                return TowerPlanning::error(PlanErrorCode::InvalidBand, "Tower support line has no finite capacity.",
                    owner.id, owner.filament_id, z);
            peak = std::max(peak, depth);
        }
        double depth = 2. * wall_width;
        for (size_t i = first; i < end; ++i) {
            const TowerPurgeDemand &visit = *demands[i];
            const TowerMaterial &spec = *TowerPlanning::material(input, visit.filament_id);
            const double segment = TowerPlanning::required_slot_depth(spec, input.layout, wall_width,
                interior_width, column.spans.back().height, visit.required_volume, column.spans.back().bottom_z <= EPSILON) - 2. * wall_width;
            if (!positive(segment))
                return TowerPlanning::error(PlanErrorCode::InvalidBand, "Tower purge line has no finite capacity.",
                    visit.id, visit.filament_id, z);
            column.visits.push_back(&visit);
            column.interior_depths.push_back(segment);
            depth += segment;
        }
        peak = std::max(peak, depth);
        result.columns.push_back(std::move(column));
        first = end;
    }
    return result;
}

ValidationResult place_slots(const TowerPlanningInput &input, MultiDiameterTowerPlan &plan)
{
    double y = 0.;
    for (TowerSlot &slot : plan.slots) {
        const double depth = slot.maximum.y() - slot.minimum.y();
        if (!positive(depth) || !std::isfinite(y + depth))
            return TowerPlanning::error(PlanErrorCode::InvalidBand, "Tower slot has invalid footprint dimensions.");
        if (y + depth > input.layout.maximum_depth + EPSILON)
            return TowerPlanning::order_error(TowerOrderFailure::Capacity, PlanErrorCode::InvalidBand,
                "Tower slots exceed the configured maximum footprint depth.");
        slot.minimum = Vec2d(0., y);
        slot.maximum = Vec2d(input.layout.width, y + depth);
        y += depth + (plan.shell_slot == invalid_index ? input.layout.slot_gap : 0.);
    }
    return std::nullopt;
}

void make_schedule(const TowerPlanningInput &input, MultiDiameterTowerPlan &plan,
    const std::map<PlanId, size_t> &anchor_indices)
{
    struct Entry {
        TowerScheduledEvent event;
        size_t anchor_index;
        TowerBand *band = nullptr;
        bool joined = false;
    };
    const auto order = TowerPlanning::same_layer_support_order(input, plan);
    const auto &targets = order.before;
    const auto peers = TowerPlanning::same_anchor_support_targets(input, plan, targets);
    std::vector<Entry> entries;
    entries.reserve(input.anchors.size() + plan.bands.size());
    for (size_t i = 0; i < input.anchors.size(); ++i) {
        const TowerAnchor &anchor = input.anchors[i];
        entries.push_back({{anchor.event_id, 0, anchor.print_z, anchor.filament_id}, i});
    }
    for (TowerBand &band : plan.bands) {
        double z = band.span.top_z;
        if (const auto tail = order.after.find(band.id); tail != order.after.end()) z = tail->second->print_z;
        const auto target = targets.find(band.id);
        if (target != targets.end()) {
            band.before_event_id = target->second->event_id;
            z = target->second->print_z;
        }
        const auto peer = peers.find(band.id);
        if (peer != peers.end()) z = peer->second->span.top_z;
        const auto owner = peer == peers.end() ? band.before_event_id : peer->second->before_event_id;
        entries.push_back({{0, band.id, z, band.filament_id}, anchor_indices.at(owner),
            &band, target != targets.end() || peer != peers.end()});
    }
    std::stable_sort(entries.begin(), entries.end(), [](const Entry &a, const Entry &b) {
        if (a.event.print_z != b.event.print_z)
            return a.event.print_z < b.event.print_z;
        if (a.anchor_index != b.anchor_index)
            return a.anchor_index < b.anchor_index;
        if ((a.event.anchor_id == 0) != (b.event.anchor_id == 0))
            return a.event.anchor_id == 0;
        // Append support to the existing visit, keeping its incoming purge and wall in order.
        if (a.joined != b.joined) return !a.joined;
        return a.event.band_id < b.event.band_id;
    });
    // A layer continuing the active filament can print its support grid on the way
    // to the first change. Only share an existing visit, never split a tower group.
    const auto outgoing_fill_change = [&](size_t first, size_t end) {
        const auto &source = input.anchors[entries[first].anchor_index];
        if (first == 0 || source.print_z != entries[first].event.print_z) return end;
        const Entry &previous = entries[first - 1];
        if (!previous.event.anchor_id || previous.event.print_z >= source.print_z ||
            input.anchors[previous.anchor_index].kind != TowerAnchorKind::Source ||
            previous.event.filament_id != source.filament_id)
            return end;
        size_t change = end;
        while (change < entries.size() && entries[change].event.anchor_id &&
               entries[change].event.print_z == source.print_z && entries[change].event.filament_id == source.filament_id &&
               input.anchors[entries[change].anchor_index].kind == TowerAnchorKind::Source)
            ++change;
        if (change == end || change == entries.size() || !entries[change].band ||
            entries[change].event.print_z != source.print_z || entries[change].band->purge_volume <= 0.)
            return end;
        const size_t target = entries[change].anchor_index;
        const TowerAnchor &incoming = input.anchors[target];
        for (size_t i = first; i < end; ++i)
            if (!TowerPlanning::can_join_change(*entries[i].band, source, incoming)) return end;
        for (size_t i = change; i < entries.size() && entries[i].band && entries[i].anchor_index == target; ++i)
            if (entries[i].event.filament_id != incoming.filament_id) return end;
        return change;
    };
    plan.schedule.clear();
    unsigned current_filament = invalid_tool;
    for (size_t first = 0; first < entries.size();) {
        if (entries[first].event.anchor_id) {
            plan.schedule.push_back(entries[first].event);
            current_filament = entries[first++].event.filament_id;
            continue;
        }
        size_t end = first + 1;
        while (end < entries.size() && !entries[end].event.anchor_id &&
            entries[end].event.print_z == entries[first].event.print_z &&
            entries[end].anchor_index == entries[first].anchor_index) ++end;
        const size_t change = outgoing_fill_change(first, end);
        if (change != end) {
            // Bind both materials to one change before the normal visit ranking below.
            const size_t target = entries[change].anchor_index;
            for (size_t i = first; i < end; ++i) {
                entries[i].anchor_index = target;
                entries[i].band->before_event_id = input.anchors[target].event_id;
            }
            std::rotate(entries.begin() + first, entries.begin() + end, entries.begin() + change);
            continue;
        }
        // At one actual Z, wall and interior of a material form one visit.
        // Leave the owning source material last so structural work cannot
        // insert an avoidable switch between its purge and the source paths.
        const unsigned target = input.anchors[entries[first].anchor_index].filament_id;
        std::vector<unsigned> materials;
        for (size_t i = first; i < end; ++i)
            if (std::find(materials.begin(), materials.end(), entries[i].event.filament_id) == materials.end())
                materials.push_back(entries[i].event.filament_id);
        std::stable_sort(materials.begin(), materials.end(), [&](unsigned a, unsigned b) {
            const auto rank = [&](unsigned id) { return id == target ? 2 : id == current_filament ? 0 : 1; };
            return rank(a) < rank(b);
        });
        for (unsigned material : materials)
            for (size_t i = first; i < end; ++i)
                if (entries[i].event.filament_id == material)
                    plan.schedule.push_back(entries[i].event);
        current_filament = plan.schedule.back().filament_id;
        first = end;
    }
}

} // namespace

void compact_tower_layers(TowerPlanningInput &input, bool startup_purge)
{
    double previous_layer = 0., top = 0.;
    unsigned resident = invalid_tool;
    for (size_t first = 0; first < input.anchors.size();) {
        const double layer = input.anchors[first].print_z;
        size_t end = first;
        bool active = false;
        double minimum = 0., maximum = std::numeric_limits<double>::infinity();
        while (end < input.anchors.size() && input.anchors[end].print_z == layer) {
            const auto &anchor = input.anchors[end++];
            if (anchor.kind != TowerAnchorKind::Source ||
                (resident == invalid_tool ? startup_purge : resident != anchor.filament_id)) {
                active = true;
                const auto &window = TowerPlanning::material(input, anchor.filament_id)->nozzle.heights;
                minimum = std::max(minimum, window.minimum);
                maximum = std::min(maximum, window.maximum);
            }
            resident = anchor.filament_id;
        }
        // One advance per occupied source level. A late larger nozzle can use the
        // space saved below the object; the partition planner verifies each bead.
        if (active)
            top = std::min(layer, top + std::clamp(layer - previous_layer, minimum, std::max(minimum, maximum)));
        for (size_t i = first; i < end; ++i) {
            input.anchors[i].layer_z = layer;
            input.anchors[i].print_z = top;
        }
        previous_layer = layer;
        first = end;
    }
}

double tower_execution_z(const TowerPlanningInput &input, double tower_z)
{
    if (input.anchors.empty() || input.anchors.front().layer_z == 0.)
        return tower_z;
    const auto host = std::lower_bound(input.anchors.begin(), input.anchors.end(), tower_z,
        [](const TowerAnchor &anchor, double height) { return anchor.print_z < height; });
    return host == input.anchors.end() ? input.anchors.back().execution_z() : host->execution_z();
}

namespace TowerPlanning {

ValidationResult validate_shell_options(const TowerPlanningInput &input)
{
    const auto &layout = input.layout;
    if (!std::isfinite(layout.cone_angle) || layout.cone_angle < 0. || layout.cone_angle > 90. ||
        (layout.fillet_wall && !layout.corner_rib_length) || (layout.chamfer && layout.shaped_wall()) ||
        (layout.cone_angle > 0. && layout.corner_rib_length) || (layout.shaped_wall() && !input.common_shell))
        return error(PlanErrorCode::InvalidMapping, "Invalid tower wall enhancement for the selected shell.");
    if ((input.fixed_shell && (!input.common_shell || input.independent_mixed_walls)) ||
        (!input.fixed_shell && (input.per_layer_shell || input.shell_filament != invalid_tool)))
        return error(PlanErrorCode::InvalidMapping, "Fixed tower perimeter settings require one continuous common shell.");
    const unsigned owner = input.wall_filament == invalid_tool ? input.shell_filament : input.wall_filament;
    if (input.fixed_shell && owner != invalid_tool) {
        const auto *wall = material(input, owner);
        if (!wall || (input.shell_adhesion_category >= 0 && wall->adhesion_category != input.shell_adhesion_category))
            return error(PlanErrorCode::InvalidMapping, "The selected fixed tower perimeter material has no compatible mapping.", 0, owner);
    }
    return {};
}

const TowerMaterial *material(const TowerPlanningInput &input, unsigned filament)
{
    const auto found = std::find_if(input.materials.begin(), input.materials.end(),
        [filament](const TowerMaterial &entry) { return entry.nozzle.filament_id == filament; });
    return found == input.materials.end() ? nullptr : &*found;
}

std::vector<TowerAnchor>::const_iterator first_structure_anchor(const TowerPlanningInput &input, double z)
{
    const auto &anchors = input.anchors;
    const auto first = std::lower_bound(anchors.begin(), anchors.end(), z,
        [](const TowerAnchor &anchor, double height) { return anchor.print_z < height; });
    if (first != anchors.begin() || first == anchors.end() || first->kind != TowerAnchorKind::Source ||
        first->layer_z != 0. || first->print_z != z)
        return first;

    // Native bed support may be thinner than its nozzle's minimum purge
    // height. Starting with an unrelated structure at the same Z would force
    // a new purge before this first source which no tower lane can print.
    const auto *start = material(input, first->filament_id);
    if (!start || z + EPSILON >= start->nozzle.heights.minimum) return first;
    const auto bed = input.bed_layer_heights.find(start->nozzle.physical_nozzle_id);
    if (bed == input.bed_layer_heights.end() || bed->second != z) return first;

    // Keep the first source run intact. Only unbound structure moves, at its
    // original height. Source visits and reserved purges retain their anchors.
    const auto next = std::find_if(first, anchors.end(), [&](const TowerAnchor &anchor) {
        return anchor.kind != TowerAnchorKind::Source || anchor.print_z != z || anchor.filament_id != first->filament_id;
    });
    return next == anchors.end() ? first : next;
}

static bool unreserved_support(const TowerBand &band)
{
    return band.kind == TowerBandKind::Interior && !band.demand_id && band.span.bottom_z > EPSILON &&
           !band.paths.empty() && std::all_of(band.paths.begin(), band.paths.end(),
               [](const TowerPath &path) { return path.kind == TowerPathKind::SupportFill; });
}

using SupportVisit = std::pair<double, unsigned>;

// Planning assigns consecutive band IDs. A stale or foreign ID cannot
// justify changing the order, even before full plan validation.
static const TowerBand *indexed_band(const MultiDiameterTowerPlan &plan, PlanId id)
{
    if (!id || id > plan.bands.size()) return nullptr;
    const TowerBand &band = plan.bands[id - 1];
    return band.id == id ? &band : nullptr;
}

// A change of color need not be a change of support profile. Only attach a
// whole compatible strip to its own source. Its lower beads stay in place.
static bool compatible_contact(const TowerPlanningInput &input, const MultiDiameterTowerPlan &plan,
    const TowerBand &band, bool replay)
{
    if (band.kind != TowerBandKind::Interior || band.slot == plan.shell_slot ||
        band.span.bottom_z <= EPSILON || (band.demand_id && !replay) || band.paths.empty() ||
        std::any_of(band.paths.begin(), band.paths.end(), [&](const TowerPath &path) {
            return path.kind != TowerPathKind::MaterialContact && (!replay || path.kind != TowerPathKind::Purge);
        })) return false;
    bool changed = false;
    for (PlanId id : band.supporting_bands) {
        const auto *lower = indexed_band(plan, id);
        if (!lower || lower->slot != band.slot || lower->kind != TowerBandKind::Interior ||
            std::abs(lower->span.top_z - band.span.bottom_z) > schedule_z_tolerance ||
            requires_solid_contact(input, *lower, band)) return false;
        changed |= lower->filament_id != band.filament_id;
    }
    return changed;
}

static std::set<SupportVisit> protected_support_visits(const TowerPlanningInput &input,
    const MultiDiameterTowerPlan &plan, const std::set<PlanId> &replayed_auxiliary,
    std::set<SupportVisit> &paired_walls)
{
    // A common automatic wall and its own interior may share a roundoff-shifted
    // boundary. Move the pair together, never a separate wall or a reserved strip.
    const bool pair_wall = input.common_shell && input.fixed_shell && !input.per_layer_shell &&
        input.wall_filament == invalid_tool && plan.shell_slot != invalid_index;
    const auto in_shell = [&](const TowerBand &b) {
        return pair_wall && b.slot == plan.shell_slot && b.filament_id == input.shell_filament &&
            std::isfinite(b.span.bottom_z) && std::isfinite(b.span.top_z) && b.span.bottom_z > EPSILON;
    };
    const auto key = [](const TowerBand &b) { return std::make_tuple(b.span.bottom_z, b.span.top_z, b.before_event_id); };
    std::set<std::tuple<double, double, PlanId>> interiors;
    std::set<SupportVisit> result;
    for (const TowerBand &band : plan.bands) {
        if (!std::isfinite(band.span.top_z) || band.kind != TowerBandKind::Interior) continue;
        // Only the preflight may look through an auxiliary prefix. Scheduling and
        // validation see the regenerated support after demand replay.
        const bool replay = replayed_auxiliary.count(band.demand_id);
        if (unreserved_support(band) || compatible_contact(input, plan, band, replay) ||
            (band.span.bottom_z > EPSILON && replay &&
            std::none_of(band.paths.begin(), band.paths.end(),
                [](const TowerPath &path) { return path.kind == TowerPathKind::MaterialContact; }))) {
            if (in_shell(band)) interiors.insert(key(band));
        } else result.emplace(band.span.top_z, band.filament_id);
    }
    for (const TowerBand &wall : plan.bands) {
        if (wall.kind != TowerBandKind::OuterWall || !std::isfinite(wall.span.top_z)) continue;
        if (in_shell(wall) && !wall.demand_id && interiors.count(key(wall)) && !wall.paths.empty() &&
            std::all_of(wall.paths.begin(), wall.paths.end(),
                [](const TowerPath &path) { return path.kind == TowerPathKind::OuterWall; })) {
            paired_walls.emplace(wall.span.top_z, wall.filament_id);
            continue;
        }
        result.emplace(wall.span.top_z, wall.filament_id);
    }
    return result;
}

// Treat a primary on a higher layer as unrelated only when it uses
// another physical nozzle. No reservation is moved across the source.
static bool independent_next_change(const TowerPlanningInput &input, const TowerAnchor &next, unsigned filament, double top)
{
    if (next.print_z - top <= schedule_z_tolerance) return false;
    const auto *a = material(input, filament), *b = material(input, next.filament_id);
    return a && b && a->nozzle.physical_nozzle_id != b->nozzle.physical_nozzle_id;
}

static bool dedicated_material(const TowerPlanningInput &input, unsigned filament)
{
    const auto *tool = material(input, filament);
    return tool && std::none_of(input.materials.begin(), input.materials.end(), [&](const TowerMaterial &m) {
        return &m != tool && m.nozzle.physical_nozzle_id == tool->nozzle.physical_nozzle_id;
    });
}

// The first source on a higher layer can inherit the active material.
// Such a source has no incoming purge to carry its free structural fill.
static bool inherits_material(const TowerAnchor *previous, const TowerAnchor &current, const std::set<PlanId> &incoming)
{
    return previous && previous->kind == TowerAnchorKind::Source && current.kind == TowerAnchorKind::Source &&
        previous->print_z < current.print_z && previous->filament_id == current.filament_id &&
        !incoming.count(current.event_id);
}

TowerVisitSummary tower_visit_summary(const TowerPlanningInput &input, const MultiDiameterTowerPlan &plan,
    const std::function<void()> &cancel)
{
    struct Visits {
        size_t runs = 0, source_runs = 0, material_runs = 0;
        PlanId source = 0;
        size_t owner = invalid_index;
        double support_z = 0., source_z = 0.;
        bool movable = false, all_late_fill = true;
    };
    TowerVisitSummary result;
    std::set<PlanId> incoming, auxiliary;
    for (const auto &demand : input.demands)
        if (demand.required_volume > 0.) incoming.insert(demand.before_event_id);
    for (const auto &demand : input.auxiliary_demands) auxiliary.insert(demand.id);
    std::set<SupportVisit> paired_walls;
    const auto protected_visits = protected_support_visits(input, plan, auxiliary, paired_walls);
    // A trip ends only on a source path. A material run also ends on a change of tool or layer.
    bool at_tower = false;
    size_t anchor = 0;
    for (size_t i = 0; i < plan.schedule.size();) {
        check_cancel(cancel);
        const double top = plan.schedule[i].print_z + schedule_z_tolerance;
        std::map<unsigned, Visits> layer;
        const auto &start = plan.schedule[i];
        const bool continuing = i && start.anchor_id && plan.schedule[i - 1].anchor_id &&
            plan.schedule[i - 1].filament_id == start.filament_id &&
            input.anchors.at(anchor - 1).kind == TowerAnchorKind::Source;
        const unsigned inherited = anchor && anchor < input.anchors.size() &&
            inherits_material(&input.anchors[anchor - 1], input.anchors[anchor], incoming) ?
            input.anchors[anchor].filament_id : invalid_tool;
        const TowerAnchor *first_source = nullptr;
        unsigned tower_material = invalid_tool, source_material = invalid_tool, active = invalid_tool;
        for (; i < plan.schedule.size() && plan.schedule[i].print_z <= top; ++i) {
            const auto &event = plan.schedule[i];
            if (event.anchor_id && input.anchors.at(anchor++).kind != TowerAnchorKind::Source) continue;
            if (active != event.filament_id) {
                active = event.filament_id;
                ++layer[active].material_runs;
            }
            if (event.anchor_id) {
                at_tower = false;
                tower_material = invalid_tool;
                if (source_material != event.filament_id) {
                    if (!first_source) first_source = &input.anchors[anchor - 1];
                    source_material = event.filament_id;
                    auto &visits = layer[source_material];
                    // The first purge of an inherited tool belongs to its
                    // first return, even when it must return again later.
                    const bool first_purge = !visits.source_runs || (source_material == inherited && visits.source_runs == 1);
                    if (first_purge && visits.runs > 1 && visits.movable &&
                        visits.support_z < event.print_z && incoming.count(event.anchor_id))
                        result.split_anchors.insert(event.anchor_id);
                    ++visits.source_runs;
                    visits.source = event.anchor_id;
                    visits.source_z = event.print_z;
                }
                continue;
            }
            if (!at_tower) ++result.entries;
            at_tower = true;
            auto &visits = layer[event.filament_id];
            const bool movable = !protected_visits.count({event.print_z, event.filament_id});
            if (continuing && event.filament_id == start.filament_id) {
                const auto *band = indexed_band(plan, event.band_id);
                visits.all_late_fill &= movable && event.print_z > start.print_z && band &&
                    (band->slot != plan.shell_slot || paired_walls.count({event.print_z, event.filament_id}));
            }
            // A free strip and a later visit can share the same pending source
            // even when this material will be used again after another source.
            if (tower_material != event.filament_id && visits.owner == anchor &&
                visits.support_z < event.print_z && anchor < input.anchors.size()) {
                const auto &next = input.anchors[anchor];
                const bool primary = incoming.count(next.event_id);
                const bool at_purge = primary && next.filament_id == event.filament_id && event.print_z == next.print_z;
                if ((movable || at_purge) && (!primary || next.print_z - visits.support_z <= schedule_z_tolerance ||
                    independent_next_change(input, next, event.filament_id, event.print_z)))
                    result.split_anchors.insert(next.event_id);
            }
            if (movable) {
                visits.owner = anchor;
                visits.support_z = event.print_z;
                visits.movable = true;
            }
            if (tower_material != event.filament_id) ++visits.runs;
            tower_material = event.filament_id;
        }
        for (const auto &[material, visits] : layer) {
            // Continuing A, source B, tower A has only one A tower band.
            // Count the return even when A needed no purge at layer start.
            if (visits.material_runs > 1) {
                ++result.material_returns;
                // Shift a complete late visit, never peel a strip off an
                // adjacent wall, reserved purge or protected contact.
                if (continuing && visits.runs == 1 && visits.source_runs == 1 && visits.all_late_fill &&
                    visits.source == start.anchor_id && source_material != material)
                    result.split_anchors.insert(visits.source);
                // A lower tower step may finish the last source material before
                // another color. The next higher source already has its own purge.
                if (visits.runs == 1 && visits.source_runs == 1 && source_material == material &&
                    visits.support_z > visits.source_z && visits.owner < input.anchors.size()) {
                    const auto &next = input.anchors[visits.owner];
                    if (next.kind == TowerAnchorKind::Source && next.filament_id == material &&
                        next.print_z > top && incoming.count(next.event_id))
                        result.split_anchors.insert(next.event_id);
                }
            }
            if (visits.runs < 2) continue;
            ++result.split_groups;
            // With no source for this material, roundoff can put one free
            // lane on each side of the same layer. Select both boundaries.
            if (!visits.source_runs && first_source && visits.owner == anchor && anchor < input.anchors.size() &&
                visits.support_z > first_source->print_z && dedicated_material(input, material)) {
                result.split_anchors.insert(first_source->event_id);
                result.split_anchors.insert(input.anchors[anchor].event_id);
            }
            if (visits.movable &&
                ((incoming.count(visits.source) && (visits.source_runs == 1 || visits.support_z > visits.source_z)) ||
                 (visits.source_runs == 1 && first_source && visits.source == first_source->event_id && visits.support_z > visits.source_z)))
                result.split_anchors.insert(visits.source);
        }
    }
    return result;
}

// Only unreserved tower fill or a replayed auxiliary purge can lead a
// structural visit. Primary demands remain tied to their source anchor.
static bool support_leader(const TowerBand &band, size_t shell, const std::set<PlanId> &auxiliary)
{
    if (band.slot == shell || band.kind != TowerBandKind::Interior || band.span.bottom_z <= EPSILON ||
        !std::isfinite(band.span.top_z) || band.paths.empty()) return false;
    return unreserved_support(band) || (auxiliary.count(band.demand_id) &&
        band.paths.front().kind == TowerPathKind::Purge &&
        std::all_of(band.paths.begin(), band.paths.end(), [](const TowerPath &path) {
            return path.kind == TowerPathKind::Purge || path.kind == TowerPathKind::FinishFill;
        }));
}

TowerSupportOrder same_layer_support_order(const TowerPlanningInput &input, const MultiDiameterTowerPlan &plan)
{
    TowerSupportOrder order;
    if (input.grouped_support_anchors.empty() || !input.compact_structure || input.source_aligned_support ||
        input.anchors.empty() || input.anchors.front().layer_z != 0.) return order;

    // Prefer a single continuous source visit. Late strips may use a final incoming change.
    // A filament has one validated physical nozzle. Different filaments on it stay distinct.
    std::set<PlanId> incoming;
    for (const auto &demand : input.demands)
        if (demand.required_volume > 0.) incoming.insert(demand.before_event_id);
    if (incoming.empty()) return order;
    std::map<SupportVisit, const TowerAnchor *> owners;
    // A repeated color has two boundaries. Keep its first purge as well as its last.
    std::map<SupportVisit, const TowerAnchor *> repeated;
    const TowerAnchor *previous = nullptr, *continuing = nullptr, *inherited = nullptr;
    for (const TowerAnchor &anchor : input.anchors) {
        if (anchor.kind != TowerAnchorKind::Source) continuing = inherited = nullptr;
        if (anchor.kind == TowerAnchorKind::Source && (!previous || previous->kind != TowerAnchorKind::Source ||
            anchor.print_z != previous->print_z || anchor.filament_id != previous->filament_id)) {
            // A continuing material can leave an unreserved strip immediately
            // before the first real change, never before its own source paths.
            if (continuing && continuing->print_z == anchor.print_z && incoming.count(anchor.event_id))
                owners.at({continuing->print_z, continuing->filament_id}) = &anchor;
            const bool selected = input.grouped_support_anchors.count(anchor.event_id);
            if (!previous || previous->print_z != anchor.print_z)
                inherited = inherits_material(previous, anchor, incoming) ? &anchor : nullptr;
            continuing = selected && inherited == &anchor ? &anchor : nullptr;
            const auto *owner = selected && incoming.count(anchor.event_id) ? &anchor : nullptr;
            const auto [it, first] = owners.try_emplace(SupportVisit{anchor.print_z, anchor.filament_id}, owner);
            if (!first) {
                // The first actual purge of a carried material is on its first
                // return. Never skip an unselected purge for a later one.
                const bool returning = inherited && inherited->filament_id == anchor.filament_id;
                repeated.emplace(it->first, returning ? owner : it->second);
                it->second = owner;
            }
        }
        previous = &anchor;
    }

    std::set<SupportVisit> paired_walls;
    const auto protected_visits = protected_support_visits(input, plan, {}, paired_walls);
    // An auxiliary purge can precede a real source even when that source
    // owns no primary purge. A late free strip may follow that exact visit.
    std::map<SupportVisit, const TowerBand *> landings;
    std::set<PlanId> auxiliary;
    for (const auto &d : input.auxiliary_demands) auxiliary.insert(d.id);
    for (const auto &band : plan.bands) {
        if (!input.grouped_support_anchors.count(band.before_event_id) || incoming.count(band.before_event_id) ||
            !support_leader(band, plan.shell_slot, auxiliary)) continue;
        landings.emplace(SupportVisit{band.span.top_z, band.filament_id}, &band);
    }
    // Demand replay can change adjacent strips. Do not split a late visit
    // if a neighboring lane at the same physical height became protected.
    const auto blocked_outgoing = [&](const SupportVisit &source) {
        auto it = protected_visits.lower_bound({source.first - schedule_z_tolerance, 0});
        for (; it != protected_visits.end() && it->first <= source.first + schedule_z_tolerance; ++it)
            if (it->second == source.second) return true;
        return false;
    };
    for (const TowerBand &band : plan.bands) {
        const double top = band.span.top_z;
        if (!std::isfinite(top) || band.demand_id || protected_visits.count({top, band.filament_id})) continue;
        // Match against the immutable source, not the preceding band. Do not chain near heights
        // or cross two distinct source layers even if both lie within the tolerance.
        const auto first = std::lower_bound(input.anchors.begin(), input.anchors.end(), top - schedule_z_tolerance,
            [](const TowerAnchor &a, double z) { return a.print_z < z; });
        if (first == input.anchors.end() || first->print_z == top || first->print_z > top + schedule_z_tolerance ||
            first->kind != TowerAnchorKind::Source) continue;
        const auto end = std::upper_bound(first, input.anchors.end(), top + schedule_z_tolerance,
            [](double z, const TowerAnchor &a) { return z < a.print_z; });
        const auto &last = *std::prev(end);
        if (last.print_z != first->print_z || last.kind != TowerAnchorKind::Source) continue;
        const auto owner = owners.find({first->print_z, band.filament_id});
        if (owner == owners.end()) continue;
        const auto *target = owner->second;
        if (const auto prior = repeated.find(owner->first); prior != repeated.end()) {
            // Before all sources, join only the first real purge on a dedicated
            // nozzle. After all sources, join only the last. Never skip a visit.
            if (!unreserved_support(band) || band.slot == plan.shell_slot) continue;
            if (top < first->print_z) {
                target = prior->second;
                if (!target || target == &*first || !dedicated_material(input, band.filament_id)) continue;
            }
            if (!target || target->filament_id != band.filament_id) continue;
        } else if (const auto lead = landings.find(owner->first); lead != landings.end() &&
            top > first->print_z && first->layer_z == 0. && first->filament_id == band.filament_id &&
            lead->second->before_event_id == first->event_id && band.slot != lead->second->slot &&
            (band.slot == plan.shell_slot ? paired_walls.count({top, band.filament_id}) != 0 : unreserved_support(band)) &&
            dedicated_material(input, band.filament_id)) {
            // An existing visit takes precedence over a possible outgoing fill.
            target = &*first;
            order.leaders.insert(lead->second->id);
        } else if (!target && top > first->print_z && end != input.anchors.end() &&
            end->event_id == band.before_event_id && end->kind == TowerAnchorKind::Source &&
            end->layer_z == 0. && last.layer_z == 0. && end->filament_id == band.filament_id &&
            last.filament_id == band.filament_id && input.grouped_support_anchors.count(end->event_id) &&
            incoming.count(end->event_id) && unreserved_support(band) && band.slot != plan.shell_slot &&
            dedicated_material(input, band.filament_id) && !blocked_outgoing(owner->first)) {
            // Keep the higher anchor, but finish the free strip directly after
            // the last matching source at this height, before the next color.
            order.after.emplace(band.id, &last);
            continue;
        }
        if (!target || target->layer_z != 0.) continue;
        if (target->filament_id != band.filament_id) {
            if (top < first->print_z || first->filament_id != band.filament_id || first->layer_z != 0. ||
                blocked_outgoing(owner->first) ||
                (band.slot == plan.shell_slot && !paired_walls.count({top, band.filament_id}))) continue;
        }
        order.before.emplace(band.id, target);
    }
    return order;
}

// Tower lanes can end a few ulps apart. Only append unreserved
// strips to an existing visit. Each keeps its own deposition Z.
std::map<PlanId, const TowerBand *> same_anchor_support_targets(const TowerPlanningInput &input,
    const MultiDiameterTowerPlan &plan, const std::map<PlanId, const TowerAnchor *> &joined)
{
    std::map<PlanId, const TowerBand *> targets;
    if (input.grouped_support_anchors.empty() || !input.compact_structure || input.source_aligned_support ||
        input.anchors.empty() || input.anchors.front().layer_z != 0.) return targets;

    const auto &owners = input.grouped_support_anchors;
    std::map<PlanId, const TowerPurgeDemand *> primary;
    for (const auto &d : input.demands)
        if (owners.count(d.before_event_id)) primary.emplace(d.before_event_id, &d);
    std::set<PlanId> auxiliary;
    for (const auto &d : input.auxiliary_demands) auxiliary.insert(d.id);
    // Each group needs a single leader at the latest native height. Keep
    // any automatic wall with that leader and append whole free strips.
    struct FillGroup {
        std::vector<const TowerBand *> strips;
        const TowerBand *wall = nullptr;
    };
    std::map<std::pair<PlanId, unsigned>, FillGroup> groups;
    for (const auto &band : plan.bands) {
        if (!owners.count(band.before_event_id) || joined.count(band.id)) continue;
        auto &group = groups[{band.before_event_id, band.filament_id}];
        if (band.kind == TowerBandKind::OuterWall && !group.wall) group.wall = &band;
        else group.strips.push_back(&band);
    }
    // A tower-only material can straddle one source layer by roundoff.
    // Keep its first visit and original upper bounds. Pair two isolated
    // lanes only, leaving walls and every primary or auxiliary purge intact.
    for (const auto &[key, group] : groups) {
        if (group.wall || group.strips.size() != 1) continue;
        const auto &band = *group.strips.front();
        if (!unreserved_support(band) || band.slot == plan.shell_slot || !std::isfinite(band.span.top_z)) continue;
        const auto first = first_structure_anchor(input, band.span.top_z - schedule_z_tolerance);
        if (first == input.anchors.begin() || first == input.anchors.end() || first->print_z >= band.span.top_z) continue;
        const auto found = groups.find({first->event_id, band.filament_id});
        if (found == groups.end() || found->second.wall || found->second.strips.size() != 1) continue;
        const auto *lead = found->second.strips.front();
        if (lead->span.top_z != first->print_z || lead->slot == band.slot ||
            !support_leader(*lead, plan.shell_slot, auxiliary) || !dedicated_material(input, band.filament_id)) continue;
        const auto next = first_structure_anchor(input, band.span.top_z);
        if (next == input.anchors.end() || next <= first || next->kind != TowerAnchorKind::Source || next->event_id != key.first ||
            next->print_z <= first->print_z + schedule_z_tolerance || next->layer_z != 0. ||
            std::any_of(first, next, [&](const TowerAnchor &a) {
                return a.print_z != first->print_z || a.kind != TowerAnchorKind::Source ||
                    a.layer_z != 0. || a.filament_id == band.filament_id;
            })) continue;
        targets.emplace(band.id, lead);
    }
    for (auto &[key, group] : groups) {
        auto &strips = group.strips;
        if (strips.size() < 2 || std::any_of(strips.begin(), strips.end(),
                [](const auto *band) { return !std::isfinite(band->span.top_z); })) continue;
        const auto ends = std::minmax_element(strips.begin(), strips.end(), [](const auto *a, const auto *b) {
            return a->span.top_z < b->span.top_z;
        });
        const auto *a = *ends.first, *b = *ends.second;
        *ends.second = strips.back();
        strips.pop_back();
        if (b->span.top_z - a->span.top_z > schedule_z_tolerance || b->kind != TowerBandKind::Interior ||
            b->span.bottom_z <= EPSILON ||
            std::any_of(b->paths.begin(), b->paths.end(), [](const auto &p) { return p.kind == TowerPathKind::MaterialContact; }))
            continue;
        std::set<size_t> slots{b->slot};
        if (!std::all_of(strips.begin(), strips.end(), [&](const auto *strip) {
                return strip->span.top_z < b->span.top_z && unreserved_support(*strip) && slots.insert(strip->slot).second;
            })) continue;
        const auto owner = first_structure_anchor(input, a->span.top_z);
        if (owner == input.anchors.end() || owner->kind != TowerAnchorKind::Source ||
            owner->event_id != key.first || b->span.top_z > owner->print_z) continue;
        // A primary purge stays first, at its own height and on the exact
        // anchor that owns its reservation. Never choose a later change by color.
        const auto demand = primary.find(key.first);
        if (demand != primary.end() && (demand->second->required_volume <= 0. ||
            (owner->print_z - a->span.top_z > schedule_z_tolerance &&
             !independent_next_change(input, *owner, key.second, b->span.top_z)))) continue;
        if (demand != primary.end() && owner->filament_id == key.second) {
            if (demand->second->id != b->demand_id || b->span.top_z != owner->print_z) continue;
        } else if (!unreserved_support(*b) && !auxiliary.count(b->demand_id)) continue;
        if (const auto *wall = group.wall) {
            if (!input.common_shell || !input.fixed_shell || input.per_layer_shell || input.wall_filament != invalid_tool ||
                plan.shell_slot == invalid_index || wall->filament_id != input.shell_filament || wall->slot != plan.shell_slot ||
                wall->demand_id || wall->paths.empty() || !std::all_of(wall->paths.begin(), wall->paths.end(),
                    [](const auto &p) { return p.kind == TowerPathKind::OuterWall; })) continue;
            // Keep the automatic wall with its own interior, whether that lane
            // leads the visit or is a free strip following an existing purge.
            const auto paired = [&](const TowerBand *lane) {
                return wall->slot == lane->slot && wall->id > lane->id &&
                    wall->span.top_z == lane->span.top_z && wall->span.bottom_z == lane->span.bottom_z;
            };
            if (paired(b)) b = wall;
            else if (owner->filament_id == key.second && owner->print_z == b->span.top_z &&
                     std::any_of(strips.begin(), strips.end(), paired)) strips.push_back(wall);
            else continue;
        }
        for (const auto *strip : strips) targets.emplace(strip->id, b);
    }
    return targets;
}

bool can_join_change(const TowerBand &band, const TowerAnchor &outgoing, const TowerAnchor &incoming)
{
    // A reserved zero-volume visit still owns its source anchor. Only unreserved
    // support above the bed can share a change at the actual model height.
    return unreserved_support(band) && outgoing.kind == TowerAnchorKind::Source && incoming.kind == TowerAnchorKind::Source &&
           outgoing.layer_z == 0. && incoming.layer_z == 0. &&
           outgoing.print_z == band.span.top_z && incoming.print_z == band.span.top_z &&
           outgoing.filament_id == band.filament_id && incoming.filament_id != band.filament_id;
}

bool requires_solid_contact(const TowerPlanningInput &input, const TowerBand &lower, const TowerBand &upper)
{
    if (lower.filament_id == upper.filament_id) return false;
    if (!input.use_purge_as_support || !(input.bridge_limit_mm > 0.) ||
        lower.kind != TowerBandKind::Interior || upper.kind != TowerBandKind::Interior)
        return true;
    const TowerMaterial *a = material(input, lower.filament_id);
    const TowerMaterial *b = material(input, upper.filament_id);
    // Keep the continuous landing at a width transition, including aligned supporting layers.
    return !a || !b || !a->auto_sparse_support || !b->auto_sparse_support ||
           a->support_profile_id.empty() || a->support_profile_id != b->support_profile_id ||
           a->adhesion_category != b->adhesion_category || a->nozzle.diameter != b->nozzle.diameter;
}

PlanError error(PlanErrorCode code, const std::string &message, PlanId demand_id,
    unsigned filament, double z)
{
    PlanError result{code, message, std::nullopt, std::nullopt, std::nullopt, demand_id};
    if (filament != invalid_tool)
        result.filament_id = filament;
    if (std::isfinite(z) && z >= 0.)
        result.print_z = z;
    return result;
}

PlanError order_error(TowerOrderFailure reason, PlanErrorCode code, const std::string &message,
    PlanId demand_id, unsigned filament, double z)
{
    PlanError result = error(code, message, demand_id, filament, z);
    result.tower_order_failure = reason;
    return result;
}

std::string signature(const TowerPlanningInput &input, const MultiDiameterTowerPlan &plan)
{
    TowerSignatureWriter out;
    const auto span = [&out](const ZSpan &z) { out << z.bottom_z << ',' << z.top_z << ',' << z.height << ';'; };
    const auto polygons = [&out](const ExPolygons &areas) {
        out << areas.size() << '[';
        for (const ExPolygon &area : areas) {
            const auto points = [&out](const Points &p) {
                out << p.size() << ':';
                for (const Point &point : p)
                    out << point.x() << ',' << point.y() << ';';
            };
            points(area.contour.points);
            out << area.holes.size() << ':';
            for (const Polygon &hole : area.holes)
                points(hole.points);
        }
        out << ']';
    };
    out << "tower-v3;" << input.stamp.schema_version << ';' << input.stamp.owner_id << ';' << input.stamp.revision << ';'
        << input.enabled << ';' << input.wall_filament << ';' << input.allow_shared_primary_slots << ';' << input.compact_structure << ';';
    if (input.common_shell || plan.shell_slot != invalid_index)
        out << "shell:" << input.common_shell << ',' << plan.shell_slot << ';';
    if (input.shell_adhesion_category >= 0)
        out << "shell-category:" << input.shell_adhesion_category << ';';
    if (input.independent_mixed_walls)
        out << "independent-mixed-walls;";
    if (input.fixed_shell) out << "fixed-shell:" << input.shell_filament << ';';
    if (input.source_aligned_support) out << "source-aligned-support;";
    if (input.merge_structure_layers) out << "merge-structure-layers;";
    for (PlanId id : input.grouped_support_anchors) out << "group-support:" << id << ';';
    if (input.per_layer_shell) out << "per-layer-shell;";
    if (input.use_purge_as_support) out << "use-purge-as-support;";
    if (input.layout.purge_start_offset != 0. || input.layout.purge_start_ironing)
        out << "purge-start:" << input.layout.purge_start_offset << ',' << input.layout.purge_start_ironing << ';';
    if (input.bridge_limit_mm > 0.)
        out << "bridge:" << input.bridge_limit_mm << ',' << input.sparse_finish_fill << ';';
    out << input.individual_slot_groups.size() << ';';
    for (const TowerSlotGroup &group : input.individual_slot_groups)
        out << group.first << ',' << group.second << ';';
    std::map<unsigned, const TowerMaterial *> ordered_materials;
    for (const TowerMaterial &entry : input.materials)
        ordered_materials.emplace(entry.nozzle.filament_id, &entry);
    out << ordered_materials.size() << ';';
    for (const auto &entry : ordered_materials) {
        const TowerMaterial &m = *entry.second;
        if (m.auto_sparse_support) out << "auto-grid;";
        if (!m.support_profile_id.empty()) out << "support-profile:" << m.support_profile_id << ';';
        if (m.qualified_bridge_span_mm > 0.) out << "span:" << m.qualified_bridge_span_mm << ';';
        out << m.nozzle.filament_id << ',' << m.nozzle.physical_nozzle_id << ',' << m.nozzle.diameter << ','
            << m.nozzle.heights.minimum << ',' << m.nozzle.heights.maximum << ',' << m.adhesion_category << ','
            << m.line_width << ',' << m.preferred_height << ',' << m.extrusion_multiplier << ';';
    }
    out << input.bed_layer_heights.size() << ';';
    for (const auto &[nozzle, height] : input.bed_layer_heights)
        out << nozzle << ',' << height << ';';
    out << input.anchors.size() << ';';
    for (const TowerAnchor &anchor : input.anchors)
        out << anchor.event_id << ',' << anchor.print_z << ',' << anchor.filament_id << ',' << int(anchor.kind) << ';';
    if (!input.anchors.empty() && input.anchors.front().layer_z > 0.)
        for (const auto &anchor : input.anchors) out << anchor.layer_z << ';';
    out << input.demands.size() << ';';
    for (const TowerPurgeDemand &demand : input.demands)
        out << demand.id << ',' << demand.transaction_id << ',' << demand.before_event_id << ','
            << demand.filament_id << ',' << demand.required_volume << ';';
    out << input.auxiliary_demands.size() << ';';
    for (const TowerAuxiliaryPurgeDemand &demand : input.auxiliary_demands) {
        const TowerBandReference &target = demand.target;
        out << demand.id << ',' << demand.transaction_id << ',' << demand.required_volume << ','
            << target.band_id << ',' << target.adhesion_category << ',' << target.nozzle_diameter << ','
            << target.lane << ',' << int(target.kind) << ',' << target.filament_id << ';';
        span(target.span);
    }
    const TowerLayout &layout = input.layout;
    out << layout.origin.x() << ',' << layout.origin.y() << ',' << layout.rotation_degrees << ',' << layout.width << ','
        << layout.minimum_slot_depth << ',' << layout.maximum_depth << ',' << layout.slot_gap << ','
        << layout.max_slots_per_group << ',' << layout.max_layout_attempts << ',' << layout.max_bands << ','
        << layout.max_path_points << ',' << layout.automatic_width << ',' << layout.configured_width << ';';
    if (layout.purge.flow != 1. || layout.purge.spacing != 1.)
        out << "purge=" << layout.purge.flow << ',' << layout.purge.spacing << ';';
    if (layout.brim_width != 0.) out << "brim=" << layout.brim_width << ';';
    if (layout.corner_rib_length) out << "corner_rib=" << *layout.corner_rib_length << ';';
    if (layout.fillet_wall) out << "fillet;";
    if (layout.cone_angle > 0.) out << "cone=" << layout.cone_angle << ';';
    if (layout.chamfer) out << "chamfer;";
    if (layout.framework) out << "framework;";
    polygons(input.bed_area);
    out << input.obstacles.size() << ';';
    for (const TowerObstacle &obstacle : input.obstacles) { span(obstacle.span); polygons(obstacle.area); }
    out << plan.slots.size() << ';';
    for (const TowerSlot &slot : plan.slots)
        out << slot.adhesion_category << ',' << slot.nozzle_diameter << ',' << slot.lane << ',' << slot.wall_filament << ','
            << slot.minimum.x() << ',' << slot.minimum.y() << ',' << slot.maximum.x() << ',' << slot.maximum.y() << ','
            << slot.wall_width << ',' << slot.interior_width << ';';
    if (plan.purge_grid) out << "purge-grid;";
    out << plan.bands.size() << ';';
    for (const TowerBand &band : plan.bands) {
        out << band.id << ',' << band.slot << ',' << int(band.kind) << ',' << band.filament_id << ','
            << band.demand_id << ',' << band.before_event_id << ',' << band.interior_y_begin_mm << ',' << band.interior_y_end_mm << ',' << band.filled_y_end_mm << ';';
        if (band.spaced_pitch_mm != 0.) out << "pitch=" << band.spaced_pitch_mm << ';';
        if (band.sparse_structure || band.max_unsupported_mm > 0.)
            out << "grid:" << band.sparse_structure << ',' << band.max_unsupported_mm << ';';
        if (band.support_driven) out << "support-driven;";
        span(band.span);
        out << band.supporting_bands.size() << ':';
        for (PlanId id : band.supporting_bands) out << id << ',';
        out << band.geometric_volume << ',' << band.effective_volume << ',' << band.purge_volume << ';';
        polygons(band.area);
        if (band.brim_volume != 0.) out << "brim=" << band.brim_width << ',' << band.brim_volume << ';';
        out << band.paths.size() << ':';
        for (const TowerPath &path : band.paths) {
            out << int(path.kind) << ',' << int(path.path.role()) << ',' << path.path.mm3_per_mm << ','
                << path.path.width << ',' << path.path.height << ',' << path.path.polyline.points.size() << ':';
            for (const Point &point : path.path.polyline.points)
                out << point.x() << ',' << point.y() << ';';
        }
    }
    out << plan.reservations.size() << ';';
    for (const TowerReservation &reservation : plan.reservations) {
        out << reservation.demand_id << ',' << reservation.slot << ';';
        span(reservation.span); polygons(reservation.area);
    }
    out << plan.purge.size() << ';';
    for (const TowerPurgeLedger &ledger : plan.purge)
        out << ledger.demand_id << ',' << ledger.transaction_id << ',' << ledger.required_volume << ',' << ledger.actual_volume << ';';
    out << plan.schedule.size() << ';';
    for (const TowerScheduledEvent &event : plan.schedule)
        out << event.anchor_id << ',' << event.band_id << ',' << event.print_z << ',' << event.filament_id << ';';
    out << plan.maximum_z << ';';
    polygons(plan.footprint);
    // Attempt counters are deliberately excluded: retrying an identical plan
    // must produce the same signature even when its attempt number changed.
    return std::move(out.bytes);
}

} // namespace TowerPlanning

double suggested_tower_width(const TowerLayout &layout, const std::vector<TowerSlot> &slots)
{
    if (slots.empty())
        return 0.;
    double depth = layout.slot_gap * (slots.size() - 1);
    double wall_width = 0.;
    for (const TowerSlot &slot : slots) {
        depth += slot.maximum.y() - slot.minimum.y();
        wall_width = std::max(wall_width, slot.wall_width);
    }
    const double area = layout.width * depth;
    return positive(area) && positive(wall_width) ? square_wipe_tower_width(area, wall_width) : 0.;
}

namespace {

int shell_host_rank(const TowerMaterial &visitor, const TowerMaterial &shell)
{
    if (visitor.nozzle.filament_id == shell.nozzle.filament_id) return 2;
    return visitor.adhesion_category == shell.adhesion_category ? 1 : 0;
}

std::map<TowerSlotGroup, double> tower_group_widths(const TowerPlanningInput &input)
{
    std::map<TowerSlotGroup, double> group_widths;
    for (const TowerMaterial &entry : input.materials) {
        double &width = group_widths[{entry.adhesion_category, entry.nozzle.diameter}];
        width = std::max(width, entry.line_width);
    }
    return group_widths;
}

double width_from_blocks(TowerLayout layout, const MultiDiameterTowerPlan &blocks)
{
    if (blocks.shell_slot != invalid_index) layout.slot_gap = 0.;
    return suggested_tower_width(layout, blocks.slots);
}

std::map<PlanId, size_t> index_tower_anchors(const TowerPlanningInput &input)
{
    std::map<PlanId, size_t> anchor_indices;
    for (size_t i = 0; i < input.anchors.size(); ++i)
        anchor_indices.emplace(input.anchors[i].event_id, i);
    return anchor_indices;
}

// Allocate the structural bands and calculate the depth required by each purge lane.
// This pass does not place the tower on the bed or generate extrusion paths.
ValidationResult plan_tower_bands(const TowerPlanningInput &input, const std::map<PlanId, size_t> &anchor_indices,
    MultiDiameterTowerPlan &plan, std::vector<double> &slot_tops, std::map<TowerSlotGroup, GroupDepth> &independent_costs,
    bool *used_shared_slots, const std::function<void()> &cancel)
{
    const auto support_runs = input.source_aligned_support ? TowerPlanning::source_support_runs(input, cancel) :
        std::vector<TowerPlanning::SourceSupportRun>{};
    if (input.source_aligned_support && support_runs.empty())
        return TowerPlanning::error(PlanErrorCode::InvalidMapping, "No compatible tower support run.");
    SourceVisits source_visits;
    if (input.compact_structure)
        for (const auto &anchor : input.anchors)
            if (anchor.kind == TowerAnchorKind::Source)
                source_visits[anchor.filament_id].emplace(anchor.print_z, anchor.event_id);
    const bool merge = input.merge_structure_layers && input.compact_structure && !input.source_aligned_support &&
        input.fixed_shell && input.common_shell && !input.per_layer_shell && input.wall_filament == invalid_tool &&
        input.use_purge_as_support;
    std::set<PlanId> purge_anchors;
    std::map<TowerSlotGroup, std::vector<const TowerPurgeDemand *>> demands_by_group;
    const auto group_widths = tower_group_widths(input);
    for (const TowerPurgeDemand &demand : input.demands) {
        const TowerMaterial &material = *TowerPlanning::material(input, demand.filament_id);
        demands_by_group[{material.adhesion_category, material.nozzle.diameter}].push_back(&demand);
        if (merge) purge_anchors.insert(demand.before_event_id);
    }
    const auto anchor_of = [&](const TowerPurgeDemand *d) { return anchor_indices.at(d->before_event_id); };
    // Prefer a wall ladder already needed by the highest visit in the shell material.
    const TowerMaterial *fixed_perimeter = input.wall_filament == invalid_tool ? nullptr :
        TowerPlanning::material(input, input.wall_filament);
    const TowerMaterial *selected_shell = fixed_perimeter;
    if (!selected_shell && input.fixed_shell && input.shell_filament != invalid_tool)
        selected_shell = TowerPlanning::material(input, input.shell_filament);
    const TowerPurgeDemand *shell_visit = nullptr;
    double shell_width = 0.;
    if (input.fixed_shell && selected_shell) {
        // Prefer an existing lane of the selected wall material. A material already
        // used by the plate can also draw the perimeter around entirely foreign lanes.
        int best_rank = -1;
        for (const TowerPurgeDemand &visit : input.demands) {
            const TowerMaterial &spec = *TowerPlanning::material(input, visit.filament_id);
            const int rank = shell_host_rank(spec, *selected_shell);
            if (rank > best_rank || (rank == best_rank &&
                input.anchors[anchor_of(shell_visit)].print_z < input.anchors[anchor_of(&visit)].print_z)) {
                best_rank = rank;
                shell_visit = &visit;
            }
        }
        shell_width = selected_shell->line_width;
    } else if (input.common_shell && !input.independent_mixed_walls &&
        (input.shell_adhesion_category >= 0 || demands_by_group.begin()->first.first == demands_by_group.rbegin()->first.first)) {
        for (const TowerPurgeDemand &visit : input.demands) {
            if (input.shell_adhesion_category >= 0 &&
                TowerPlanning::material(input, visit.filament_id)->adhesion_category != input.shell_adhesion_category) continue;
            if (!shell_visit || input.anchors[anchor_of(shell_visit)].print_z < input.anchors[anchor_of(&visit)].print_z)
                shell_visit = &visit;
        }
        if (shell_visit) {
            const TowerMaterial &owner = *TowerPlanning::material(input, shell_visit->filament_id);
            if (input.fixed_shell) selected_shell = &owner;
            shell_width = selected_shell ? selected_shell->line_width : group_widths.at({owner.adhesion_category, owner.nozzle.diameter});
        }
    }
    if (input.fixed_shell && !shell_visit)
        return reported_failure(TowerPlanning::error(PlanErrorCode::InvalidMapping, "The fixed tower perimeter has no compatible wall material."));
    const double layout_gap = shell_visit ? 0. : input.layout.slot_gap;
    std::map<TowerSlotGroup, GroupColumns> groups;
    for (auto &[group, demands] : demands_by_group) {
        std::stable_sort(demands.begin(), demands.end(), [&](const auto *a, const auto *b) {
            return anchor_of(a) < anchor_of(b);
        });
        if (!shell_visit && fixed_perimeter && fixed_perimeter->adhesion_category != group.first)
            return reported_failure(TowerPlanning::error(PlanErrorCode::InvalidMapping,
                "Fixed tower wall material is not in the partition's adhesion category.",
                demands.front()->id, input.wall_filament, input.anchors[anchor_of(demands.front())].print_z));
        const double width = group_widths.at(group);
        const double wall_width = shell_visit ? shell_width : (fixed_perimeter ? fixed_perimeter->line_width : width);
        auto chosen = allocate_group(input, anchor_indices, demands, width, wall_width, false, source_visits, support_runs, cancel);
        if (input.allow_shared_primary_slots && !input.individual_slot_groups.count(group) &&
            std::adjacent_find(demands.begin(), demands.end(),
                [&](const auto *a, const auto *b) {
                    return input.anchors[anchor_of(a)].print_z == input.anchors[anchor_of(b)].print_z;
                }) != demands.end()) {
            auto candidate = allocate_group(input, anchor_indices, demands, width, wall_width, true, source_visits, support_runs, cancel);
            if (const auto *shared = std::get_if<GroupColumns>(&candidate)) {
                const auto *old = std::get_if<GroupColumns>(&chosen);
                if (!old || shared->cost().improves_on(old->cost(), layout_gap)) {
                    if (old)
                        independent_costs.emplace(group, old->cost());
                    chosen = std::move(candidate);
                    if (used_shared_slots)
                        *used_shared_slots = true;
                }
            }
        }
        if (const auto *error = std::get_if<PlanError>(&chosen))
            return reported_failure(*error);
        auto &layout = std::get<GroupColumns>(chosen);
        if (input.source_aligned_support && layout.tops.size() > 1)
            return TowerPlanning::error(PlanErrorCode::NoLegalBandCover, "Source support requires an unambiguous column per partition.");
        reduce_independent_peaks(input, source_visits, group, width, wall_width, layout);
        // Parallel lanes share visits at common levels. Moving one independently
        // can split those visits and require an extra change back to the same tool.
        if (merge && layout.tops.size() == 1)
            for (PurgeColumn &column : layout.columns)
                merge_structure_layers(input, source_visits, purge_anchors,
                    *TowerPlanning::material(input, column.visits.front()->filament_id), column.spans, cancel);
        groups.emplace(group, std::move(layout));
    }

    // Preserve physical slot numbering and default wall ownership in the order
    // of the first actual visit, including visits in interleaved groups.
    std::vector<std::pair<TowerSlotGroup, const PurgeColumn *>> columns;
    for (const auto &[group, layout] : groups)
        for (const PurgeColumn &column : layout.columns)
            columns.emplace_back(group, &column);
    std::stable_sort(columns.begin(), columns.end(), [&](const auto &a, const auto &b) {
        return anchor_of(a.second->visits.front()) < anchor_of(b.second->visits.front());
    });
    std::map<std::pair<TowerSlotGroup, size_t>, size_t> slots_by_lane;
    std::vector<std::vector<size_t>> last_interiors;
    PlanId next_id = 1;
    for (const auto &[group, entry] : columns) {
        check_cancel(cancel);
        const PurgeColumn &column = *entry;
        const TowerPurgeDemand &first = *column.visits.front();
        const auto [where, inserted] = slots_by_lane.emplace(std::make_pair(group, column.lane), plan.slots.size());
        const size_t slot_index = where->second;
        if (inserted) {
            TowerSlot slot;
            slot.adhesion_category = group.first;
            slot.nozzle_diameter = group.second;
            slot.lane = column.lane;
            const bool uses_fixed_wall = !input.fixed_shell && fixed_perimeter && fixed_perimeter->adhesion_category == group.first;
            slot.wall_filament = uses_fixed_wall ? input.wall_filament : first.filament_id;
            slot.interior_width = group_widths.at(group);
            slot.wall_width = uses_fixed_wall ? fixed_perimeter->line_width : slot.interior_width;
            slot.maximum = Vec2d(input.layout.width, groups.at(group).peak_depths[column.lane]);
            plan.slots.push_back(slot);
            last_interiors.emplace_back();
            slot_tops.push_back(0.);
        }
        slot_tops[slot_index] = column.spans.back().top_z;
        if (column.spans.size() + column.visits.size() - 1 > input.layout.max_bands - plan.bands.size())
            return reported_failure(TowerPlanning::order_error(TowerOrderFailure::Capacity, PlanErrorCode::InvalidBand,
                "Tower interior exceeds the band limit."));
        for (size_t i = 0; i < column.spans.size(); ++i) {
            check_cancel(cancel);
            const bool purge = i + 1 == column.spans.size();
            const size_t count = purge ? column.visits.size() : 1;
            std::vector<size_t> this_level;
            const auto &below = last_interiors[slot_index];
            size_t first_lower = 0;
            double y = 0.;
            for (size_t j = 0; j < count; ++j) {
                const TowerPurgeDemand &visit = *column.visits[j];
                TowerBand band;
                band.id = next_id++;
                band.slot = slot_index;
                band.filament_id = !purge && column.aligned(i) ? input.shell_filament : visit.filament_id;
                band.span = column.spans[i];
                band.demand_id = purge ? visit.id : 0;
                band.before_event_id = purge ? visit.before_event_id :
                    structure_anchor(input, source_visits, band.filament_id, band.span.top_z);
                if (purge) {
                    plan.reservations.push_back({visit.id, slot_index, band.span, {}});
                    if (&visit == shell_visit)
                        plan.shell_slot = slot_index;
                    band.interior_y_begin_mm = y;
                    y += column.interior_depths[j];
                    if (j + 1 < count)
                        band.interior_y_end_mm = y;
                }
                // Both levels are monotone in local Y. Reference only the
                // underlying strips that actually intersect this strip.
                while (first_lower < below.size()) {
                    const double end = plan.bands[below[first_lower]].interior_y_end_mm;
                    if (end < 0. || end > band.interior_y_begin_mm + SCALING_FACTOR)
                        break;
                    ++first_lower;
                }
                for (size_t k = first_lower; k < below.size(); ++k) {
                    const TowerBand &lower = plan.bands[below[k]];
                    if (band.interior_y_end_mm >= 0. && lower.interior_y_begin_mm + SCALING_FACTOR >= band.interior_y_end_mm)
                        break;
                    band.supporting_bands.push_back(lower.id);
                }
                this_level.push_back(plan.bands.size());
                plan.bands.push_back(std::move(band));
            }
            last_interiors[slot_index] = std::move(this_level);
        }
    }

    if (input.fixed_shell) {
        TowerSlot &host = plan.slots[plan.shell_slot];
        host.wall_filament = selected_shell->nozzle.filament_id;
        host.wall_width = selected_shell->line_width;
    } else if (plan.slots.size() == 1) {
        plan.shell_slot = invalid_index;
    }
    for (size_t slot = 0; slot < plan.slots.size(); ++slot) {
        if (plan.shell_slot != invalid_index && slot != plan.shell_slot) continue;
        check_cancel(cancel);
        const TowerMaterial &fixed_wall = *TowerPlanning::material(input, plan.slots[slot].wall_filament);
        std::vector<WallSpan> wall_spans;
        const double wall_top = plan.shell_slot != invalid_index ? *std::max_element(slot_tops.begin(), slot_tops.end()) : slot_tops[slot];
        if (input.fixed_shell) {
            if (auto failure = fixed_shell_spans(input, plan, fixed_wall, wall_top, source_visits, wall_spans, cancel))
                return reported_failure(*failure);
        } else {
            bool follow_interior = true;
            for (const TowerBand &interior : plan.bands) {
                if (interior.slot != slot || interior.kind != TowerBandKind::Interior) continue;
                if (interior.interior_y_begin_mm > 0.) continue; // One wall around the whole shared layer.
                unsigned filament = input.wall_filament == invalid_tool ? interior.filament_id : input.wall_filament;
                if (input.compact_structure && input.wall_filament == invalid_tool &&
                    interior.demand_id == 0 && interior.span.bottom_z > EPSILON) {
                    // Join an existing source visit at this exact wall height. The
                    // incoming primary purge and any fixed wall keep their owners.
                    const TowerAnchor &anchor = input.anchors[anchor_indices.at(interior.before_event_id)];
                    if (anchor.kind == TowerAnchorKind::Source && anchor.print_z == interior.span.top_z) {
                        const TowerMaterial &visitor = *TowerPlanning::material(input, anchor.filament_id);
                        const TowerSlot &lane = plan.slots[slot];
                        if (visitor.adhesion_category == lane.adhesion_category && visitor.nozzle.diameter == lane.nozzle_diameter &&
                            visitor.line_width <= lane.wall_width &&
                            !validate_height_policy(interior.span, visitor.nozzle, ModelHeightPolicy::Normal, std::nullopt))
                            filament = anchor.filament_id;
                    }
                }
                const TowerMaterial &wall = *TowerPlanning::material(input, filament);
                if (validate_height_policy(interior.span, wall.nozzle, ModelHeightPolicy::Normal, std::nullopt))
                    follow_interior = false;
                wall_spans.push_back({interior.span, filament, interior.before_event_id});
            }
            if (follow_interior && wall_top > slot_tops[slot]) {
                // A foreign interior can finish above the highest shell-material visit.
                // Continue the perimeter on itself, using its own nozzle height limits.
                std::vector<ZSpan> extension;
                const size_t limit = input.layout.max_bands - plan.bands.size();
                follow_interior = wall_spans.size() < limit &&
                    cover_span(slot_tops[slot], wall_top, fixed_wall, limit - wall_spans.size(), extension, cancel);
                if (follow_interior)
                    for (const ZSpan &span : extension)
                        wall_spans.push_back({span, fixed_wall.nozzle.filament_id, first_structure_event(input, span.top_z)});
            }
            // Default walls follow each incoming material, avoiding artificial wall-
            // only tool changes. A fixed wall may follow those boundaries if legal;
            // otherwise it gets its own complete ladder at its own nozzle height.
            if (!follow_interior) {
                std::vector<ZSpan> spans;
                if (!cover_tower_span(input, 0., wall_top, fixed_wall, fixed_wall.nozzle.heights, false,
                                      input.layout.max_bands - plan.bands.size(), spans, cancel))
                    return reported_failure(TowerPlanning::error(PlanErrorCode::NoLegalBandCover,
                        "Tower outer wall has no complete legal-height ladder within the band limit.", 0,
                        fixed_wall.nozzle.filament_id, wall_top));
                wall_spans.clear();
                for (const ZSpan &span : spans)
                    wall_spans.push_back({span, fixed_wall.nozzle.filament_id, first_structure_event(input, span.top_z)});
            }
        }
        if (wall_spans.size() > input.layout.max_bands - plan.bands.size())
            return reported_failure(TowerPlanning::order_error(TowerOrderFailure::Capacity, PlanErrorCode::InvalidBand,
                "Tower wall ladder exceeds the band limit."));
        PlanId previous = 0;
        for (const WallSpan &wall_span : wall_spans) {
            check_cancel(cancel);
            TowerBand band;
            band.id = next_id++;
            band.slot = slot;
            band.kind = TowerBandKind::OuterWall;
            band.filament_id = wall_span.filament;
            band.span = wall_span.span;
            band.before_event_id = wall_span.before_event;
            if (previous != 0) band.supporting_bands.push_back(previous);
            previous = band.id;
            plan.bands.push_back(std::move(band));
        }
    }
    // Residency feedback can consume a prefix of an existing structural band.
    // It must not create a new visit, change Z/material, cover a primary purge
    // twice, or silently rebind when the primary structural plan has changed.
    std::map<PlanId, size_t> band_indices;
    for (size_t i = 0; i < plan.bands.size(); ++i)
        band_indices.emplace(plan.bands[i].id, i);
    for (const TowerAuxiliaryPurgeDemand &demand : input.auxiliary_demands) {
        check_cancel(cancel);
        const TowerBandReference &target = demand.target;
        const auto found = band_indices.find(target.band_id);
        if (found == band_indices.end())
            return reported_failure(TowerPlanning::error(PlanErrorCode::StalePlan,
                "Auxiliary tower purge target is absent from the current primary structure; replay from the new candidate.",
                demand.id, target.filament_id, target.span.top_z));
        TowerBand &band = plan.bands[found->second];
        TowerSlot &slot = plan.slots[band.slot];
        if (slot.adhesion_category != target.adhesion_category || slot.nozzle_diameter != target.nozzle_diameter ||
            slot.lane != target.lane || band.kind != target.kind || band.filament_id != target.filament_id ||
            band.span.bottom_z != target.span.bottom_z || band.span.top_z != target.span.top_z ||
            band.span.height != target.span.height)
            return reported_failure(TowerPlanning::error(PlanErrorCode::StalePlan,
                "Auxiliary tower purge target changed material, group or actual Z; replay from the new candidate.",
                demand.id, target.filament_id, target.span.top_z));
        if (band.demand_id != 0)
            return reported_failure(TowerPlanning::error(PlanErrorCode::InvalidReference,
                "Auxiliary tower purge cannot replace a primary purge or reuse an already assigned structural prefix.",
                demand.id, target.filament_id, target.span.top_z));
        const TowerMaterial &spec = *TowerPlanning::material(input, band.filament_id);
        const double wall_width = plan.shell_slot == invalid_index ? slot.wall_width : shell_width;
        double depth = band.kind == TowerBandKind::OuterWall ?
            TowerPlanning::required_wall_depth(spec, input.layout.width, wall_width, band.span.height, demand.required_volume) :
            TowerPlanning::required_slot_depth(spec, input.layout, wall_width, slot.interior_width,
                band.span.height, demand.required_volume, band.span.bottom_z <= EPSILON);
        if (!positive(depth))
            return reported_failure(TowerPlanning::error(PlanErrorCode::InvalidBand,
                "Auxiliary tower purge cannot obtain finite capacity in its existing structural band.",
                demand.id, target.filament_id, target.span.top_z));
        if (band.kind == TowerBandKind::OuterWall && plan.shell_slot != invalid_index)
            for (size_t i = 0; i < plan.slots.size(); ++i)
                if (i != plan.shell_slot) depth -= plan.slots[i].maximum.y();
        slot.maximum.y() = std::max(slot.maximum.y(), depth);
        band.demand_id = demand.id;
    }
    return std::nullopt;
}

} // namespace

// Keep one automatic perimeter material through the last change. Earlier
// uninterrupted visits of the same material can carry every active partition.
std::vector<TowerPlanning::SourceSupportRun> TowerPlanning::source_support_runs(
    const TowerPlanningInput &input, const std::function<void()> &cancel)
{
    const auto &anchors = input.anchors;
    if (!input.enabled || !input.compact_structure || !input.use_purge_as_support || !input.common_shell ||
        !input.fixed_shell || input.per_layer_shell || input.wall_filament != invalid_tool ||
        input.materials.size() < 2 || input.materials.size() > 4 || anchors.size() < 3) return {};
    std::set<unsigned> nozzles;
    for (const auto &material : input.materials)
        if (!material.auto_sparse_support || material.adhesion_category != input.materials.front().adhesion_category ||
            !nozzles.insert(material.nozzle.physical_nozzle_id).second) return {};

    std::set<PlanId> purges;
    if (input.source_aligned_support) {
        for (const auto &demand : input.demands)
            if (!positive(demand.required_volume) || !purges.insert(demand.before_event_id).second) return {};
        for (const auto &demand : input.auxiliary_demands)
            if (demand.target.kind == TowerBandKind::OuterWall) return {};
    }
    std::vector<SourceSupportRun> runs;
    unsigned owner = invalid_tool;
    size_t first = 0;
    for (size_t i = 0; i < anchors.size(); ++i) {
        check_cancel(cancel);
        const auto &anchor = anchors[i];
        if (anchor.kind != TowerAnchorKind::Source || anchor.layer_z != 0.) return {};
        if (anchor.filament_id == anchors[first].filament_id) continue;
        // A change within a source layer is not a free structural interval.
        if (anchor.print_z <= anchors[i - 1].print_z + EPSILON ||
            (input.source_aligned_support && !purges.count(anchor.event_id))) return {};
        owner = anchors[first].filament_id;
        if (anchors[first].print_z + EPSILON < anchors[i - 1].print_z)
            runs.push_back({first, i - 1});
        first = i;
    }
    if (input.source_aligned_support && input.shell_filament != owner) return {};
    runs.erase(std::remove_if(runs.begin(), runs.end(), [&](const SourceSupportRun &run) {
        return anchors[run.first].filament_id != owner;
    }), runs.end());
    return runs;
}

double TowerPlanning::occupied_slot_depth(const TowerPlanningInput &input, const MultiDiameterTowerPlan &plan,
    size_t slot, double depth)
{
    if (!input.source_aligned_support || plan.shell_slot == invalid_index) return depth;
    // required_slot_depth budgets two walls. As in interior_slot(), the
    // adjoining edges of a common shell meet directly without a perimeter.
    const int shared_edges = int(slot > 0) + int(slot + 1 < plan.slots.size());
    return depth - shared_edges * plan.slots[plan.shell_slot].wall_width;
}

bool TowerPlanning::size_preview_slots(TowerPlanningInput &input, const std::vector<PreviewDemand> &demands,
                                       bool resolve_width, MultiDiameterTowerPlan &blocks)
{
    const auto widths = tower_group_widths(input);
    const auto *shell = input.fixed_shell ? material(input, input.shell_filament) : nullptr;
    if (!input.layout.purge.valid() || demands.empty() || (input.fixed_shell && !shell)) return false;
    // Visits at different heights can reuse a lane. Without a layer schedule
    // estimate its peak once, never accumulate the purge of the whole print.
    auto size_at_width = [&] {
        blocks.slots.clear();
        blocks.shell_slot = invalid_index;
        std::map<std::pair<TowerSlotGroup, size_t>, size_t> lanes;
        int best_rank = -1;
        for (const auto &demand : demands) {
            const auto *spec = material(input, demand.filament);
            if (!spec) return false;
            const TowerSlotGroup group{spec->adhesion_category, spec->nozzle.diameter};
            const double interior = widths.at(group);
            const double wall = shell ? shell->line_width : interior;
            const double depth = required_slot_depth(*spec, input.layout, wall, interior, demand.height, demand.volume, demand.first_layer);
            if (!positive(depth)) return false;
            double peak = depth;
            // Two overlapping visits can each occupy a lane on their own.
            if (demand.visits > 1 || demand.separate_lane) {
                // Each change starts its own full purge row. Only the pair of
                // perimeter lines is shared, as in allocate_group().
                const double segment = required_slot_depth(*spec, input.layout, wall, interior,
                    demand.shared_height, demand.volume, false) - 2. * wall;
                if (!positive(segment)) return false;
                const double shared = 2. * wall + demand.visits * segment;
                peak = demand.separate_lane ? std::max(depth, input.layout.minimum_slot_depth) +
                                              std::max(shared, input.layout.minimum_slot_depth) :
                                              std::max(depth, shared);
            }
            if (demand.lanes == 0 || demand.lanes > input.layout.max_slots_per_group) return false;
            for (size_t lane = 0; lane < demand.lanes; ++lane) {
                const auto [it, inserted] = lanes.emplace(std::make_pair(group, lane), blocks.slots.size());
                if (inserted)
                    blocks.slots.push_back({group.first, group.second, lane, demand.filament, Vec2d::Zero(),
                        Vec2d(input.layout.width, input.layout.minimum_slot_depth), interior, interior});
                auto &slot = blocks.slots[it->second];
                slot.maximum.y() = std::max(slot.maximum.y(), peak);
                if (shell && lane == 0) {
                    const int rank = shell_host_rank(*spec, *shell);
                    if (rank > best_rank) {
                        best_rank = rank;
                        blocks.shell_slot = it->second;
                    }
                }
            }
        }
        if (shell) {
            auto &host = blocks.slots[blocks.shell_slot];
            host.wall_width = shell->line_width;
            host.wall_filament = input.shell_filament;
        }
        return true;
    };
    if (!size_at_width()) return false;
    if (resolve_width && input.layout.automatic_width) {
        input.layout.width = width_from_blocks(input.layout, blocks);
        if (!positive(input.layout.width) || !size_at_width()) return false;
    }
    return !place_slots(input, blocks);
}

ValidationResult resolve_tower_width(TowerPlanningInput &input, const std::function<void()> &cancel)
{
    if (!input.layout.automatic_width || input.demands.empty()) return std::nullopt;
    if (auto error = validate_input(input, cancel)) return error;
    MultiDiameterTowerPlan blocks;
    std::vector<double> slot_tops;
    std::map<TowerSlotGroup, GroupDepth> independent_costs;
    if (auto error = plan_tower_bands(input, index_tower_anchors(input), blocks, slot_tops, independent_costs, nullptr, cancel))
        return error;
    const double width = width_from_blocks(input.layout, blocks);
    if (!positive(width)) return TowerPlanning::error(PlanErrorCode::InvalidBand, "Cannot size the ribbed tower from its purge blocks.");
    input.layout.width = width;
    BOOST_LOG_TRIVIAL(info) << "[K3 tower width] configured_mm=" << input.layout.configured_width
        << " effective_mm=" << width << " slots=" << blocks.slots.size();
    return std::nullopt;
}

TowerPlanningResult build_multi_diameter_tower_plan(const TowerPlanningInput &input,
    const std::function<void()> &cancel, bool *used_shared_slots, std::optional<TowerSlotGroup> *retry_group, double *suggested_width)
{
    return build_multi_diameter_tower_plan(input, cancel, used_shared_slots, retry_group, suggested_width, {});
}

TowerPlanningResult build_multi_diameter_tower_plan(const TowerPlanningInput &input,
    const std::function<void()> &cancel, bool *used_shared_slots, std::optional<TowerSlotGroup> *retry_group,
    double *suggested_width, const std::function<ValidationResult(const MultiDiameterTowerPlan &)> &prepare_obstacles)
{
    if (suggested_width) *suggested_width = 0.;
    if (retry_group) retry_group->reset();
    check_cancel(cancel);
    BOOST_LOG_TRIVIAL(info) << "[K3 tower plan] stage=begin owner=" << input.stamp.owner_id
        << " revision=" << input.stamp.revision << " anchors=" << input.anchors.size()
        << " demands=" << input.demands.size() << " auxiliary_demands=" << input.auxiliary_demands.size();
    if (auto failure = validate_input(input, cancel))
        return reported_failure(*failure);
    MultiDiameterTowerPlan plan;
    plan.stamp = input.stamp;
    const auto anchor_indices = index_tower_anchors(input);
    if (input.demands.empty()) {
        make_schedule(input, plan, anchor_indices);
        plan.signature = TowerPlanning::signature(input, plan);
        if (auto failure = validate_multi_diameter_tower_plan(input, plan, cancel))
            return reported_failure(*failure);
        BOOST_LOG_TRIVIAL(info) << "[K3 tower plan] stage=no_tower anchors=" << input.anchors.size();
        return plan;
    }

    std::vector<double> slot_tops;
    std::map<TowerSlotGroup, GroupDepth> independent_costs;
    if (auto error = plan_tower_bands(input, anchor_indices, plan, slot_tops, independent_costs, used_shared_slots, cancel))
        return *error;
    // Size automatic width from the same standalone blocks as before. Apply
    // the actual partition boundaries once, after all replay reservations.
    if (input.source_aligned_support)
        for (size_t i = 0; i < plan.slots.size(); ++i) {
            auto &depth = plan.slots[i].maximum.y();
            depth = std::max(input.layout.minimum_slot_depth, TowerPlanning::occupied_slot_depth(input, plan, i, depth));
        }
    const double layout_gap = plan.shell_slot == invalid_index ? input.layout.slot_gap : 0.;

    std::set<std::string> attempted_layouts;
    for (size_t attempt = 0; attempt < input.layout.max_layout_attempts; ++attempt) {
        check_cancel(cancel);
        // Residency feedback and geometry retries can grow a lane after the
        // primary-only comparison. The independent primary footprint is a
        // lower bound on its final footprint, even after replay on those lanes.
        std::map<TowerSlotGroup, GroupDepth> actual_costs;
        for (size_t i = 0; i < plan.slots.size(); ++i) {
            const TowerSlot &slot = plan.slots[i];
            actual_costs[{slot.adhesion_category, slot.nozzle_diameter}].add_lane(
                slot.maximum.y() - slot.minimum.y(), slot_tops[i]);
        }
        for (const auto &[group, old] : independent_costs) {
            if (!actual_costs.at(group).improves_on(old, layout_gap)) {
                if (retry_group) *retry_group = group;
                return reported_failure(TowerPlanning::error(PlanErrorCode::InvalidBand,
                    "Shared tower group no longer improves its independent footprint after purge replay; rebuild this group on independent lanes."));
            }
        }
        // Keep the estimate even if these slots exceed the depth limit or collide on the bed.
        if (suggested_width)
            *suggested_width = width_from_blocks(input.layout, plan);
        if (auto failure = place_slots(input, plan))
            return reported_failure(*failure);
        for (TowerBand &band : plan.bands) {
            band.paths.clear(); band.area.clear();
            band.geometric_volume = band.effective_volume = band.purge_volume = 0.;
            band.brim_width = band.brim_volume = band.spaced_pitch_mm = 0.;
        }
        for (TowerReservation &reservation : plan.reservations) reservation.area.clear();
        plan.purge.clear();
        for (const TowerPurgeDemand &demand : input.demands)
            plan.purge.push_back({demand.id, demand.transaction_id, demand.required_volume, 0.});
        for (const TowerAuxiliaryPurgeDemand &demand : input.auxiliary_demands)
            plan.purge.push_back({demand.id, demand.transaction_id, demand.required_volume, 0.});
        plan.footprint.clear();
        plan.maximum_z = *std::max_element(slot_tops.begin(), slot_tops.end());
        if (!attempted_layouts.insert(TowerPlanning::signature(input, plan)).second)
            return reported_failure(TowerPlanning::error(PlanErrorCode::InvalidBand, "Tower layout retry repeated an unchanged candidate."));
        plan.layout_attempts = attempt + 1;
        BOOST_LOG_TRIVIAL(info) << "[K3 tower plan] stage=layout attempt=" << plan.layout_attempts
            << " slots=" << plan.slots.size() << " bands=" << plan.bands.size()
            << " depth=" << plan.slots.back().maximum.y();
        const auto geometry_start = std::chrono::steady_clock::now();
        if (auto failure = TowerPlanning::generate_geometry(input, plan, cancel)) {
            if (failure->tower_order_failure != TowerOrderFailure::Capacity || attempt + 1 == input.layout.max_layout_attempts) {
                // Geometry reports a demand ID for an individual band, or zero
                // for an unlocalised failure. The wall material can have a
                // different diameter from the slot, so resolve via its owner.
                if (retry_group && failure->task_id) {
                    const auto owner = std::find_if(plan.bands.begin(), plan.bands.end(),
                        [&](const TowerBand &band) { return band.demand_id == failure->task_id; });
                    if (owner != plan.bands.end()) {
                        const TowerSlot &slot = plan.slots[owner->slot];
                        const TowerSlotGroup group{slot.adhesion_category, slot.nozzle_diameter};
                        if (independent_costs.count(group)) *retry_group = group;
                    }
                }
                return reported_failure(*failure);
            }
            BOOST_LOG_TRIVIAL(warning) << "[K3 tower plan] stage=retry attempt=" << plan.layout_attempts
                << " id=" << failure->task_id << " filament=" << failure->filament_id.value_or(invalid_tool)
                << " z=" << failure->print_z.value_or(-1.) << " cause=" << failure->message;
            // Only a demonstrated line-capacity shortfall changes the layout.
            // Bed collisions, bad mappings and height errors are not retries.
            for (TowerSlot &slot : plan.slots) {
                const double old_depth = slot.maximum.y() - slot.minimum.y();
                const double extra = std::max(2. * slot.wall_width, old_depth * 0.1);
                slot.maximum.y() += extra;
            }
            continue;
        }
        check_cancel(cancel);
        // Geometry distinguishes support-only fill from contact paths and purge prefixes.
        make_schedule(input, plan, anchor_indices);
        const auto geometry_done = std::chrono::steady_clock::now();
        if (prepare_obstacles) {
            // If the whole placed envelope fits, every swept band fits too. At the
            // edge or an exclusion, use the actual bands to identify the exact error.
            BoundingBox bounds;
            for (const TowerBand &band : plan.bands) bounds.merge(get_extents(band.area));
            if (bounds.defined && !diff_ex(Polygons{bounds.polygon()}, input.bed_area).empty())
                for (const TowerBand &band : plan.bands) {
                    check_cancel(cancel);
                    if (auto error = TowerPlanning::check_bed_boundary(band, input.bed_area)) {
                        error->outside_bed_preview = execution_tower_preview(input.layout, plan);
                        return reported_failure(*error);
                    }
                }
            if (auto error = prepare_obstacles(plan)) return reported_failure(*error);
        }
        const auto obstacles_done = std::chrono::steady_clock::now();
        plan.signature = TowerPlanning::signature(input, plan);
        const auto signature_done = std::chrono::steady_clock::now();
        if (auto failure = validate_multi_diameter_tower_plan(input, plan, cancel))
            return reported_failure(*failure);
        const auto validation_done = std::chrono::steady_clock::now();
        check_cancel(cancel);
        double required = 0., purge = 0., total = 0.;
        for (const TowerPurgeLedger &ledger : plan.purge) {
            required += ledger.required_volume;
            purge += ledger.actual_volume;
        }
        for (const TowerBand &band : plan.bands) total += band.effective_volume;
        BOOST_LOG_TRIVIAL(info) << "[K3 tower plan] stage=ready slots=" << plan.slots.size()
            << " bands=" << plan.bands.size() << " max_z=" << plan.maximum_z
            << " required_mm3=" << required << " purge_mm3=" << purge << " total_mm3=" << total
            << " geometry_ms=" << std::chrono::duration<double, std::milli>(geometry_done - geometry_start).count()
            << " obstacle_preparation_ms=" << std::chrono::duration<double, std::milli>(obstacles_done - geometry_done).count()
            << " signature_ms=" << std::chrono::duration<double, std::milli>(signature_done - obstacles_done).count()
            << " validation_ms=" << std::chrono::duration<double, std::milli>(validation_done - signature_done).count();
        return plan;
    }
    return reported_failure(TowerPlanning::error(PlanErrorCode::InvalidBand, "Tower layout exhausted its finite planning attempts."));
}

ValidationResult TowerCoordinationGuard::observe(const MultiDiameterTowerPlan &candidate)
{
    if (candidate.signature.empty())
        return TowerPlanning::error(PlanErrorCode::InvalidIdentity, "Tower coordination candidate has no deterministic signature.");
    if (std::find(m_signatures.begin(), m_signatures.end(), candidate.signature) != m_signatures.end())
        return TowerPlanning::error(PlanErrorCode::InvalidTransaction, "Tower coordination repeated a plan that still requires another replay.");
    if (m_signatures.size() >= m_limit)
        return TowerPlanning::error(PlanErrorCode::InvalidTransaction, "Tower coordination reached its finite replay limit.");
    m_signatures.push_back(candidate.signature);
    return std::nullopt;
}

} // namespace Slic3r::MultiDiameter
