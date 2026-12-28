#include "PrintExecutionTower.hpp"
#include "../FDM/WipeTowerMultiDiameterSupport.hpp"
#include "../Print.hpp"
#include "../Utils.hpp"
#include "../libslic3r.h"

#include <algorithm>
#include <array>
#include <unordered_map>
#include <cmath>
#include <limits>

namespace Slic3r::MultiDiameter {

const DynamicPrintConfig *execution_tower_profile_context(const Print &print, const PreparedExecutionInput &input)
{
    const auto &config = print.full_print_config();
    if (!input.has_model_plan() || !print.config().enable_prime_tower.value || print.config().machine_is_belt ||
        print.get_no_check_flag() || input.object_path_conflict ||
        (!automatic_filament_order(config, true) && !automatic_filament_order(config, false)))
        return nullptr;
    return &config;
}

std::optional<double> execution_tower_conditioning_volume(const PrintConfig &config, unsigned filament, unsigned nozzle)
{
    if (filament >= config.filament_minimal_purge_on_wipe_tower.size() || nozzle >= config.nozzle_diameter.size())
        return std::nullopt;
    const double minimum = config.filament_minimal_purge_on_wipe_tower.values[filament];
    const double target = config.prime_volume.value;
    if (!std::isfinite(minimum) || minimum < 0. || !std::isfinite(target) || target < 0.)
        return std::nullopt;
    return std::max(target, minimum);
}

ExecutionTowerFlushPolicy::ExecutionTowerFlushPolicy(const TowerPlanningInput &tower) : enabled(tower.enabled)
{
    // Anchors cover all non-tower deposition, plus explicit priming and finishing.
    // Generated wall visits and their purge reservations must not change this decision.
    if (enabled && tower.wall_filament != invalid_tool &&
        std::none_of(tower.anchors.begin(), tower.anchors.end(),
            [&](const TowerAnchor &anchor) { return anchor.filament_id == tower.wall_filament; }))
        wall_only_filament = tower.wall_filament;
}

ExecutionFlushBudgetResult execution_flush_budget(const PrintConfig &config,
    const FilamentChangeTopology &topology, const ExecutionTowerFlushPolicy &tower, double actual_tower_purge, bool startup)
{
    const auto fail = [](const char *message) -> ExecutionFlushBudgetResult {
        return TowerPlanning::error(PlanErrorCode::InvalidTransaction, message);
    };
    if (topology.next_filament_id < 0 || topology.next_physical_nozzle_id < 0 ||
        size_t(topology.next_filament_id) >= config.filament_diameter.size() ||
        size_t(topology.next_physical_nozzle_id) >= config.nozzle_diameter.size() ||
        !std::isfinite(actual_tower_purge) || actual_tower_purge < 0.)
        return fail("K3 flush budget has an invalid destination or actual purge volume.");
    const unsigned filament = unsigned(topology.next_filament_id);
    const double diameter = config.filament_diameter.values[filament];
    if (!std::isfinite(diameter) || diameter <= 0.)
        return fail("K3 flush budget requires a finite positive filament diameter.");

    ExecutionFlushBudget budget;
    budget.actual_tower_purge = actual_tower_purge;
    // A dedicated wall needs no extra conditioning tracks. Device flush and
    // explicitly routed matrix purge still follow the same residency rules below.
    if (tower.enabled && filament != tower.wall_only_filament && !startup && !topology.actions.empty()) {
        const auto minimum = execution_tower_conditioning_volume(config, filament, unsigned(topology.next_physical_nozzle_id));
        if (!minimum) return fail("K3 tower conditioning requires a valid target and an exact minimum-purge material row.");
        budget.minimum_tower_volume = *minimum;
        budget.requested_tower_volume = budget.minimum_tower_volume;
    }
    if (topology.requires_initialization_flush) {
        // Device loading is a physical-nozzle initialization contract. Tower
        // conditioning cannot stand in for the fixed three 90 mm feed segments.
        budget.required_flush_volume = 270. * PI * diameter * diameter / 4.;
        budget.device_flush_volume = budget.required_flush_volume;
    } else if (topology.has_action(FilamentChangeActionType::SameNozzleSwitch)) {
        const size_t count = config.filament_diameter.size();
        if (count == 0 || count > std::numeric_limits<size_t>::max() / count)
            return fail("K3 flush matrix dimensions exceed their representable range.");
        const auto matrix = get_flush_volumes_matrix(config.flush_volumes_matrix.values,
            size_t(topology.next_physical_nozzle_id), config.nozzle_diameter.size(), count);
        if (matrix.size() != count * count || topology.target_resident_filament_id < 0 ||
            size_t(topology.target_resident_filament_id) >= count ||
            !std::isfinite(config.flush_multiplier.value) || config.flush_multiplier.value < 0.)
            return fail("K3 flush budget requires the target physical nozzle's resident-to-next matrix.");
        const double required = matrix[size_t(topology.target_resident_filament_id) * count + filament] *
            config.flush_multiplier.value;
        if (!std::isfinite(required) || required < 0.)
            return fail("K3 resident-to-next flush volume is invalid.");
        budget.required_flush_volume = required;
        if (tower.enabled) {
            if (config.purge_in_prime_tower.value)
                budget.requested_tower_volume = std::max(required, budget.minimum_tower_volume);
            budget.tower_flush_credit = std::min(required, actual_tower_purge);
        }
        const double remaining = std::max(0., required - budget.tower_flush_credit);
        // This is the existing K3 external-flush adapter minimum. Apply it once
        // here; finalized export must neither round it again nor deduct tower E.
        budget.device_flush_volume = remaining > EPSILON ? std::max(remaining, 100.) : 0.;
    }
    if (!std::isfinite(budget.required_flush_volume) || !std::isfinite(budget.device_flush_volume))
        return fail("K3 device flush exceeds the finite volume range.");
    return budget;
}

namespace {
// Use identical plate-local endpoints for local routing and the final cost comparison.
// Candidate paths still include the prefix trimmed at export. Use the actual entry.
bool path_endpoints(const PreparedExecutionInput &input, const ExecutionEvent &event,
    std::vector<const ExtrusionPath *> &native, Vec2d &first, Vec2d &last)
{
    if (!event.deposition || event.deposition->path.index >= input.paths.size()) return false;
    const auto &binding = input.paths[event.deposition->path.index];
    if (binding.entity) {
        const auto *owner = event.layer ? input.find_object(event.layer->object_id) : nullptr;
        native.clear();
        if (!owner || event.layer->instance_index >= owner->instances.size() ||
            !collect_native_execution_paths(*binding.entity, native) || native.empty() ||
            native.front()->polyline.points.empty() || native.back()->polyline.points.empty())
            return false;
        const Point &shift = owner->instances[event.layer->instance_index].shift;
        const Vec2d placed = unscale(shift) - input.source_plate_origin.head<2>();
        first = unscale(binding.entity->first_point()) + placed;
        last = unscale(binding.entity->last_point()) + placed;
    } else {
        if (binding.path.polyline.points.size() < 2) return false;
        first = unscale(input.tower_entry(event));
        last = unscale(binding.path.last_point());
    }
    return true;
}

// Four adjacent strips have at most 4! * 2^4 routes. Longer runs are split
// into bounded windows, carrying the chosen exit into the next window.
constexpr size_t route_window = 4;
struct RouteBlock {
    TowerBand *band;
    Vec2d from, to;
};
struct RouteOrder {
    std::array<size_t, route_window> indices{0, 1, 2, 3};
    unsigned reversed = 0;
};

std::optional<RouteOrder> shorter_route(const std::array<RouteBlock, route_window> &blocks, size_t count,
    const Vec2d &start, const Vec2d &finish, double speed, double exit_speed)
{
    unsigned fixed = 0;
    for (size_t i = 0; i < count; ++i)
        if (blocks[i].band->kind == TowerBandKind::OuterWall) fixed |= 1u << i;
    RouteOrder order, best;
    double original_mm = 0., original_seconds = 0., best_mm = 0.;
    do {
        for (unsigned mask = 0; mask < (1u << count); ++mask) {
            if (mask & fixed) continue;
            Vec2d last = start;
            double inside = 0.;
            for (size_t i = 0; i < count; ++i) {
                const size_t index = order.indices[i];
                const RouteBlock &block = blocks[index];
                const bool reverse = (mask & (1u << index)) != 0;
                inside += (last - (reverse ? block.to : block.from)).norm();
                last = reverse ? block.from : block.to;
            }
            const double exit = (last - finish).norm();
            const double length = inside + exit, seconds = inside / speed + exit / exit_speed;
            if (original_mm == 0.) {
                // Identity permutation in the original directions is evaluated first.
                if (length <= 0.01) return std::nullopt;
                original_mm = best_mm = length;
                original_seconds = seconds;
            } else if (length + 0.01 < original_mm && length < best_mm && seconds < original_seconds) {
                best = order;
                best.reversed = mask;
                best_mm = length;
            }
        }
    } while (std::next_permutation(order.indices.begin(), order.indices.begin() + count));
    if (best_mm == original_mm) return std::nullopt;
    return best;
}

bool valid_costs(std::initializer_list<double> values)
{
    return std::all_of(values.begin(), values.end(), [](double v) { return std::isfinite(v) && v >= 0.; });
}
}

std::optional<ExecutionOrderCost> execution_order_cost(const PrintConfig &config, const PreparedExecutionInput &input,
    const std::function<void()> &cancel)
{
    if (!input.tower_input || !input.tower_plan || input.transactions.empty() ||
        input.transactions.size() != input.plan.transactions.size() || config.travel_speed.values.empty() ||
        !valid_costs({config.machine_load_filament_time.value, config.machine_unload_filament_time.value,
                      config.machine_tool_change_time.value}))
        return std::nullopt;

    ExecutionOrderCost cost;
    if (!input.tower_plan->slots.empty())
        cost.tower_depth_mm = input.tower_plan->slots.back().maximum.y();
    cost.transactions = input.transactions.size();
    for (size_t i = 0; i < cost.transactions; ++i) {
        const auto &ledger = input.transactions[i];
        const auto &transaction = input.plan.transactions[i];
        if (!ledger.finalized_budget || ledger.id != transaction.id ||
            !valid_costs({ledger.device_flush_volume, ledger.tower_flush_volume, ledger.tower_purge_volume,
                          ledger.tower_brim_volume, ledger.tower_flush_credit}))
            return std::nullopt;
        cost.device_mm3 += ledger.device_flush_volume; // Already net of valid tower credit and the device minimum.
        cost.tower_mm3 += ledger.tower_flush_volume;   // Includes purge, structure and first-layer adhesion.
        cost.purge_mm3 += ledger.tower_purge_volume;
        cost.credit_mm3 += ledger.tower_flush_credit;
        cost.physical_switches += transaction.topology.has_action(FilamentChangeActionType::CrossNozzleSwitch);
        cost.resident_replacements += transaction.topology.has_action(FilamentChangeActionType::SameNozzleSwitch);
        cost.initializations += transaction.topology.requires_initialization_flush;
    }

    std::optional<Vec2d> position;
    std::optional<PlanId> previous_tower_transaction;
    size_t nozzle = size_t(input.plan.transactions.front().topology.next_physical_nozzle_id);
    // Straight connectors in plate-local XY. Seam search, firmware commands
    // and acceleration are resolved only later by the exporter/processor.
    const auto travel_to = [&](const Vec2d &target) {
        if (position) {
            const double length = (target - *position).norm();
            const double speed = config.travel_speed.get_at(nozzle);
            if (!std::isfinite(speed) || speed <= 0.) return false;
            cost.travel_mm += length;
            cost.motion_seconds += length / speed;
        }
        position = target;
        return true;
    };
    std::vector<const ExtrusionPath *> native;
    for (const auto &event : input.plan.events) {
        if (cancel) cancel();
        if (event.kind == ExecutionEventKind::Travel) {
            const auto move = std::find_if(input.moves.begin(), input.moves.end(),
                [&](const ExecutionMoveBinding &m) { return m.event_id == event.id; });
            if (move == input.moves.end() || !travel_to(move->target)) return std::nullopt;
            continue;
        }
        if (!event.deposition) continue;
        const auto &dep = *event.deposition;
        if (dep.path.index >= input.paths.size() || !event.transaction_id) return std::nullopt;
        const auto &binding = input.paths[dep.path.index];
        nozzle = dep.nozzle.physical_nozzle_id;
        Vec2d first, last;
        if (!path_endpoints(input, event, native, first, last)) return std::nullopt;
        if (!travel_to(first)) return std::nullopt;
        position = last;
        if (binding.tower_source) {
            if (!std::isfinite(binding.speed_mm_s) || binding.speed_mm_s <= 0.) return std::nullopt;
            double length = unscale_(binding.path.length());
            if (const auto *start = input.tower_start(event.id)) {
                // During candidate selection the export copy still contains the prefix.
                length -= unscale<double>(binding.path.first_point().distance_to(start->entry));
                cost.travel_mm += 2. * start->ironing_distance();
                cost.ironing_seconds += start->ironing_seconds();
            }
            cost.tower_seconds += length / binding.speed_mm_s;
            if (previous_tower_transaction != event.transaction_id) ++cost.tower_visits;
            previous_tower_transaction = event.transaction_id;
        }
    }
    cost.tower_seconds += cost.ironing_seconds;
    cost.motion_seconds += cost.tower_seconds + cost.physical_switches * config.machine_tool_change_time.value +
        (cost.initializations + cost.resident_replacements) * config.machine_load_filament_time.value +
        cost.resident_replacements * config.machine_unload_filament_time.value;
    if (!valid_costs({cost.device_mm3, cost.tower_mm3, cost.tower_depth_mm, cost.credit_mm3, cost.purge_mm3,
                      cost.travel_mm, cost.motion_seconds, cost.tower_seconds}))
        return std::nullopt;
    return cost;
}

TowerRouteChanges shorten_tower_routes(const PrintConfig &config, const PreparedExecutionInput &input,
    MultiDiameterTowerPlan &plan, const std::function<void()> &cancel)
{
    TowerRouteChanges changes;
    if (!input.tower_input || !input.tower_input->compact_structure || config.wipe_tower_no_sparse_layers.value ||
        config.travel_speed.values.empty() || plan.bands.empty()) return changes;

    struct Slot {
        TowerBand *band = nullptr;
        size_t position = invalid_index;
        bool contact = false;
        bool leader = false;
        PlanId follows = 0;
    };
    std::unordered_map<PlanId, Slot> slots;
    for (auto &band : plan.bands) slots.emplace(band.id, Slot{&band});
    for (size_t i = 0; i < plan.schedule.size(); ++i)
        if (plan.schedule[i].band_id) slots.at(plan.schedule[i].band_id).position = i;
    // A shorter connector must not separate an attached strip from its
    // original visit. Keep leaders in place and permute only siblings.
    if (!input.tower_input->grouped_support_anchors.empty()) {
        const auto &tower = *input.tower_input;
        const auto order = TowerPlanning::same_layer_support_order(tower, plan);
        for (PlanId id : order.leaders) slots.at(id).leader = true;
        for (const auto &[id, lead] : TowerPlanning::same_anchor_support_targets(tower, plan, order.before)) {
            slots.at(lead->id).leader = true;
            slots.at(id).follows = lead->id;
        }
    }
    // Protect both sides of a material boundary, including a lower grid
    // whose own path is marked as ordinary support.
    for (const auto &band : plan.bands)
        for (PlanId id : band.supporting_bands)
            if (slots.at(id).band->filament_id != band.filament_id)
                slots.at(id).contact = slots.at(band.id).contact = true;

    const auto &events = input.plan.events;
    const auto movable = [&](const ExecutionEvent &event) -> const Slot * {
        if (!event.deposition || event.deposition->role != RegionRole::Tower || !event.transaction_id) return nullptr;
        const auto &ref = input.paths.at(event.deposition->path.index).tower_source;
        if (!ref || ref->lifecycle || ref->path_index != 0 || ref->purge || ref->brim) return nullptr;
        const Slot &slot = slots.at(ref->band_id);
        const TowerBand &band = *slot.band;
        if (slot.contact || slot.position == invalid_index || band.demand_id || band.span.bottom_z <= EPSILON ||
            band.support_driven || band.paths.size() != 1) return nullptr;
        const auto &part = band.paths.front();
        if (part.path.polyline.points.size() < 2) return nullptr;
        if (band.kind == TowerBandKind::OuterWall) {
            // An automatic closed wall can sit on either side of the fill.
            // Its entry, direction and order relative to other walls stay fixed.
            return input.tower_input->wall_filament == invalid_tool && part.kind == TowerPathKind::OuterWall &&
                   part.path.polyline.is_closed() ? &slot : nullptr;
        }
        return part.kind == TowerPathKind::SupportFill && part.path.can_reverse() &&
               !part.path.polyline.is_closed() ? &slot : nullptr;
    };

    std::vector<const ExtrusionPath *> native;
    size_t changed_exit = invalid_index;
    Vec2d exit_point;
    for (size_t next = 1; next + 1 < events.size();) {
        if (cancel) cancel();
        const size_t begin = next++;
        const auto &first = events[begin], &left = events[begin - 1];
        const Slot *head = movable(first);
        // Keep every device change position and purge prefix exactly as frozen.
        if (!head || !left.deposition || left.transaction_id != first.transaction_id) continue;
        std::array<RouteBlock, route_window> blocks;
        size_t count = 0;
        bool wall = false;
        for (; count < route_window && begin + count < events.size(); ++count) {
            const auto &event = events[begin + count];
            const Slot *slot = movable(event);
            if (!slot || slot->position != head->position + count || event.print_z != first.print_z ||
                event.transaction_id != first.transaction_id || slot->band->before_event_id != head->band->before_event_id ||
                slot->follows != head->follows || (count && (slot->leader || head->leader)) ||
                slot->band->filament_id != head->band->filament_id ||
                event.deposition->nozzle.physical_nozzle_id != first.deposition->nozzle.physical_nozzle_id) break;
            if (slot->band->kind == TowerBandKind::OuterWall) {
                if (wall) break;
                wall = true;
            }
            const auto &path = slot->band->paths.front().path;
            blocks[count] = {slot->band, unscale(path.first_point()), unscale(path.last_point())};
        }
        next = begin + count;
        if (next == events.size() || (wall && count == 1)) continue;
        const auto &right = events[next];
        if (!right.deposition || (config.wipe_tower_wipe_before_nozzle_change.value &&
            right.transaction_id != first.transaction_id)) continue;
        Vec2d start, finish, unused;
        if (changed_exit == begin - 1) start = exit_point;
        else if (!path_endpoints(input, left, native, unused, start)) continue;
        if (!path_endpoints(input, right, native, finish, unused)) continue;
        const double speed = config.travel_speed.get_at(first.deposition->nozzle.physical_nozzle_id);
        const double exit_speed = config.travel_speed.get_at(right.deposition->nozzle.physical_nozzle_id);
        if (!(speed > 0.) || !(exit_speed > 0.)) continue;
        const auto route = shorter_route(blocks, count, start, finish, speed, exit_speed);
        if (!route) continue;

        bool reordered = false;
        for (size_t i = 0; i < count; ++i) {
            const size_t index = route->indices[i];
            TowerBand &band = *blocks[index].band;
            reordered |= i != index;
            plan.schedule[head->position + i].band_id = band.id;
            if (route->reversed & (1u << index)) {
                band.paths.front().path.reverse();
                changes.reversed_support_ids.push_back(band.id);
            }
        }
        ++changes.groups;
        if (reordered) ++changes.reordered_groups;
        changed_exit = next - 1;
        exit_point = unscale(blocks[route->indices[count - 1]].band->paths.front().path.last_point());
    }
    return changes;
}

// mm3, below typical exported-E rounding over a visit.
constexpr double order_volume_tolerance = 0.01;

bool preserves_execution_order_cost(const ExecutionOrderCost &candidate, const ExecutionOrderCost &baseline)
{
    return candidate.initializations == baseline.initializations &&
        candidate.transactions <= baseline.transactions && candidate.physical_switches <= baseline.physical_switches &&
        candidate.tower_depth_mm <= baseline.tower_depth_mm + 0.001 &&
        candidate.motion_seconds <= baseline.motion_seconds + 0.1 &&
        candidate.device_mm3 <= baseline.device_mm3 + order_volume_tolerance &&
        candidate.tower_mm3 <= baseline.tower_mm3 + order_volume_tolerance;
}

bool improves_execution_order_cost(const ExecutionOrderCost &candidate, const ExecutionOrderCost &baseline)
{
    // The tower and device ledgers already include effective purge and credits.
    return preserves_execution_order_cost(candidate, baseline) &&
        candidate.device_mm3 + candidate.tower_mm3 + order_volume_tolerance < baseline.device_mm3 + baseline.tower_mm3;
}

} // namespace Slic3r::MultiDiameter
