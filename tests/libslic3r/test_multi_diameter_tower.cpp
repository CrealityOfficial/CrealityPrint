#include <catch2/catch.hpp>

#include <algorithm>
#include <cmath>
#include <iterator>
#include <map>
#include <string_view>

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/FDM/WipeTowerMultiDiameterSupport.hpp"

using namespace Slic3r;
using namespace Slic3r::MultiDiameter;

namespace {

TowerPlanningInput watch_tower()
{
    TowerPlanningInput input;
    input.stamp = {plan_schema_version, 1, 1};
    input.layout.width = 40.;
    input.layout.origin = Vec2d(10., 10.);
    const coord_t bed_size = scaled<coord_t>(250.);
    input.bed_area = {ExPolygon{{0, 0}, {bed_size, 0}, {bed_size, bed_size}, {0, bed_size}}};
    for (unsigned filament = 0; filament != 3; ++filament)
        input.materials.push_back({{filament, 0, 0.2, {0.04, 0.15}}, 1, 0.22, 0.10, 1.});
    return input;
}

void add_visit(TowerPlanningInput &input, double z, unsigned filament, double volume)
{
    const PlanId visit = input.anchors.size() + 1;
    input.anchors.push_back({visit, z, filament});
    input.demands.push_back({100 + visit, 200 + visit, visit, filament, volume});
}

MultiDiameterTowerPlan build(const TowerPlanningInput &input)
{
    auto result = build_multi_diameter_tower_plan(input);
    if (const auto *error = std::get_if<PlanError>(&result))
        FAIL("Tower planning failed at " << error->task_id << ": " << error->message);
    auto plan = std::get<MultiDiameterTowerPlan>(std::move(result));
    if (const auto error = validate_multi_diameter_tower_plan(input, plan))
        FAIL("Tower validation failed at " << error->task_id << ": " << error->message);
    return plan;
}

void check_visits(const TowerPlanningInput &input, const MultiDiameterTowerPlan &plan)
{
    REQUIRE(plan.reservations.size() == input.demands.size());
    REQUIRE(plan.purge.size() == input.demands.size() + input.auxiliary_demands.size());
    std::vector<PlanId> anchors_seen;
    std::map<PlanId, size_t> anchor_indices, band_indices;
    for (size_t i = 0; i < plan.schedule.size(); ++i) {
        const auto &event = plan.schedule[i];
        if (event.anchor_id) {
            anchors_seen.push_back(event.anchor_id);
            anchor_indices.emplace(event.anchor_id, i);
        } else {
            band_indices.emplace(event.band_id, i);
        }
    }
    REQUIRE(anchors_seen.size() == input.anchors.size());
    for (size_t i = 0; i < input.anchors.size(); ++i)
        REQUIRE(anchors_seen[i] == input.anchors[i].event_id);
    for (const auto &demand : input.demands) {
        const auto found = std::find_if(input.anchors.begin(), input.anchors.end(),
            [&](const auto &anchor) { return anchor.event_id == demand.before_event_id; });
        REQUIRE(found != input.anchors.end());
        const auto &anchor = *found;
        CAPTURE(anchor.event_id, demand.id, anchor.print_z, anchor.filament_id);
        const auto reservation = std::find_if(plan.reservations.begin(), plan.reservations.end(),
            [&](const auto &entry) { return entry.demand_id == demand.id; });
        REQUIRE(reservation != plan.reservations.end());
        double actual = 0.;
        for (const auto &band : plan.bands) {
            if (band.demand_id != demand.id)
                continue;
            REQUIRE(band.filament_id == anchor.filament_id);
            REQUIRE(band.before_event_id == anchor.event_id);
            REQUIRE(band.span.top_z == Approx(anchor.print_z));
            REQUIRE(band_indices.at(band.id) < anchor_indices.at(anchor.event_id));
            if (found != input.anchors.begin() && std::prev(found)->print_z == anchor.print_z)
                REQUIRE(band_indices.at(band.id) > anchor_indices.at(std::prev(found)->event_id));
            Polylines lines;
            for (const auto &stroke : band.paths) {
                lines.push_back(stroke.path.polyline);
                if (stroke.kind == TowerPathKind::Purge)
                    actual += stroke.path.total_volume() * input.materials[anchor.filament_id].extrusion_multiplier;
            }
            REQUIRE(diff_pl(lines, reservation->area).empty());
        }
        const auto ledger = std::find_if(plan.purge.begin(), plan.purge.end(),
            [&](const auto &entry) { return entry.demand_id == demand.id; });
        REQUIRE(ledger != plan.purge.end());
        REQUIRE(ledger->transaction_id == demand.transaction_id);
        REQUIRE(ledger->required_volume == Approx(demand.required_volume));
        REQUIRE(ledger->actual_volume == Approx(actual));
        REQUIRE(actual + EPSILON >= demand.required_volume);
    }
}

void check_disjoint_visits(const MultiDiameterTowerPlan &plan)
{
    for (size_t i = 0; i < plan.reservations.size(); ++i) {
        const auto &first = plan.reservations[i];
        REQUIRE_FALSE(first.area.empty());
        for (size_t j = i + 1; j < plan.reservations.size(); ++j) {
            const auto &second = plan.reservations[j];
            if (first.span.top_z == second.span.top_z)
                REQUIRE(intersection_ex(first.area, second.area).empty());
        }
    }
}

} // namespace

TEST_CASE("Tower signature preserves adjacent flow values and individual path coordinates", "[MultiDiameter][TowerSlots]")
{
    auto input = watch_tower();
    add_visit(input, 0.1, 0, 2.);
    const auto result = build_multi_diameter_tower_plan(input);
    REQUIRE(std::holds_alternative<MultiDiameterTowerPlan>(result));
    auto plan = std::get<MultiDiameterTowerPlan>(result);
    const auto original = plan.signature;
    SECTION("One representable step in the material multiplier") {
        auto &flow = input.materials.front().extrusion_multiplier;
        flow = std::nextafter(flow, 2.);
    }
    SECTION("One scaled coordinate unit in a tower path") {
        REQUIRE_FALSE(plan.bands.empty());
        REQUIRE_FALSE(plan.bands.front().paths.empty());
        ++plan.bands.front().paths.front().path.polyline.points.front().x();
    }
    CHECK(TowerPlanning::signature(input, plan) != original);
}

TEST_CASE("Repeated tower coverage uses exact paths and keeps each slot union unchanged", "[MultiDiameter][TowerSlots]")
{
    std::vector<TowerBand> bands;
    const auto append = [&](double x, float width, double bend, bool split = false) {
        auto &band = bands.emplace_back();
        ExtrusionPath path(erWipeTower, 0.04, width, 0.1f);
        const auto xy = [&](double dx, double y) { return Point::new_scale(x + dx, y); };
        path.polyline.points = {xy(0., 0.), xy(4., 0.), xy(4., bend)};
        if (split) {
            band.paths.push_back({TowerPathKind::Purge, path});
            path.polyline.points = {xy(4., bend)};
        }
        path.polyline.points.push_back(xy(0., 4.));
        path.polyline.points.push_back(xy(0., 0.));
        band.paths.push_back({TowerPathKind::SupportFill, std::move(path)});
    };
    for (int i = 0; i < 12; ++i) {
        for (int repeat = 0; repeat < 3; ++repeat)
            append(i, 0.4f, 4.);
        append(i, 0.6f, 4.);
        append(i, 0.4f, 3.);
        append(i, 0.4f, 3., true);
    }
    append(0., 0.4f, 4.);
    TowerPlanning::SlotCoverage coverage;
    ExPolygons expected;
    for (auto &band : bands) {
        Polygons swept;
        for (const auto &part : band.paths)
            part.path.polygons_covered_by_width(swept, 0.f);
        band.area = union_ex(swept);
        REQUIRE(coverage.sweep(band) == band.area);
        expected = union_ex(expected, band.area);
        coverage.add(band);
        REQUIRE(coverage.area == expected);
    }
}

TEST_CASE("Square tower width includes all slot gaps and uses the widest active wall", "[MultiDiameter][TowerWidth]")
{
    TowerLayout layout;
    layout.width = 40.;
    layout.slot_gap = 1.;
    REQUIRE(suggested_tower_width(layout, {}) == 0.);
    std::vector<TowerSlot> slots(4);
    const double depths[] = {48.755, 9.288, 11.083, 9.288};
    double y = 0.;
    for (size_t i = 0; i < slots.size(); ++i) {
        slots[i].minimum.y() = y;
        slots[i].maximum.y() = y + depths[i];
        slots[i].wall_width = i == 0 ? 0.225 : 0.45;
        y = slots[i].maximum.y() + layout.slot_gap;
    }
    REQUIRE(suggested_tower_width(layout, slots) == Approx(57.15));
    slots.back().wall_width = 0.60;
    REQUIRE(suggested_tower_width(layout, slots) == Approx(57.60));
}

TEST_CASE("Both tower widths are checked at the same bed position", "[MultiDiameter][TowerWidth]")
{
    auto input = watch_tower();
    input.layout.automatic_width = true;
    input.layout.configured_width = input.layout.width;
    for (unsigned filament : {0u, 1u, 2u})
        add_visit(input, 0.10, filament, 90.);
    const auto original = build(input);
    const double width = suggested_tower_width(input.layout, original.slots);
    REQUIRE(width > input.layout.width);
    auto candidate = input;
    REQUIRE_FALSE(resolve_tower_width(candidate));
    REQUIRE(candidate.layout.width == Approx(width));
    const auto square = build(candidate);
    REQUIRE(square.slots.back().maximum.y() < original.slots.back().maximum.y());
    check_visits(candidate, square);

    SECTION("A non-rib tower keeps its configured width for the same demand") {
        auto fixed = input;
        fixed.layout.automatic_width = false;
        REQUIRE_FALSE(resolve_tower_width(fixed));
        CHECK(fixed.layout.width == input.layout.configured_width);
    }
    SECTION("A depth-limited baseline can still supply a feasible width") {
        input.layout.maximum_depth = candidate.layout.maximum_depth = square.slots.back().maximum.y() + 0.01;
        double suggested = 0.;
        const auto result = build_multi_diameter_tower_plan(input, {}, nullptr, nullptr, &suggested);
        REQUIRE(std::holds_alternative<PlanError>(result));
        REQUIRE(std::get<PlanError>(result).tower_order_failure == TowerOrderFailure::Capacity);
        REQUIRE(suggested == Approx(width));
        check_visits(candidate, build(candidate));
    }
    SECTION("A wider candidate crosses a bed edge which the baseline clears") {
        const coord_t right = scaled<coord_t>(input.layout.origin.x() + input.layout.width + 0.1);
        const coord_t back = scaled<coord_t>(200.);
        input.bed_area = {ExPolygon{{0, 0}, {right, 0}, {right, back}, {0, back}}};
        candidate = input;
        REQUIRE_FALSE(resolve_tower_width(candidate));
        REQUIRE(candidate.layout.width == Approx(width));
        check_visits(input, build(input));
        const auto result = build_multi_diameter_tower_plan(candidate);
        REQUIRE(std::holds_alternative<PlanError>(result));
        REQUIRE(std::get<PlanError>(result).tower_order_failure == TowerOrderFailure::BedBoundary);
    }
}

TEST_CASE("Placed tower bands are checked against the bed before gathering model obstacles", "[MultiDiameter][TowerPlacementOrder]")
{
    auto input = watch_tower();
    add_visit(input, 0.10, 0, 20.);
    bool collected = false;
    const auto collect = [&](const MultiDiameterTowerPlan &plan) -> ValidationResult {
        collected = true;
        const TowerBand &band = plan.bands.front();
        input.obstacles.push_back({band.area, band.span});
        return std::nullopt;
    };

    SECTION("Outside the bed needs no model geometry") {
        input.layout.origin = Vec2d(249., 10.);
        const auto result = build_multi_diameter_tower_plan(input, {}, nullptr, nullptr, nullptr, collect);
        REQUIRE_FALSE(collected);
        REQUIRE(std::get<PlanError>(result).tower_order_failure == TowerOrderFailure::BedBoundary);
    }
    SECTION("Model extrusion at the same height blocks a legal tower") {
        const auto result = build_multi_diameter_tower_plan(input, {}, nullptr, nullptr, nullptr, collect);
        REQUIRE(collected);
        REQUIRE(std::get<PlanError>(result).tower_order_failure == TowerOrderFailure::Obstacle);
    }
    SECTION("A rotated tower fits even when its bounding box crosses the bed boundary") {
        input.layout.origin = Vec2d(60., 60.);
        input.layout.rotation_degrees = 45.;
        const auto reference = build(input);
        input.bed_area = offset_ex(reference.footprint, float(scaled<double>(1.)));
        REQUIRE_FALSE(diff_ex(Polygons{get_extents(reference.footprint).polygon()}, input.bed_area).empty());
        const auto result = build_multi_diameter_tower_plan(input, {}, nullptr, nullptr, nullptr,
            [&](const MultiDiameterTowerPlan &) -> ValidationResult { collected = true; return std::nullopt; });
        REQUIRE(collected);
        REQUIRE(std::holds_alternative<MultiDiameterTowerPlan>(result));
    }
}

TEST_CASE("Watch tower reserves one separate XY segment per transaction at the same actual Z", "[MultiDiameter][TowerSlots]")
{
    auto input = watch_tower();
    for (unsigned filament : {1u, 2u, 0u})
        add_visit(input, 0.250, filament, 45.);
    auto plan = build(input);
    check_visits(input, plan);
    check_disjoint_visits(plan);
    REQUIRE(plan.slots.size() == 1);
    for (const auto &reservation : plan.reservations)
        REQUIRE(reservation.slot == 0);

    SECTION("Coalescing fits the three obligations in less total tower depth") {
        input.allow_shared_primary_slots = false;
        const auto separate = build(input);
        REQUIRE(separate.slots.size() == 3);
        REQUIRE(plan.slots.back().maximum.y() < separate.slots.back().maximum.y());
        check_visits(input, separate);
    }
    SECTION("The measured area of each band is checked even with a matching signature") {
        auto &band = plan.bands.back();
        translate(band.area, Point::new_scale(0., 0.5));
        plan.signature = TowerPlanning::signature(input, plan);
        const auto failure = validate_multi_diameter_tower_plan(input, plan);
        REQUIRE(failure.has_value());
        CHECK(failure->code == PlanErrorCode::InvalidReference);
        CHECK(failure->task_id == band.id);
    }
    SECTION("Forged overlapping XY reservations are rejected") {
        plan.reservations.back().area = plan.reservations.front().area;
        plan.signature = TowerPlanning::signature(input, plan);
        const auto failure = validate_multi_diameter_tower_plan(input, plan);
        REQUIRE(failure.has_value());
        REQUIRE(failure->code != PlanErrorCode::StalePlan);
    }
    SECTION("A segment cannot silently claim an adjacent transaction's deposited area") {
        auto band = std::find_if(plan.bands.begin(), plan.bands.end(),
            [](const auto &entry) { return entry.interior_y_begin_mm > 0.; });
        REQUIRE(band != plan.bands.end());
        band->interior_y_begin_mm = 0.;
        plan.signature = TowerPlanning::signature(input, plan);
        const auto failure = validate_multi_diameter_tower_plan(input, plan);
        REQUIRE(failure.has_value());
        REQUIRE(failure->code != PlanErrorCode::StalePlan);
    }
    SECTION("Another transaction cannot take credit for an identical purge volume") {
        std::swap(plan.purge.front().transaction_id, plan.purge.back().transaction_id);
        plan.signature = TowerPlanning::signature(input, plan);
        const auto failure = validate_multi_diameter_tower_plan(input, plan);
        REQUIRE(failure.has_value());
        REQUIRE(failure->code == PlanErrorCode::InvalidTransaction);
    }
    SECTION("Same-height purge cannot be shifted before a previous model or support visit") {
        const auto &next = input.demands[1];
        const auto band = std::find_if(plan.bands.begin(), plan.bands.end(),
            [&](const auto &entry) { return entry.demand_id == next.id; });
        REQUIRE(band != plan.bands.end());
        const auto event = std::find_if(plan.schedule.begin(), plan.schedule.end(),
            [&](const auto &entry) { return entry.band_id == band->id; });
        const auto anchor = std::find_if(plan.schedule.begin(), plan.schedule.end(),
            [&](const auto &entry) { return entry.anchor_id == input.anchors.front().event_id; });
        REQUIRE(event != plan.schedule.end());
        REQUIRE(anchor < event);
        std::rotate(anchor, event, event + 1);
        plan.signature = TowerPlanning::signature(input, plan);
        const auto failure = validate_multi_diameter_tower_plan(input, plan);
        REQUIRE(failure.has_value());
        REQUIRE(failure->code == PlanErrorCode::InvalidTransaction);
    }
}

TEST_CASE("Tower rechecks shared depth after allocating a structural purge", "[MultiDiameter][TowerSlots]")
{
    auto input = watch_tower();
    for (unsigned filament : {0u, 1u, 2u})
        add_visit(input, 0.125, filament, 2.);
    for (unsigned filament : {3u, 4u}) {
        input.materials.push_back({{filament, 0, 0.2, {0.04, 0.15}}, 2, 0.22, 0.10, 1.});
        add_visit(input, 0.125, filament, 2.);
    }
    const auto compact = build(input);
    REQUIRE(compact.slots.size() == 2);
    const auto wall = std::find_if(compact.bands.begin(), compact.bands.end(), [&](const auto &band) {
        return band.kind == TowerBandKind::OuterWall && compact.slots[band.slot].adhesion_category == 1;
    });
    REQUIRE(wall != compact.bands.end());
    const auto &slot = compact.slots[wall->slot];
    const TowerBandReference target{wall->id, slot.adhesion_category, slot.nozzle_diameter, slot.lane,
        wall->kind, wall->filament_id, wall->span};
    input.auxiliary_demands.push_back({301, 401, target, 0.5});

    SECTION("Existing wall capacity absorbs a small budget while keeping both groups shared") {
        const auto plan = build(input);
        REQUIRE(plan.slots.size() == compact.slots.size());
        REQUIRE(plan.slots.back().maximum.y() == Approx(compact.slots.back().maximum.y()));
        const auto ledger = std::find_if(plan.purge.begin(), plan.purge.end(),
            [](const auto &entry) { return entry.demand_id == 301; });
        REQUIRE(ledger != plan.purge.end());
        REQUIRE(ledger->transaction_id == 401);
        REQUIRE(ledger->actual_volume + EPSILON >= 0.5);
    }
    SECTION("Excess wall depth retries just its group from the primary obligations") {
        input.auxiliary_demands.front().required_volume = 4.;
        std::optional<TowerSlotGroup> retry_group;
        auto rejected = build_multi_diameter_tower_plan(input, {}, nullptr, &retry_group);
        REQUIRE(std::holds_alternative<PlanError>(rejected));
        REQUIRE(retry_group.has_value());
        REQUIRE(retry_group->first == slot.adhesion_category);
        REQUIRE(retry_group->second == slot.nozzle_diameter);
        input.auxiliary_demands.clear();
        input.individual_slot_groups.insert(*retry_group);
        const auto replay = build(input);
        check_visits(input, replay);
        REQUIRE(replay.slots.size() == 4);
        for (const auto &other : replay.slots)
            if (other.adhesion_category != slot.adhesion_category)
                REQUIRE(other.lane == 0);
    }
}

TEST_CASE("Tower preserves repeated visits, legal subsequent heights and immutable anchor order", "[MultiDiameter][TowerSlots]")
{
    auto input = watch_tower();
    input.layout.rotation_degrees = 15.;
    input.layout.origin = Vec2d(50., 10.);
    input.materials[1].extrusion_multiplier = 0.95;
    add_visit(input, 0.250, 1, 30.);
    add_visit(input, 0.250, 2, 45.);
    add_visit(input, 0.250, 1, 17.);
    add_visit(input, 0.325, 2, 22.);
    auto plan = build(input);
    check_visits(input, plan);
    check_disjoint_visits(plan);
    REQUIRE(plan.slots.size() == 1);
    const auto &upper = plan.reservations.back();
    REQUIRE(upper.span.bottom_z == Approx(0.250));
    REQUIRE(upper.span.top_z == Approx(0.325));
}

TEST_CASE("A retained source anchor supports higher tower paths without supplying purge credit",
          "[MultiDiameter][TowerStructure]")
{
    auto input = watch_tower();
    add_visit(input, 0.10, 0, 12.);
    add_visit(input, 0.20, 0, 0.);
    add_visit(input, 0.30, 1, 12.);
    const auto plan = build(input);
    check_visits(input, plan);
    const auto structural = std::find_if(plan.bands.begin(), plan.bands.end(),
        [](const TowerBand &band) { return band.demand_id == 102; });
    REQUIRE(structural != plan.bands.end());
    CHECK(structural->purge_volume == 0.);
    CHECK(structural->effective_volume > 0.);
    CHECK(std::none_of(structural->paths.begin(), structural->paths.end(),
        [](const TowerPath &path) { return path.kind == TowerPathKind::Purge; }));
    CHECK(std::any_of(plan.bands.begin(), plan.bands.end(), [&](const TowerBand &band) {
        return std::find(band.supporting_bands.begin(), band.supporting_bands.end(), structural->id) != band.supporting_bands.end();
    }));

    auto forged = plan;
    auto &band = *std::find_if(forged.bands.begin(), forged.bands.end(), [&](const TowerBand &entry) {
        return entry.id == structural->id;
    });
    band.paths.front().kind = TowerPathKind::Purge;
    const auto error = validate_multi_diameter_tower_plan(input, forged);
    REQUIRE(error);
    CHECK(error->code == PlanErrorCode::InvalidTransaction);
}

TEST_CASE("A continuing filament prints its model before support at the next same-layer purge",
          "[MultiDiameter][TowerStructure]")
{
    auto input = watch_tower();
    input.materials.resize(2);
    input.materials[1] = {{1, 1, 0.4, {0.08, 0.28}}, 1, 0.45, 0.20, 1.};
    input.common_shell = input.fixed_shell = true;
    input.shell_filament = 1;
    input.shell_adhesion_category = 1;
    input.anchors = {{1, 0.10, 0}, {2, 0.20, 0}, {3, 0.20, 0}};
    const double incoming_volume = GENERATE(0., 15.);
    CAPTURE(incoming_volume);
    add_visit(input, 0.20, 1, incoming_volume);
    add_visit(input, 0.30, 0, 15.); // Requires a support layer at 0.20 on the fine nozzle.
    auto plan = build(input);
    check_visits(input, plan);

    const auto fill = std::find_if(plan.bands.begin(), plan.bands.end(), [](const TowerBand &band) {
        return band.kind == TowerBandKind::Interior && band.span.top_z == 0.20 && band.filament_id == 0;
    });
    REQUIRE(fill != plan.bands.end());
    REQUIRE(fill->demand_id == 0);
    CHECK(fill->purge_volume == 0.);
    const auto event = std::find_if(plan.schedule.begin(), plan.schedule.end(),
        [&](const auto &e) { return e.band_id == fill->id; });
    REQUIRE(event != plan.schedule.end());
    REQUIRE(std::next(event) != plan.schedule.end());
    if (incoming_volume == 0.) {
        CHECK(fill->before_event_id == 2);
        CHECK(std::next(event)->anchor_id == 2);
    } else {
        CHECK(fill->before_event_id == 4);
        REQUIRE(std::distance(plan.schedule.begin(), event) >= 2);
        CHECK(std::prev(event, 2)->anchor_id == 2);
        CHECK(std::prev(event)->anchor_id == 3);
        CHECK(std::any_of(plan.bands.begin(), plan.bands.end(), [&](const TowerBand &band) {
            return band.id == std::next(event)->band_id && band.demand_id == input.demands.front().id;
        }));

        // Moving the fill back inside the model run must fail even with a fresh signature.
        std::iter_swap(event, std::prev(event));
        plan.signature = TowerPlanning::signature(input, plan);
        const auto error = validate_multi_diameter_tower_plan(input, plan);
        REQUIRE(error);
        CHECK(error->code == PlanErrorCode::InvalidEvent);
    }
}

TEST_CASE("Continuing material can finish a late support strip on its first outgoing change",
          "[MultiDiameter][TowerStructure]")
{
    auto input = watch_tower();
    input.materials.resize(2);
    input.materials[1] = {{1, 1, 0.4, {0.08, 0.28}}, 1, 0.45, 0.20, 1.};
    input.common_shell = input.fixed_shell = true;
    input.shell_filament = 1;
    input.shell_adhesion_category = 1;
    const double z = std::nextafter(0.20, 0.);
    input.anchors = {{1, 0.10, 0}, {2, z, 0}, {3, z, 0}};
    add_visit(input, z, 1, 15.);
    add_visit(input, 0.30, 0, 15.);

    const auto original = build(input);
    const auto before = TowerPlanning::tower_visit_summary(input, original);
    REQUIRE(before.split_groups == 0);
    REQUIRE(before.material_returns == 1);
    REQUIRE(before.split_anchors == std::set<PlanId>{2});
    input.grouped_support_anchors = before.split_anchors;
    const auto targets = TowerPlanning::same_layer_support_order(input, original).before;
    REQUIRE(targets.size() == 1);
    CHECK(targets.begin()->second->event_id == 4);

    SECTION("Finish both source paths before going to the tower, then purge the next material") {
        auto plan = build(input);
        check_visits(input, plan);
        const auto after = TowerPlanning::tower_visit_summary(input, plan);
        CHECK(after.material_returns == 0);
        // The next layer still starts with a purge, so the total tower trips stay equal.
        CHECK(after.entries == before.entries);
        CHECK(after.split_groups == 0);
        const auto fill = std::find_if(plan.bands.begin(), plan.bands.end(),
            [&](const auto &b) { return b.id == targets.begin()->first; });
        REQUIRE(fill != plan.bands.end());
        CHECK(fill->span.top_z == 0.20);
        CHECK(fill->before_event_id == 4);
        CHECK(fill->demand_id == 0);
        const auto event = std::find_if(plan.schedule.begin(), plan.schedule.end(),
            [&](const auto &e) { return e.band_id == fill->id; });
        REQUIRE(event != plan.schedule.end());
        REQUIRE(event != plan.schedule.begin());
        REQUIRE(std::next(event) != plan.schedule.end());
        CHECK(event->print_z == z);
        CHECK(std::prev(event)->anchor_id == 3);
        CHECK(std::next(event)->filament_id == 1);
        std::iter_swap(event, std::prev(event));
        plan.signature = TowerPlanning::signature(input, plan);
        REQUIRE(validate_multi_diameter_tower_plan(input, plan));
    }
    SECTION("Two free lanes can finish on the same outgoing change") {
        auto paired = original;
        auto strip = std::find_if(paired.schedule.begin(), paired.schedule.end(),
            [&](const auto &event) { return event.band_id == targets.begin()->first; });
        REQUIRE(strip != paired.schedule.end());
        auto extra = paired.bands.at(strip->band_id - 1);
        extra.id = paired.bands.size() + 1;
        auto slot = paired.slots.at(extra.slot);
        extra.slot = paired.slots.size();
        paired.slots.push_back(slot);
        paired.bands.push_back(extra);
        paired.schedule.insert(std::next(strip), {0, extra.id, extra.span.top_z, extra.filament_id});
        CHECK(TowerPlanning::tower_visit_summary(input, paired).split_anchors == before.split_anchors);
        const auto moved = TowerPlanning::same_layer_support_order(input, paired).before;
        REQUIRE(moved.size() == 2);
        CHECK(moved.at(extra.id) == moved.at(targets.begin()->first));
        SECTION("A shell lane stays in place") { paired.bands.back().slot = paired.shell_slot; }
        SECTION("A reserved lane stays in place") { paired.bands.back().demand_id = 900; }
        CHECK(TowerPlanning::tower_visit_summary(input, paired).split_anchors.empty());
    }
    SECTION("A late strip next to a contact must stay in that tower visit") {
        auto paired = original;
        auto strip = std::find_if(paired.schedule.begin(), paired.schedule.end(),
            [&](const auto &event) { return event.band_id == targets.begin()->first; });
        REQUIRE(strip != paired.schedule.end());
        const auto band = std::find_if(paired.bands.begin(), paired.bands.end(),
            [&](const auto &b) { return b.id == strip->band_id; });
        REQUIRE(band != paired.bands.end());
        auto contact = *band;
        contact.id = paired.bands.back().id + 1;
        contact.span.top_z = std::nextafter(contact.span.top_z, 1.);
        contact.paths.front().kind = TowerPathKind::MaterialContact;
        paired.bands.push_back(contact);
        paired.schedule.insert(std::next(strip), {0, contact.id, contact.span.top_z, contact.filament_id});
        CHECK(TowerPlanning::tower_visit_summary(input, paired).split_anchors.empty());
        CHECK(TowerPlanning::same_layer_support_order(input, paired).before.empty());
    }
    SECTION("A real outgoing change and a single continuing source run are required") {
        SECTION("No incoming purge") { input.demands.front().required_volume = 0.; }
        SECTION("The previous layer ended on another material") { input.anchors.front().filament_id = 1; }
        SECTION("The next material starts at a different height") { input.anchors[3].print_z = 0.21; }
        SECTION("The first material has another real source visit") {
            input.anchors.insert(input.anchors.begin() + 4, {6, z, 0});
        }
        CHECK(TowerPlanning::same_layer_support_order(input, original).before.empty());
    }
}

TEST_CASE("Same-layer tower support follows its incoming purge without changing bead heights",
          "[MultiDiameter][TowerStructure]")
{
    auto input = watch_tower();
    input.materials.resize(2);
    input.materials[1] = {{1, 1, 0.4, {0.08, 0.28}}, 1, 0.45, 0.20, 1.};
    input.common_shell = input.fixed_shell = true;
    input.shell_filament = 1;
    input.shell_adhesion_category = 1;
    input.allow_shared_primary_slots = false;
    const double z = GENERATE(std::nextafter(0.20, 0.), std::nextafter(0.20, 1.), 0.20001);
    CAPTURE(z);
    add_visit(input, z, 1, 15.);
    add_visit(input, z, 0, 15.);
    add_visit(input, 0.30, 0, 15.);
    add_visit(input, 0.30, 0, 15.); // A separate fine-nozzle lane needs support at 0.10 + 0.10.

    auto original = build(input);
    const auto before = TowerPlanning::tower_visit_summary(input, original);
    const auto fill = std::find_if(original.bands.begin(), original.bands.end(), [](const TowerBand &band) {
        return band.kind == TowerBandKind::Interior && !band.demand_id && band.span.top_z == 0.20;
    });
    REQUIRE(fill != original.bands.end());
    if (z == 0.20001) {
        CHECK(before.split_anchors.empty());
        input.grouped_support_anchors.insert(2);
        CHECK(TowerPlanning::same_layer_support_order(input, original).before.empty());
        return;
    }
    REQUIRE(before.split_anchors == std::set<PlanId>{2});
    if (z > 0.20) {
        // The early strip can own an auxiliary purge until its visit has been replayed.
        const auto &slot = original.slots[fill->slot];
        const TowerBandReference target{fill->id, slot.adhesion_category, slot.nozzle_diameter, slot.lane,
            fill->kind, fill->filament_id, fill->span};
        input.auxiliary_demands.push_back({501, 601, target, 1.});
        const auto reserved = build(input);
        const auto trial = TowerPlanning::tower_visit_summary(input, reserved);
        CHECK(trial.split_anchors == before.split_anchors);
        input.grouped_support_anchors = trial.split_anchors;
        CHECK(TowerPlanning::same_layer_support_order(input, reserved).before.empty());
        input.auxiliary_demands.clear();
        CHECK(TowerPlanning::same_layer_support_order(input, original).before.count(fill->id) == 1);
    }
    input.grouped_support_anchors = before.split_anchors;
    auto plan = build(input);
    check_visits(input, plan);
    const auto after = TowerPlanning::tower_visit_summary(input, plan);
    CHECK(after.split_groups + 1 == before.split_groups);
    CHECK(after.entries <= before.entries);
    const auto joined = std::find_if(plan.bands.begin(), plan.bands.end(),
        [&](const TowerBand &band) { return band.id == fill->id; });
    REQUIRE(joined != plan.bands.end());
    CHECK(joined->span.top_z == fill->span.top_z);
    CHECK(joined->span.bottom_z == fill->span.bottom_z);
    CHECK(joined->effective_volume == fill->effective_volume);
    CHECK(joined->supporting_bands == fill->supporting_bands);
    CHECK(joined->before_event_id == 2);
    const auto event = std::find_if(plan.schedule.begin(), plan.schedule.end(),
        [&](const auto &e) { return e.band_id == fill->id; });
    REQUIRE(event != plan.schedule.end());
    REQUIRE(event != plan.schedule.begin());
    REQUIRE(std::next(event) != plan.schedule.end());
    CHECK(event->print_z == z);
    CHECK(std::next(event)->anchor_id == 2);
    CHECK(std::any_of(plan.bands.begin(), plan.bands.end(), [&](const TowerBand &band) {
        return band.id == std::prev(event)->band_id && band.demand_id == 102 && band.purge_volume > 0.;
    }));

    SECTION("A support strip cannot precede the real purge") {
        std::iter_swap(event, std::prev(event));
    }
    SECTION("A rescheduled support strip cannot retain a stale schedule height") {
        event->print_z = fill->span.top_z;
    }
    plan.signature = TowerPlanning::signature(input, plan);
    const auto error = validate_multi_diameter_tower_plan(input, plan);
    REQUIRE(error);
    CHECK(error->code == PlanErrorCode::InvalidEvent);
}

TEST_CASE("An automatic common wall joins its matching unreserved strip as a pair",
          "[MultiDiameter][TowerStructure]")
{
    auto input = watch_tower();
    input.common_shell = input.fixed_shell = true;
    input.wall_filament = invalid_tool;
    input.shell_filament = 0;
    add_visit(input, 0.20, 0, 15.);
    add_visit(input, 0.30, 1, 15.);
    input.grouped_support_anchors.insert(1);
    MultiDiameterTowerPlan plan;
    plan.shell_slot = 0;
    TowerBand strip;
    strip.id = 1;
    strip.slot = 0;
    strip.before_event_id = 2;
    strip.filament_id = 0;
    strip.span = {0.10, std::nextafter(0.20, 1.), 0.10};
    strip.paths.emplace_back().kind = TowerPathKind::SupportFill;
    TowerBand wall = strip;
    wall.id = 2;
    wall.kind = TowerBandKind::OuterWall;
    wall.paths.front().kind = TowerPathKind::OuterWall;
    plan.bands = {strip, wall};
    const auto targets = TowerPlanning::same_layer_support_order(input, plan).before;
    REQUIRE(targets.size() == 2);
    CHECK(targets.at(1) == &input.anchors.front());
    CHECK(targets.at(2) == targets.at(1));

    SECTION("Explicit wall material") { input.wall_filament = 0; }
    SECTION("Separate ladder") { plan.bands[1].span.bottom_z = 0.08; }
    SECTION("Separate anchor") { plan.bands[1].before_event_id = 1; }
    SECTION("Reserved visit") { plan.bands[0].demand_id = 7; }
    SECTION("Wall purge") { plan.bands[1].demand_id = 7; }
    SECTION("Contact") { plan.bands[0].paths.front().kind = TowerPathKind::MaterialContact; }
    SECTION("Chamfer") { plan.bands[1].paths.front().kind = TowerPathKind::Chamfer; }
    SECTION("Unpaired wall") { plan.bands.erase(plan.bands.begin()); }
    CHECK(TowerPlanning::same_layer_support_order(input, plan).before.empty());
}

TEST_CASE("Only a complete unreserved contact on equivalent supports may follow its material",
          "[MultiDiameter][TowerStructure]")
{
    auto input = watch_tower();
    input.use_purge_as_support = true;
    input.bridge_limit_mm = 8.;
    for (auto &m : input.materials) {
        m.auto_sparse_support = true;
        m.support_profile_id = "same";
    }
    add_visit(input, 0.20, 0, 15.);
    add_visit(input, 0.30, 1, 15.);
    input.grouped_support_anchors.insert(1);
    MultiDiameterTowerPlan plan;
    plan.bands.resize(2);
    auto &lower = plan.bands.front(), &strip = plan.bands.back();
    lower.id = 1;
    lower.filament_id = 1;
    lower.span = {0., 0.10, 0.10};
    strip.id = 2;
    strip.filament_id = 0;
    strip.before_event_id = 2;
    strip.slot = lower.slot = 1;
    strip.supporting_bands = {1};
    strip.span = {0.10, std::nextafter(0.20, 1.), 0.10};
    strip.paths.emplace_back().kind = TowerPathKind::MaterialContact;
    const auto targets = TowerPlanning::same_layer_support_order(input, plan).before;
    REQUIRE(targets.size() == 1);
    CHECK(targets.at(2) == &input.anchors.front());
    CHECK(strip.before_event_id == 2);
    CHECK(strip.span.top_z > input.anchors.front().print_z);

    SECTION("Unknown support") { strip.supporting_bands.clear(); }
    SECTION("Stale ID") { strip.supporting_bands.push_back(3); }
    SECTION("Different profile") { input.materials[1].support_profile_id = "other"; }
    SECTION("Missing profile") { input.materials[0].support_profile_id.clear(); }
    SECTION("Different diameter") { input.materials[1].nozzle.diameter = 0.40; }
    SECTION("Different category") { input.materials[1].adhesion_category = 5; }
    SECTION("Not qualified") { input.materials[1].auto_sparse_support = false; }
    SECTION("Different column") { lower.slot = 0; }
    SECTION("Support gap") { lower.span.top_z -= 0.01; }
    SECTION("Shell column") { plan.shell_slot = strip.slot; }
    SECTION("Reserved") { strip.demand_id = 101; }
    SECTION("Partial purge") { strip.paths.emplace_back().kind = TowerPathKind::Purge; }
    SECTION("Unsupported bridge") { input.bridge_limit_mm = 0.; }
    SECTION("Different Z") { strip.span.top_z += 0.01; }
    CHECK(TowerPlanning::same_layer_support_order(input, plan).before.empty());
}

TEST_CASE("Early fill ahead of other sources may follow the first purge of a repeated color",
          "[MultiDiameter][TowerStructure]")
{
    auto input = watch_tower();
    input.materials[0].nozzle.physical_nozzle_id = 1;
    add_visit(input, 0.20, 1, 15.);
    add_visit(input, 0.20, 0, 15.);
    add_visit(input, 0.20, 2, 15.);
    add_visit(input, 0.20, 0, 15.);
    MultiDiameterTowerPlan plan;
    TowerBand fill;
    fill.id = 1;
    fill.slot = 2;
    fill.before_event_id = 1;
    fill.filament_id = 0;
    fill.span = {0.10, std::nextafter(0.20, 0.), 0.10};
    fill.paths.emplace_back().kind = TowerPathKind::SupportFill;
    plan.bands.push_back(fill);
    auto purge = fill;
    purge.slot = 0;
    purge.span.top_z = 0.20;
    purge.paths.front().kind = TowerPathKind::Purge;
    for (const size_t i : {1, 3}) {
        purge.id = plan.bands.size() + 1;
        purge.demand_id = input.demands[i].id;
        purge.before_event_id = input.anchors[i].event_id;
        plan.bands.push_back(purge);
    }
    plan.schedule = {{0, 1, fill.span.top_z, 0}, {1, 0, 0.20, 1}, {0, 2, 0.20, 0},
                     {2, 0, 0.20, 0}, {3, 0, 0.20, 2}, {0, 3, 0.20, 0}, {4, 0, 0.20, 0}};
    input.grouped_support_anchors = TowerPlanning::tower_visit_summary(input, plan).split_anchors;
    REQUIRE(input.grouped_support_anchors.count(2) == 1);
    input.grouped_support_anchors.insert(4);
    const auto targets = TowerPlanning::same_layer_support_order(input, plan).before;
    REQUIRE(targets.size() == 1);
    CHECK(targets.at(1) == &input.anchors[1]);

    SECTION("No first change") { input.demands[1].required_volume = 0.; }
    SECTION("Only the later visit was selected") { input.grouped_support_anchors.erase(2); }
    SECTION("Shared physical nozzle") { input.materials[1].nozzle.physical_nozzle_id = 1; }
    SECTION("Another reserved purge") { plan.bands[0].demand_id = 500; }
    SECTION("Different deposition layer") { plan.bands[0].span.top_z = 0.19; }
    CHECK(TowerPlanning::same_layer_support_order(input, plan).before.empty());
}

TEST_CASE("A trailing free strip may finish the active material before the next tower color",
          "[MultiDiameter][TowerStructure]")
{
    auto input = watch_tower();
    input.materials[0].nozzle.physical_nozzle_id = 1;
    input.anchors = {{1, 0.10, 0}, {2, 0.20, 0}};
    add_visit(input, 0.30, 0, 15.);
    TowerBand fill;
    fill.id = 1;
    fill.slot = 2;
    fill.before_event_id = 3;
    fill.filament_id = 0;
    fill.span = {0.10, std::nextafter(0.20, 1.), 0.10};
    fill.paths.emplace_back().kind = TowerPathKind::SupportFill;
    auto other = fill;
    other.id = 2;
    other.slot = 1;
    other.filament_id = 1;
    MultiDiameterTowerPlan plan;
    plan.bands = {fill, other};
    plan.schedule = {{1, 0, 0.10, 0}, {2, 0, 0.20, 0}, {0, 2, fill.span.top_z, 1},
                     {0, 1, fill.span.top_z, 0}, {3, 0, 0.30, 0}};
    input.grouped_support_anchors = TowerPlanning::tower_visit_summary(input, plan).split_anchors;
    REQUIRE(input.grouped_support_anchors.count(3) == 1);
    const auto order = TowerPlanning::same_layer_support_order(input, plan);
    CHECK(order.before.empty());
    REQUIRE(order.after.size() == 1);
    CHECK(order.after.at(1) == &input.anchors[1]);

    SECTION("Unrelated next source") { input.anchors[2].filament_id = 2; }
    SECTION("No next purge") { input.demands.front().required_volume = 0.; }
    SECTION("Earlier reservation") { plan.bands[0].before_event_id = 2; }
    SECTION("Shared physical nozzle") { input.materials[1].nozzle.physical_nozzle_id = 1; }
    SECTION("Reserved strip") { plan.bands[0].demand_id = 17; }
    SECTION("Wall lane") { plan.shell_slot = 2; }
    SECTION("Different height") { plan.bands[0].span.top_z = 0.21; }
    SECTION("Compressed tower") { input.anchors[1].layer_z = 0.18; }
    CHECK(TowerPlanning::same_layer_support_order(input, plan).after.empty());
}

TEST_CASE("An existing first tower visit may take a free strip without a primary purge",
          "[MultiDiameter][TowerStructure]")
{
    auto input = watch_tower();
    input.materials[0].nozzle.physical_nozzle_id = 1;
    input.anchors = {{1, 0.20, 0}};
    add_visit(input, 0.20, 1, 15.);
    add_visit(input, 0.30, 2, 15.);
    TowerBand lead;
    lead.id = 1;
    lead.slot = 1;
    lead.before_event_id = 1;
    lead.filament_id = 0;
    lead.span = {0.10, 0.20, 0.10};
    lead.paths.emplace_back().kind = TowerPathKind::SupportFill;
    auto fill = lead;
    fill.id = 2;
    fill.slot = 2;
    fill.before_event_id = 3;
    fill.span.top_z = std::nextafter(0.20, 1.);
    auto purge = lead;
    purge.id = 3;
    purge.slot = 0;
    purge.before_event_id = 2;
    purge.filament_id = 1;
    purge.demand_id = input.demands.front().id;
    purge.paths.front().kind = TowerPathKind::Purge;
    MultiDiameterTowerPlan plan;
    plan.bands = {lead, fill, purge};
    plan.schedule = {{0, 1, 0.20, 0}, {1, 0, 0.20, 0}, {0, 3, 0.20, 1},
                     {2, 0, 0.20, 1}, {0, 2, fill.span.top_z, 0}, {3, 0, 0.30, 2}};
    input.grouped_support_anchors = TowerPlanning::tower_visit_summary(input, plan).split_anchors;
    REQUIRE(input.grouped_support_anchors.count(1) == 1);
    const auto order = TowerPlanning::same_layer_support_order(input, plan);
    REQUIRE(order.before.size() == 1);
    CHECK(order.before.at(2) == &input.anchors.front());
    CHECK(order.leaders.count(1) == 1);
    CHECK(order.after.empty());

    SECTION("Keep the existing visit even if the previous layer used this material") {
        input.anchors.insert(input.anchors.begin(), {4, 0.10, 0});
        const auto active = TowerPlanning::same_layer_support_order(input, plan);
        CHECK(active.before.at(2) == &input.anchors[1]);
        CHECK(active.leaders.count(1) == 1);
        input.anchors[1].layer_z = 0.18;
    }
    SECTION("The leading strip may receive an auxiliary purge during replay") {
        plan.bands[0].demand_id = 105;
        input.auxiliary_demands.push_back({105, 205, {}, 15.});
        plan.bands[0].paths.front().kind = TowerPathKind::Purge;
        plan.bands[0].paths.emplace_back().kind = TowerPathKind::FinishFill;
        const auto replay = TowerPlanning::same_layer_support_order(input, plan);
        CHECK(replay.before == order.before);
        CHECK(replay.leaders == order.leaders);
        plan.bands[0].paths.back().kind = TowerPathKind::MaterialContact;
    }
    SECTION("Other source") { plan.bands[0].before_event_id = 2; }
    SECTION("Same lane") { plan.bands[1].slot = 1; }
    SECTION("No existing visit") { plan.bands[0].filament_id = 2; }
    SECTION("Shared physical nozzle") { input.materials[1].nozzle.physical_nozzle_id = 1; }
    SECTION("Reserved strip") { plan.bands[1].demand_id = 17; }
    SECTION("Unpaired wall lane") { plan.shell_slot = 2; }
    SECTION("Contact") { plan.bands[1].paths.front().kind = TowerPathKind::MaterialContact; }
    SECTION("Different height") { plan.bands[1].span.top_z = 0.21; }
    const auto unchanged = TowerPlanning::same_layer_support_order(input, plan);
    CHECK(unchanged.before.empty());
    CHECK(unchanged.leaders.empty());
}

TEST_CASE("Free fill can join the first real purge of a material inherited from the previous layer",
          "[MultiDiameter][TowerStructure][InheritedFill]")
{
    auto input = watch_tower();
    input.materials[0].nozzle.physical_nozzle_id = 1;
    input.anchors = {{1, 0.10, 0}, {2, 0.20, 0}, {3, 0.20, 0}};
    add_visit(input, 0.20, 1, 15.);
    add_visit(input, 0.20, 0, 15.);
    MultiDiameterTowerPlan plan;
    TowerBand fill;
    fill.id = 1;
    fill.slot = 2;
    fill.before_event_id = 2;
    fill.filament_id = 0;
    fill.span = {0.10, std::nextafter(0.20, 0.), 0.10};
    fill.paths.emplace_back().kind = TowerPathKind::SupportFill;
    plan.bands.push_back(fill);
    auto purge = fill;
    purge.id = 2;
    purge.slot = 0;
    purge.before_event_id = 5;
    purge.demand_id = input.demands.back().id;
    purge.span.top_z = 0.20;
    purge.paths.front().kind = TowerPathKind::Purge;
    plan.bands.push_back(purge);
    plan.schedule = {{1, 0, 0.10, 0}, {0, 1, fill.span.top_z, 0}, {2, 0, 0.20, 0},
                     {3, 0, 0.20, 0}, {4, 0, 0.20, 1}, {0, 2, 0.20, 0}, {5, 0, 0.20, 0}};
    const auto before = TowerPlanning::tower_visit_summary(input, plan);
    REQUIRE(before.split_groups == 1);
    REQUIRE(before.split_anchors == std::set<PlanId>{5});
    input.grouped_support_anchors = before.split_anchors;
    SECTION("Keep the real purge first and make one trip") {
        const auto targets = TowerPlanning::same_layer_support_order(input, plan).before;
        REQUIRE(targets.size() == 1);
        CHECK(targets.at(1) == &input.anchors.back());
        plan.bands.front().before_event_id = 5;
        std::rotate(plan.schedule.begin() + 1, plan.schedule.begin() + 2, plan.schedule.end() - 1);
        plan.schedule[5].print_z = 0.20;
        CHECK(TowerPlanning::same_layer_support_order(input, plan).before == targets);
        const auto after = TowerPlanning::tower_visit_summary(input, plan);
        CHECK(after.split_groups == 0);
        CHECK(after.entries + 1 == before.entries);
        CHECK(after.material_returns == before.material_returns);
        CHECK(plan.bands.front().span.top_z == fill.span.top_z);
    }
    SECTION("Choose the first purge even when a third visit is mandatory") {
        add_visit(input, 0.20, 2, 15.);
        add_visit(input, 0.20, 0, 15.);
        auto last = purge;
        last.id = 3;
        last.before_event_id = 7;
        last.demand_id = input.demands.back().id;
        plan.bands.push_back(last);
        plan.schedule.insert(plan.schedule.end(), {{6, 0, 0.20, 2}, {0, 3, 0.20, 0}, {7, 0, 0.20, 0}});
        input.grouped_support_anchors = TowerPlanning::tower_visit_summary(input, plan).split_anchors;
        REQUIRE(input.grouped_support_anchors == std::set<PlanId>{5});
        const auto targets = TowerPlanning::same_layer_support_order(input, plan).before;
        REQUIRE(targets.size() == 1);
        CHECK(targets.at(1) == &input.anchors[4]);
    }
    SECTION("Do not transfer purge, wall or contact ownership") {
        SECTION("Different previous tool") { input.anchors.front().filament_id = 1; }
        SECTION("The start already owns a purge") { input.demands.push_back({110, 210, 2, 0, 12.}); }
        SECTION("Shell slot") { plan.shell_slot = 2; }
        SECTION("Shared physical nozzle") { input.materials[1].nozzle.physical_nozzle_id = 1; }
        SECTION("Contact") { plan.bands.front().paths.front().kind = TowerPathKind::MaterialContact; }
        SECTION("Reserved strip") { plan.bands.front().demand_id = 110; }
        SECTION("Another height") { plan.bands.front().span.top_z = 0.19; }
        SECTION("Never skip an earlier return") {
            input.anchors.insert(input.anchors.begin() + 4, {{6, 0.20, 0}, {7, 0.20, 1}});
            input.demands.push_back({110, 210, 6, 0, 12.});
        }
        CHECK(TowerPlanning::same_layer_support_order(input, plan).before.empty());
    }
}

TEST_CASE("Late fill of a repeated color may only follow its final incoming purge",
          "[MultiDiameter][TowerStructure]")
{
    auto input = watch_tower();
    add_visit(input, 0.20, 0, 15.);
    add_visit(input, 0.20, 1, 15.);
    add_visit(input, 0.20, 0, 15.);
    add_visit(input, 0.30, 1, 15.);
    MultiDiameterTowerPlan plan;
    TowerBand fill;
    fill.id = 1;
    fill.slot = 2;
    fill.before_event_id = 4;
    fill.filament_id = 0;
    fill.span = {0.10, std::nextafter(0.20, 1.), 0.10};
    fill.paths.emplace_back().kind = TowerPathKind::SupportFill;
    plan.bands.push_back(fill);
    input.grouped_support_anchors.insert(1);
    CHECK(TowerPlanning::same_layer_support_order(input, plan).before.empty());
    input.grouped_support_anchors.insert(3);
    const auto targets = TowerPlanning::same_layer_support_order(input, plan).before;
    REQUIRE(targets.size() == 1);
    CHECK(targets.at(1) == &input.anchors[2]);

    SECTION("Early fill") { plan.bands[0].span.top_z = std::nextafter(0.20, 0.); }
    SECTION("Shell lane") { plan.shell_slot = fill.slot; }
    SECTION("Another purge is reserved") { plan.bands[0].demand_id = 500; }
    SECTION("No final purge") { input.demands[2].required_volume = 0.; }
    SECTION("Another same-color visit") {
        input.anchors.insert(input.anchors.begin() + 3, {{5, 0.20, 2}, {6, 0.20, 0}});
    }
    CHECK(TowerPlanning::same_layer_support_order(input, plan).before.empty());
}

TEST_CASE("An outgoing automatic wall and its interior stay together on a continuing color",
          "[MultiDiameter][TowerStructure]")
{
    auto input = watch_tower();
    input.common_shell = input.fixed_shell = true;
    input.shell_filament = 0;
    input.anchors = {{1, 0.10, 0}, {2, 0.20, 0}};
    add_visit(input, 0.20, 1, 15.);
    add_visit(input, 0.30, 0, 15.);
    const double top = std::nextafter(0.20, 1.);
    MultiDiameterTowerPlan plan;
    plan.shell_slot = 1;
    TowerBand strip;
    strip.id = 1;
    strip.before_event_id = 4;
    strip.filament_id = 0;
    strip.slot = 1;
    strip.span = {0.10, top, 0.10};
    strip.paths.emplace_back().kind = TowerPathKind::SupportFill;
    auto wall = strip;
    wall.id = 2;
    wall.kind = TowerBandKind::OuterWall;
    wall.paths.front().kind = TowerPathKind::OuterWall;
    plan.bands = {strip, wall};
    plan.schedule = {{1, 0, 0.10, 0}, {2, 0, 0.20, 0}, {3, 0, 0.20, 1},
                     {0, 1, top, 0}, {0, 2, top, 0}, {4, 0, 0.30, 0}};
    input.grouped_support_anchors = TowerPlanning::tower_visit_summary(input, plan).split_anchors;
    REQUIRE(input.grouped_support_anchors == std::set<PlanId>{2});
    const auto moved = TowerPlanning::same_layer_support_order(input, plan).before;
    REQUIRE(moved.size() == 2);
    CHECK(moved.at(1) == &input.anchors[2]);
    CHECK(moved.at(2) == moved.at(1));

    SECTION("Mismatched wall") { plan.bands[1].span.bottom_z = 0.09; }
    SECTION("Reserved interior") { plan.bands[0].demand_id = 101; }
    SECTION("Shaped wall") { plan.bands[1].paths.emplace_back().kind = TowerPathKind::Chamfer; }
    SECTION("Explicit wall material") { input.wall_filament = 0; }
    CHECK(TowerPlanning::tower_visit_summary(input, plan).split_anchors.empty());
    CHECK(TowerPlanning::same_layer_support_order(input, plan).before.empty());
}

TEST_CASE("A tower-only material can use one visit across a source at the same height",
          "[MultiDiameter][TowerStructure][TowerOnlyVisit]")
{
    auto input = watch_tower();
    input.materials[0].nozzle.physical_nozzle_id = 1;
    input.anchors = {{1, 0.10, 1}, {2, 0.20, 1}, {3, 0.30, 2}};
    MultiDiameterTowerPlan plan;
    TowerBand lead;
    lead.id = 1;
    lead.slot = 0;
    lead.before_event_id = 2;
    lead.filament_id = 0;
    lead.span = {0.10, 0.20, 0.10};
    lead.paths.emplace_back().kind = TowerPathKind::SupportFill;
    auto fill = lead;
    fill.id = 2;
    fill.slot = 2;
    fill.before_event_id = 3;
    fill.span.top_z = std::nextafter(0.20, 1.);
    plan.bands = {lead, fill};
    plan.schedule = {{1, 0, 0.10, 1}, {0, 1, 0.20, 0}, {2, 0, 0.20, 1},
                     {0, 2, fill.span.top_z, 0}, {3, 0, 0.30, 2}};
    const auto before = TowerPlanning::tower_visit_summary(input, plan);
    REQUIRE(before.split_groups == 1);
    input.grouped_support_anchors = before.split_anchors;
    REQUIRE(input.grouped_support_anchors.count(2) == 1);
    SECTION("Only the first lane may carry the incoming purge") {
        CHECK(TowerPlanning::same_anchor_support_targets(input, plan, {}).at(2) == &plan.bands[0]);
        SECTION("Auxiliary purge after replay") {
            input.auxiliary_demands.push_back({105, 205, {}, 15.});
            plan.bands[0].demand_id = 105;
            plan.bands[0].paths.front().kind = TowerPathKind::Purge;
            plan.bands[0].paths.emplace_back().kind = TowerPathKind::FinishFill;
        }
        const auto targets = TowerPlanning::same_anchor_support_targets(input, plan, {});
        REQUIRE(targets.size() == 1);
        CHECK(targets.at(2) == &plan.bands[0]);
        std::swap(plan.schedule[2], plan.schedule[3]);
        plan.schedule[2].print_z = 0.20;
        const auto after = TowerPlanning::tower_visit_summary(input, plan);
        CHECK(after.split_groups == 0);
        CHECK(after.material_returns + 1 == before.material_returns);
        CHECK(plan.bands[1].span.top_z == fill.span.top_z);
        CHECK(plan.bands[1].before_event_id == fill.before_event_id);
        return;
    }
    SECTION("Shared physical nozzle") { input.materials[1].nozzle.physical_nozzle_id = 1; }
    SECTION("Different source height") { plan.bands[1].span.top_z = 0.21; }
    SECTION("Bed lane") { plan.bands[0].span.bottom_z = 0.; }
    SECTION("Same lane") { plan.bands[1].slot = lead.slot; }
    SECTION("Compressed tower") { input.anchors[1].layer_z = 0.18; }
    SECTION("Source uses the material") { input.anchors[1].filament_id = 0; }
    SECTION("Intervening anchor") { input.anchors.insert(input.anchors.begin() + 2, {4, 0.20, 0}); }
    SECTION("Wrong owner") { plan.bands[1].before_event_id = 1; }
    SECTION("Fixed shell") { plan.shell_slot = 0; }
    SECTION("Contact") { plan.bands[0].paths.front().kind = TowerPathKind::MaterialContact; }
    SECTION("Reservation on first lane") { plan.bands[0].demand_id = 105; }
    SECTION("Reservation on late lane") { plan.bands[1].demand_id = 105; }
    CHECK(TowerPlanning::same_anchor_support_targets(input, plan, {}).empty());
}

TEST_CASE("An independent strip may follow an intact automatic wall and its incoming interior",
          "[MultiDiameter][TowerStructure]")
{
    auto input = watch_tower();
    input.common_shell = input.fixed_shell = true;
    input.shell_filament = 0;
    input.anchors = {{1, 0.20, 0}};
    input.auxiliary_demands.push_back({101, 201, {}, 1.});
    MultiDiameterTowerPlan plan;
    plan.shell_slot = 0;
    plan.bands.resize(4);
    for (size_t i = 0; i < 4; ++i) {
        auto &b = plan.bands[i];
        b.id = i + 1;
        b.before_event_id = 1;
        b.slot = i < 2 ? i + 1 : 0;
        b.filament_id = i == 1 ? 1 : 0;
        b.span = {0.10, i ? 0.20 : std::nextafter(0.20, 0.), 0.10};
        b.paths.emplace_back().kind = TowerPathKind::SupportFill;
        plan.schedule.push_back({0, b.id, b.span.top_z, b.filament_id});
    }
    auto &leader = plan.bands[2], &wall = plan.bands[3];
    leader.demand_id = 101;
    leader.paths.front().kind = TowerPathKind::Purge;
    wall.kind = TowerBandKind::OuterWall;
    wall.paths.front().kind = TowerPathKind::OuterWall;
    plan.schedule.push_back({1, 0, 0.20, 0});
    input.grouped_support_anchors = TowerPlanning::tower_visit_summary(input, plan).split_anchors;
    REQUIRE(input.grouped_support_anchors == std::set<PlanId>{1});
    const auto peers = TowerPlanning::same_anchor_support_targets(input, plan, {});
    REQUIRE(peers.size() == 1);
    CHECK(peers.at(1) == &wall);

    SECTION("Different shell column") { plan.shell_slot = 1; }
    SECTION("Wall on the other strip") { wall.slot = plan.bands.front().slot; }
    SECTION("Wall bottom differs") { wall.span.bottom_z -= 0.01; }
    SECTION("Wall top differs") { wall.span.top_z = std::nextafter(0.20, 1.); }
    SECTION("Explicit wall material") { input.wall_filament = 0; }
    SECTION("Per-layer material") { input.per_layer_shell = true; }
    SECTION("Brim") { wall.paths.emplace_back().kind = TowerPathKind::Brim; }
    SECTION("Reserved wall") { wall.demand_id = 102; }
    SECTION("Third interior") { wall.kind = TowerBandKind::Interior; }
    SECTION("Reserved second strip") { plan.bands.front().demand_id = 102; }
    CHECK(TowerPlanning::same_anchor_support_targets(input, plan, {}).empty());
}

TEST_CASE("Tower-only fill can follow a peer at the same anchor across arithmetic noise",
          "[MultiDiameter][TowerStructure]")
{
    auto input = watch_tower();
    input.anchors.push_back({1, 0.30, 1});
    const double z = 0.20, later = std::nextafter(z, 1.);
    MultiDiameterTowerPlan plan;
    for (unsigned i = 0; i < 3; ++i) {
        auto &b = plan.bands.emplace_back();
        b.id = i + 1;
        b.slot = i;
        b.before_event_id = 1;
        b.filament_id = i == 1 ? 1 : 0;
        b.span = {0.10, i == 2 ? later : z, 0.10};
        b.paths.emplace_back().kind = TowerPathKind::SupportFill;
        plan.schedule.push_back({0, b.id, b.span.top_z, b.filament_id});
    }
    plan.schedule.push_back({1, 0, 0.30, 1});
    REQUIRE(TowerPlanning::same_anchor_support_targets(input, plan, {}).empty());
    input.grouped_support_anchors = TowerPlanning::tower_visit_summary(input, plan).split_anchors;
    REQUIRE(input.grouped_support_anchors == std::set<PlanId>{1});
    const auto peers = TowerPlanning::same_anchor_support_targets(input, plan, {});
    REQUIRE(peers.size() == 1);
    CHECK(peers.at(1) == &plan.bands[2]);
    CHECK(plan.bands[0].span.top_z == z);

    std::map<PlanId, const TowerAnchor *> joined;
    SECTION("Prefer a regular incoming source change") { joined.emplace(1, &input.anchors.front()); }
    SECTION("Keep the incoming auxiliary purge as the leader") {
        plan.bands[2].demand_id = 101;
        plan.bands[2].paths.front().kind = TowerPathKind::Purge;
        input.auxiliary_demands.push_back({101, 201, {}, 1.});
        CHECK(TowerPlanning::same_anchor_support_targets(input, plan, {}).at(1) == &plan.bands[2]);
        plan.bands[0].demand_id = 102;
    }
    SECTION("An incoming purge shares its own free strip even if the material returns later") {
        input.anchors.front() = {1, later, 0};
        input.demands.push_back({101, 201, 1, 0, 1.});
        plan.bands[2].demand_id = 101;
        plan.bands[2].paths.front().kind = TowerPathKind::Purge;
        plan.schedule.back() = {1, 0, later, 0};
        add_visit(input, later, 1, 1.);
        add_visit(input, later, 0, 1.);
        plan.schedule.push_back({2, 0, later, 1});
        plan.schedule.push_back({3, 0, later, 0});
        input.grouped_support_anchors = TowerPlanning::tower_visit_summary(input, plan).split_anchors;
        REQUIRE(input.grouped_support_anchors == std::set<PlanId>{1});
        CHECK(TowerPlanning::same_layer_support_order(input, plan).before.empty());
        CHECK(TowerPlanning::same_anchor_support_targets(input, plan, {}).at(1) == &plan.bands[2]);
        SECTION("Do not borrow the later purge") { plan.bands[2].demand_id = input.demands.back().id; }
        SECTION("A zero volume reservation cannot lead") { input.demands.front().required_volume = 0.; }
        SECTION("Never transfer an existing reservation") { plan.bands[0].demand_id = 102; }
    }
    SECTION("An early automatic wall stays with its free lane after the same-color purge") {
        input.anchors.front() = {1, later, 0};
        input.common_shell = input.fixed_shell = true;
        input.shell_filament = 0;
        plan.shell_slot = 0;
        auto wall = plan.bands.front();
        wall.id = 4;
        wall.kind = TowerBandKind::OuterWall;
        wall.paths.front().kind = TowerPathKind::OuterWall;
        plan.bands.push_back(wall);
        input.auxiliary_demands.push_back({101, 201, {}, 1.});
        plan.bands[2].demand_id = 101;
        plan.bands[2].paths.front().kind = TowerPathKind::Purge;
        const auto aligned = TowerPlanning::same_anchor_support_targets(input, plan, {});
        REQUIRE(aligned.size() == 2);
        CHECK(aligned.at(1) == &plan.bands[2]);
        CHECK(aligned.at(4) == aligned.at(1));
        SECTION("Fixed material") { input.wall_filament = 0; }
        SECTION("Reserved interior") { plan.bands.front().demand_id = 102; }
        SECTION("Chamfer") { plan.bands.back().paths.front().kind = TowerPathKind::Chamfer; }
        SECTION("Unrelated wall") { plan.bands.back().span.bottom_z += 0.01; }
        SECTION("Different source") { input.anchors.front().filament_id = 1; }
    }
    SECTION("Two free strips follow one peer before an unrelated higher nozzle change") {
        input.materials[1].nozzle.physical_nozzle_id = 1;
        input.demands.push_back({101, 201, 1, 1, 1.});
        auto extra = plan.bands.front();
        extra.id = 4;
        extra.slot = 3;
        plan.bands.push_back(extra);
        plan.schedule.insert(plan.schedule.begin() + 1, {0, 4, z, 0});
        const auto candidates = TowerPlanning::tower_visit_summary(input, plan).split_anchors;
        CHECK(candidates == input.grouped_support_anchors);
        const auto aligned = TowerPlanning::same_anchor_support_targets(input, plan, {});
        REQUIRE(aligned.size() == 2);
        CHECK(aligned.at(1) == &plan.bands[2]);
        CHECK(aligned.at(4) == aligned.at(1));
        SECTION("Shared nozzle") { input.materials[1].nozzle.physical_nozzle_id = 0; }
        SECTION("Reserved prefix") { plan.bands[3].demand_id = 105; }
        SECTION("Not within rounding tolerance") { plan.bands[3].span.top_z -= 0.001; }
        SECTION("No unique latest strip") { plan.bands[3].span.top_z = later; }
        SECTION("Same slot") { plan.bands[3].slot = 0; }
        SECTION("Protected contact") { plan.bands[3].paths.front().kind = TowerPathKind::MaterialContact; }
        CHECK(TowerPlanning::same_anchor_support_targets(input, plan, {}).empty());
        return;
    }
    SECTION("Another material has a primary change at the same anchor") {
        input.anchors.front().print_z = later;
        input.demands.push_back({101, 201, 1, 1, 1.});
        CHECK(TowerPlanning::same_anchor_support_targets(input, plan, {}).at(1) == &plan.bands[2]);
        input.anchors.front().print_z += 0.01;
    }
    SECTION("A source occurs between the strips") { input.anchors.insert(input.anchors.begin(), {2, z, 2}); }
    SECTION("Different anchor") { plan.bands[2].before_event_id = 2; }
    SECTION("Different filament on the same nozzle") { plan.bands[2].filament_id = 2; }
    SECTION("Same slot") { plan.bands[2].slot = 0; }
    SECTION("Separate layer") { plan.bands[2].span.top_z = z + 0.00001; }
    SECTION("First layer") { plan.bands[0].span.bottom_z = 0.; }
    SECTION("Material contact") { plan.bands[0].paths.front().kind = TowerPathKind::MaterialContact; }
    SECTION("Contact on the later strip") { plan.bands[2].paths.front().kind = TowerPathKind::MaterialContact; }
    SECTION("Compressed tower") { input.anchors.front().layer_z = 0.40; }
    SECTION("Wall in the same visit") {
        auto wall = plan.bands[0];
        wall.kind = TowerBandKind::OuterWall;
        wall.id = 4;
        plan.bands.push_back(std::move(wall));
    }
    CHECK(TowerPlanning::same_anchor_support_targets(input, plan, joined).empty());
}

TEST_CASE("Same-layer support requires a unique source change and unreserved interior fill",
          "[MultiDiameter][TowerStructure]")
{
    auto input = watch_tower();
    add_visit(input, 0.20, 0, 15.);
    input.grouped_support_anchors.insert(1);
    MultiDiameterTowerPlan plan;
    TowerBand &fill = plan.bands.emplace_back();
    fill.id = 1;
    fill.filament_id = 0;
    fill.span = {0.10, std::nextafter(0.20, 1.), 0.10};
    fill.paths.emplace_back();
    REQUIRE(TowerPlanning::same_layer_support_order(input, plan).before.size() == 1);

    SECTION("Another filament on the same physical nozzle") { fill.filament_id = 1; }
    SECTION("First layer") { fill.span.bottom_z = 0.; }
    SECTION("Material contact") { fill.paths.front().kind = TowerPathKind::MaterialContact; }
    SECTION("Reserved structure") { fill.demand_id = 102; }
    SECTION("Zero-volume target") { input.demands.front().required_volume = 0.; }
    SECTION("Compressed tower") { input.anchors.front().layer_z = 0.40; }
    SECTION("Two real incoming visits at the same height") {
        add_visit(input, 0.20, 1, 15.);
        add_visit(input, 0.20, 0, 15.);
    }
    SECTION("A second distinct source height within the tolerance") {
        add_visit(input, 0.20 + 5.e-10, 1, 15.);
    }
    SECTION("The extra visit contains its own wall") {
        TowerBand wall = fill;
        wall.id = 2;
        wall.kind = TowerBandKind::OuterWall;
        plan.bands.push_back(std::move(wall));
    }
    CHECK(TowerPlanning::same_layer_support_order(input, plan).before.empty());
}

TEST_CASE("Tower respects incompatible groups and finite capacity", "[MultiDiameter][TowerSlots]")
{
    auto input = watch_tower();
    add_visit(input, 0.250, 0, 45.);
    add_visit(input, 0.250, 1, 45.);
    SECTION("Different adhesion categories have independent walls and slots") {
        input.materials[1].adhesion_category = 2;
        auto plan = build(input);
        REQUIRE(plan.slots.size() == 2);
        check_visits(input, plan);
        check_disjoint_visits(plan);
        input.wall_filament = 0;
        REQUIRE(std::holds_alternative<PlanError>(build_multi_diameter_tower_plan(input)));
    }
    SECTION("Different nozzle diameters remain separate even with matching adhesion") {
        input.materials[1].nozzle = {1, 1, 0.4, {0.04, 0.20}};
        input.materials[1].line_width = 0.42;
        auto plan = build(input);
        REQUIRE(plan.slots.size() == 2);
        CHECK(plan.slots[1].minimum.y() - plan.slots[0].maximum.y() == Approx(0.2));
        check_visits(input, plan);
        check_disjoint_visits(plan);
    }
    SECTION("A depth limit below the combined purge capacity cannot erase an obligation") {
        input.layout.maximum_depth = input.layout.minimum_slot_depth;
        REQUIRE(std::holds_alternative<PlanError>(build_multi_diameter_tower_plan(input)));
    }
    SECTION("A later visit below the nozzle minimum step keeps a separate legal column") {
        add_visit(input, 0.260, 2, 15.);
        const auto plan = build(input);
        check_visits(input, plan);
        const auto &upper = plan.reservations.back();
        for (const auto &lower : plan.reservations)
            if (lower.span.top_z == 0.250)
                REQUIRE(upper.slot != lower.slot);
        REQUIRE(upper.span.height >= input.materials[2].nozzle.heights.minimum - EPSILON);
    }
    SECTION("Materials with disjoint height windows cannot share a band") {
        input.materials[0].nozzle.heights = {0.060, 0.065};
        input.materials[0].preferred_height = 0.0625;
        input.materials[1].nozzle = {1, 1, 0.2, {0.120, 0.130}};
        input.materials[1].preferred_height = 0.125;
        input.materials.resize(2);
        const auto plan = build(input);
        check_visits(input, plan);
        REQUIRE(plan.slots.size() == 2);
    }
}

TEST_CASE("A common tower shell joins dense bed bands printed at different first heights", "[MultiDiameter][CommonTowerShell]")
{
    auto input = watch_tower();
    input.common_shell = true;
    input.materials.resize(2);
    input.materials[1].nozzle = {1, 1, 0.4, {0.06, 0.24}};
    input.materials[1].line_width = 0.45;
    input.materials[1].preferred_height = 0.18;
    input.bed_layer_heights = {{0, 0.10}, {1, 0.18}};
    add_visit(input, 0.10, 0, 12.);
    add_visit(input, 0.18, 1, 14.);
    add_visit(input, 0.26, 0, 12.);
    add_visit(input, 0.42, 1, 14.);
    const auto plan = build(input);
    REQUIRE(plan.slots.size() == 2);
    REQUIRE(plan.shell_slot < plan.slots.size());
    check_visits(input, plan);
    check_disjoint_visits(plan);

    std::map<size_t, double> bed_tops;
    std::map<size_t, std::pair<double, double>> bed_fill;
    std::map<double, double> wall_spans;
    Polygons bed_strokes;
    const coord_t middle = scaled<coord_t>(input.layout.origin.x() + input.layout.width / 2.);
    for (const TowerBand &band : plan.bands) {
        CHECK_FALSE(band.sparse_structure);
        if (band.kind == TowerBandKind::OuterWall) {
            CHECK(band.slot == plan.shell_slot);
            REQUIRE(wall_spans.emplace(band.span.top_z, band.span.bottom_z).second);
            REQUIRE(band.paths.front().path.first_point() == band.paths.back().path.last_point());
            BoundingBox bounds;
            for (const auto &part : band.paths)
                bounds.merge(part.path.polyline.points);
            const double width = band.paths.front().path.width;
            CHECK(unscaled(bounds.size().x()) + width == Approx(input.layout.width).margin(0.001));
            CHECK(unscaled(bounds.size().y()) + width == Approx(plan.slots.back().maximum.y()).margin(0.001));
        }
        if (band.span.bottom_z != 0.)
            continue;
        for (const auto &part : band.paths) {
            part.path.polygons_covered_by_width(bed_strokes, 0.f);
            if (band.kind != TowerBandKind::Interior)
                continue;
            bed_tops.emplace(band.slot, band.span.top_z);
            // Measure the printed bed beads across the interior, away from the common wall.
            const Points &points = part.path.polyline.points;
            for (size_t i = 1; i < points.size(); ++i) {
                const Point &a = points[i - 1], &b = points[i];
                if (a.y() != b.y() || std::min(a.x(), b.x()) > middle || std::max(a.x(), b.x()) < middle)
                    continue;
                const double y = unscaled(a.y()), half_width = part.path.width / 2.;
                auto &range = bed_fill.emplace(band.slot, std::make_pair(y, y)).first->second;
                range.first = std::min(range.first, y - half_width);
                range.second = std::max(range.second, y + half_width);
            }
        }
    }
    REQUIRE(bed_tops.size() == 2);
    CHECK(bed_tops.at(0) == Approx(0.10));
    CHECK(bed_tops.at(1) == Approx(0.18));
    REQUIRE(bed_fill.size() == 2);
    const double seam = bed_fill.at(1).first - bed_fill.at(0).second;
    const double normal_bead_overlap = (1. - PI / 4.) * (0.10 + 0.18) / 2.;
    CHECK(seam <= 0.001);
    CHECK(seam >= -normal_bead_overlap - 0.001);
    CHECK(offset_ex(union_ex(bed_strokes), scaled<float>(0.002)).size() == 1);
    double lower = 0.;
    for (const auto &span : wall_spans) {
        CHECK(span.second == Approx(lower));
        lower = span.first;
    }
    CHECK(lower == Approx(0.42));

    SECTION("Corner ribs follow the actual wall heights and the configured bottom contact length") {
        for (const double requested : {0., 4., 10.}) {
            CAPTURE(requested);
            input.layout.corner_rib_length = requested;
            const auto shaped = build(input);
            const auto walls = TowerPlanning::shaped_wall_layers(input, shaped);
            REQUIRE(walls.size() == wall_spans.size());
            const auto &first = *walls.begin()->second;
            const float width = first.paths.front().path.width;
            const double effective_length = requested > 0. ? requested :
                2. * (width - first.span.height * (1. - PI / 4.));
            const double height = walls.rbegin()->first - walls.begin()->first;
            const double inset = 0.5 * effective_length;
            const double bottom_outset = std::min(inset, height * std::sqrt(3.));
            const auto &base = first.paths.front().path.polyline;
            REQUIRE(base.size() == 21);
            const BoundingBox base_bounds(base.points);
            CHECK(unscaled(base.first_point().x()) == Approx(input.layout.origin.x() + width / 2. + inset).margin(0.001));
            CHECK(unscaled(base_bounds.min.x()) == Approx(input.layout.origin.x() + width / 2. - bottom_outset).margin(0.001));
            for (const auto &[z, wall] : walls) {
                CAPTURE(z);
                const auto &loop = wall->paths.front().path.polyline;
                REQUIRE(loop.size() == 21);
                CHECK(loop.first_point() == loop.last_point());
            }
            check_visits(input, shaped);
        }
    }
    SECTION("A rib can cross the bed edge while the same rectangular tower fits") {
        input.layout.origin.x() = 0.05;
        REQUIRE(build(input).shell_slot < plan.slots.size());
        input.layout.corner_rib_length = 10.;
        const auto ribbed = build_multi_diameter_tower_plan(input);
        REQUIRE(std::holds_alternative<PlanError>(ribbed));
        CHECK(std::get<PlanError>(ribbed).tower_order_failure == TowerOrderFailure::BedBoundary);
    }
    SECTION("A fixed fine nozzle can print the rotated shell around the taller coarse slot") {
        input.wall_filament = 0;
        input.layout.rotation_degrees = 23.;
        input.layout.origin = Vec2d(55., 55.);
        const auto rotated = build(input);
        REQUIRE(rotated.shell_slot < rotated.slots.size());
        REQUIRE(rotated.slots[rotated.shell_slot].nozzle_diameter == Approx(0.4));
        for (const auto &band : rotated.bands) {
            if (band.kind != TowerBandKind::OuterWall)
                continue;
            CHECK(band.filament_id == 0);
            CHECK(band.span.height <= input.materials[0].nozzle.heights.maximum + EPSILON);
            const auto &points = band.paths.front().path.polyline.points;
            REQUIRE(points.size() >= 2);
            CHECK(points[0].x() != points[1].x());
            CHECK(points[0].y() != points[1].y());
        }
        check_visits(input, rotated);
    }
    SECTION("Incompatible adhesion groups retain separate walls") {
        input.materials[1].adhesion_category = 2;
        input.layout.corner_rib_length = 10.;
        const auto separate = build(input);
        CHECK(separate.shell_slot == invalid_index);
        std::set<size_t> supported_slots;
        for (const auto &band : separate.bands)
            if (band.kind == TowerBandKind::OuterWall && band.span.bottom_z == 0.) {
                CHECK(band.paths.front().path.polyline.size() == 5);
                supported_slots.insert(band.slot);
            }
        CHECK(supported_slots.size() == separate.slots.size());
    }
}

TEST_CASE("A PLA common shell supports itself above the last PLA demand beside a flexible slot",
          "[MultiDiameter][CommonTowerShell]")
{
    auto input = watch_tower();
    input.common_shell = true;
    input.shell_adhesion_category = input.materials[0].adhesion_category;
    input.materials.resize(2);
    input.materials[1].adhesion_category = 2;
    input.materials[1].nozzle = {1, 1, 0.4, {0.06, 0.24}};
    input.materials[1].line_width = 0.45;
    input.materials[1].preferred_height = 0.18;
    input.bed_layer_heights = {{0, 0.10}, {1, 0.18}};
    input.bridge_limit_mm = 4.;
    for (auto &material : input.materials) material.qualified_bridge_span_mm = 4.;
    SECTION("Automatic wall material") {}
    SECTION("Explicit fine-nozzle PLA wall") { input.wall_filament = 0; }
    SECTION("Corner ribs on the rigid shell beside a flexible slot") { input.layout.corner_rib_length = 10.; }
    add_visit(input, 0.10, 0, 12.);
    add_visit(input, 0.18, 1, 14.);
    add_visit(input, 0.26, 0, 12.);
    add_visit(input, 0.42, 1, 14.);
    const auto plan = build(input);
    check_visits(input, plan);
    check_disjoint_visits(plan);
    REQUIRE(plan.slots.size() == 2);
    REQUIRE(plan.shell_slot < plan.slots.size());
    CHECK(plan.slots[plan.shell_slot].adhesion_category == input.shell_adhesion_category);
    std::map<double, double> wall_spans;
    std::map<PlanId, const TowerBand *> by_id;
    for (const auto &band : plan.bands)
        by_id.emplace(band.id, &band);
    for (const auto &band : plan.bands) {
        if (band.kind == TowerBandKind::OuterWall) {
            CHECK(band.filament_id == 0);
            REQUIRE(wall_spans.emplace(band.span.top_z, band.span.bottom_z).second);
            REQUIRE(band.paths.front().path.first_point() == band.paths.back().path.last_point());
        } else if (band.filament_id == 1) {
            CHECK_FALSE(band.sparse_structure);
            CHECK(band.slot != plan.shell_slot);
            if (band.span.bottom_z <= EPSILON) {
                CHECK(band.span.top_z == Approx(0.18));
                CHECK(band.supporting_bands.empty());
            } else {
                REQUIRE_FALSE(band.supporting_bands.empty());
                for (PlanId support : band.supporting_bands) {
                    const auto &lower = *by_id.at(support);
                    CHECK(lower.kind == TowerBandKind::Interior);
                    CHECK(lower.filament_id == 1);
                    CHECK(lower.span.top_z == Approx(band.span.bottom_z));
                }
            }
        }
    }
    double top = 0.;
    for (const auto &span : wall_spans) {
        CHECK(span.second == Approx(top));
        top = span.first;
    }
    REQUIRE_FALSE(wall_spans.empty());
    CHECK(wall_spans.begin()->first == Approx(0.10));
    CHECK(top == Approx(0.42));
    auto sparse = plan;
    TowerPlanning::apply_sparse_tower_structure(input, sparse);
    for (size_t i = 0; i < sparse.bands.size(); ++i) {
        const auto &band = sparse.bands[i];
        if (band.filament_id != 1 || band.span.bottom_z <= EPSILON) continue;
        CHECK_FALSE(band.sparse_structure);
        CHECK(std::string_view(band.structure_reason) == "independent_dense_partition");
        CHECK(band.paths.back().path.polyline.points == plan.bands[i].paths.back().path.polyline.points);
    }
    REQUIRE_FALSE(validate_multi_diameter_tower_plan(input, sparse));

    auto forged = plan;
    auto wall = std::find_if(forged.bands.begin(), forged.bands.end(),
        [](const TowerBand &band) { return band.kind == TowerBandKind::OuterWall; });
    REQUIRE(wall != forged.bands.end());
    wall->filament_id = 1;
    CHECK(validate_multi_diameter_tower_plan(input, forged).has_value());
}

TEST_CASE("An automatic mixed tower can restart with independent walls if the rigid wall cannot reach the top",
          "[MultiDiameter][CommonTowerShell]")
{
    auto input = watch_tower();
    input.common_shell = true;
    input.shell_adhesion_category = input.materials[0].adhesion_category;
    input.materials.resize(2);
    input.materials[0].nozzle.heights = {0.10, 0.10};
    input.materials[1].adhesion_category = 2;
    input.materials[1].nozzle = {1, 1, 0.4, {0.06, 0.24}};
    input.materials[1].line_width = 0.45;
    input.materials[1].preferred_height = 0.18;
    input.bed_layer_heights = {{0, 0.10}, {1, 0.18}};
    add_visit(input, 0.10, 0, 12.);
    add_visit(input, 0.18, 1, 14.);
    add_visit(input, 0.31, 1, 14.);
    const auto infeasible = build_multi_diameter_tower_plan(input);
    REQUIRE(std::holds_alternative<PlanError>(infeasible));
    CHECK(std::get<PlanError>(infeasible).code == PlanErrorCode::NoLegalBandCover);

    input.independent_mixed_walls = true;
    const auto plan = build(input);
    REQUIRE(plan.slots.size() == 2);
    CHECK(plan.shell_slot == invalid_index);
    CHECK(plan.slots[1].minimum.y() - plan.slots[0].maximum.y() == Approx(input.layout.slot_gap));
    check_visits(input, plan);
    input.wall_filament = 0;
    CHECK(std::holds_alternative<PlanError>(build_multi_diameter_tower_plan(input)));
}

TEST_CASE("A configured PLA without purge demand cannot own a TPU tower", "[MultiDiameter][CommonTowerShell]")
{
    auto input = watch_tower();
    input.common_shell = true;
    input.shell_adhesion_category = input.materials[0].adhesion_category;
    input.materials[1].adhesion_category = input.materials[2].adhesion_category = 2;
    input.materials[2].nozzle = {2, 1, 0.4, {0.06, 0.24}};
    input.materials[2].line_width = 0.45;
    add_visit(input, 0.10, 1, 12.);
    add_visit(input, 0.10, 2, 14.);
    const auto plan = build(input);
    REQUIRE(plan.slots.size() == 2);
    CHECK(plan.shell_slot == invalid_index);
    CHECK(plan.slots[1].minimum.y() - plan.slots[0].maximum.y() == Approx(input.layout.slot_gap));
    check_visits(input, plan);
}

TEST_CASE("Tower avoids carrying an early wide purge area up a single later column", "[MultiDiameter][TowerSlots]")
{
    auto input = watch_tower();
    for (unsigned filament : {0u, 1u, 2u})
        add_visit(input, 0.125, filament, 45.);
    add_visit(input, 1.000, 1, 2.);

    const auto chosen = build(input);
    input.allow_shared_primary_slots = false;
    const auto separate = build(input);
    REQUIRE(separate.slots.size() == 3);
    REQUIRE(chosen.slots.size() == separate.slots.size());
    check_visits(input, chosen);
    for (size_t i = 0; i < chosen.reservations.size(); ++i)
        REQUIRE(chosen.reservations[i].slot == separate.reservations[i].slot);
}

TEST_CASE("Tower reuses a same-material source Z only when both adjacent spans remain printable", "[MultiDiameter][TowerStructure]")
{
    auto input = watch_tower();
    for (auto &material : input.materials)
        material.nozzle.heights.maximum = 0.14;
    add_visit(input, 0.200, 0, 4.);
    input.anchors.push_back({2, 0.325, 0});
    input.anchors.push_back({3, 0.400, 0});
    add_visit(input, 0.500, 0, 4.);
    const auto has_span = [](const MultiDiameterTowerPlan &plan, TowerBandKind kind, double bottom, double top) {
        return std::any_of(plan.bands.begin(), plan.bands.end(), [&](const TowerBand &band) {
            return band.kind == kind && band.span.bottom_z == Approx(bottom) && band.span.top_z == Approx(top);
        });
    };
    SECTION("Real source visit replaces the 0.300 structural stop for both wall and interior") {
        const auto compact = build(input);
        input.compact_structure = false;
        const auto dense = build(input);
        REQUIRE(compact.reservations.size() == dense.reservations.size());
        for (size_t i = 0; i < compact.reservations.size(); ++i) {
            const auto &expected = dense.reservations[i];
            const auto &actual = compact.reservations[i];
            REQUIRE(actual.demand_id == expected.demand_id);
            REQUIRE(actual.span.bottom_z == expected.span.bottom_z);
            REQUIRE(actual.span.top_z == expected.span.top_z);
        }
        for (auto kind : {TowerBandKind::Interior, TowerBandKind::OuterWall}) {
            REQUIRE(has_span(dense, kind, 0.200, 0.300));
            REQUIRE(has_span(dense, kind, 0.300, 0.400));
            REQUIRE(has_span(compact, kind, 0.200, 0.325));
            REQUIRE(has_span(compact, kind, 0.325, 0.400));
        }
        check_visits(input, compact);
    }
    SECTION("The same structural move must also fit the selected fixed wall nozzle") {
        input.wall_filament = 2;
        input.materials[2].nozzle = {2, 1, 0.2, {0.04, 0.11}};
        const auto plan = build(input);
        REQUIRE(has_span(plan, TowerBandKind::Interior, 0.200, 0.300));
        REQUIRE(has_span(plan, TowerBandKind::OuterWall, 0.200, 0.300));
        check_visits(input, plan);
    }
    SECTION("Moving either neighboring boundary to 0.355 would exceed the nozzle maximum") {
        input.anchors[1].print_z = 0.355;
        const auto plan = build(input);
        REQUIRE(std::none_of(plan.bands.begin(), plan.bands.end(),
            [](const auto &band) { return band.span.top_z == Approx(0.355); }));
        check_visits(input, plan);
    }
}

TEST_CASE("Tower structure merges only free fill between fixed deposition levels", "[MultiDiameter][TowerStructure][MergeTowerLayers]")
{
    auto input = watch_tower();
    input.materials.resize(2);
    auto &owner = input.materials[0];
    owner.nozzle = {0, 0, 0.4, {0.08, 0.28}};
    owner.preferred_height = 0.2;
    owner.line_width = 0.45;
    input.materials[1].nozzle.physical_nozzle_id = 1;
    input.common_shell = input.fixed_shell = input.use_purge_as_support = true;
    input.shell_filament = 0;
    input.shell_adhesion_category = 1;
    add_visit(input, 0.1, 1, 8.);
    add_visit(input, 0.2, 0, 15.);
    input.anchors.push_back({3, 1., 0});
    add_visit(input, 2., 0, 15.);

    const auto baseline = build(input);
    input.merge_structure_layers = true;
    SECTION("A legal cover keeps the original bed, active nozzle level and both sides of every purge") {
        const auto plan = build(input);
        check_visits(input, plan);
        CHECK(plan.bands.size() < baseline.bands.size());
        REQUIRE(plan.reservations.size() == baseline.reservations.size());
        for (size_t i = 0; i < plan.reservations.size(); ++i) {
            const auto &actual = plan.reservations[i], &original = baseline.reservations[i];
            CHECK(actual.demand_id == original.demand_id);
            CHECK(actual.slot == original.slot);
            CHECK(actual.span.bottom_z == original.span.bottom_z);
            CHECK(actual.span.top_z == original.span.top_z);
        }
        size_t merged = 0;
        bool carried = false;
        for (const auto &band : plan.bands) {
            if (band.filament_id != 0 || band.kind != TowerBandKind::Interior) continue;
            CHECK(band.span.height >= owner.nozzle.heights.minimum - EPSILON);
            CHECK(band.span.height <= owner.nozzle.heights.maximum + EPSILON);
            if (std::abs(band.span.top_z - 1.) < EPSILON) {
                CHECK(band.span.bottom_z == Approx(0.8));
                carried = true;
            }
            if (band.span.bottom_z >= 1. - EPSILON && band.span.top_z <= 1.8 + EPSILON) ++merged;
        }
        CHECK(carried);
        CHECK(merged == 3);
        CHECK(build(input).signature == plan.signature);
    }
    SECTION("Do not interrupt consecutive source visits with an unplanned return purge") {
        input.anchors.insert(input.anchors.end() - 1, {{5, 1.1, 1}, {6, 1.4, 1}});
        const auto plan = build(input);
        check_visits(input, plan);
        REQUIRE(plan.bands.size() == baseline.bands.size());
        for (size_t i = 0; i < plan.bands.size(); ++i)
            CHECK(plan.bands[i].span.top_z == baseline.bands[i].span.top_z);
    }
    SECTION("A required return purge can still carry the adjacent source visit") {
        input.anchors.insert(input.anchors.end() - 1, {{5, 1.1, 1}, {6, 1.4, 1}});
        input.demands.insert(input.demands.end() - 1, {106, 206, 6, 1, 8.});
        const auto plan = build(input);
        check_visits(input, plan);
        CHECK(std::any_of(plan.bands.begin(), plan.bands.end(), [](const TowerBand &band) {
            return band.kind == TowerBandKind::Interior && band.filament_id == 0 &&
                   std::abs(band.span.top_z - 1.267) < EPSILON;
        }));
    }
    SECTION("Parallel lanes keep their common heights") {
        auto parallel = owner;
        parallel.nozzle.filament_id = parallel.nozzle.physical_nozzle_id = 2;
        input.materials.push_back(parallel);
        input.allow_shared_primary_slots = false;
        add_visit(input, 2., 2, 15.);
        input.merge_structure_layers = false;
        const auto original = build(input);
        REQUIRE(original.slots.size() == 3);
        input.merge_structure_layers = true;
        const auto plan = build(input);
        check_visits(input, plan);
        REQUIRE(plan.bands.size() == original.bands.size());
        for (size_t i = 0; i < plan.bands.size(); ++i)
            CHECK(plan.bands[i].span.top_z == original.bands[i].span.top_z);
    }
    SECTION("Rounding an intermediate Z beyond the nozzle limit keeps the original fill") {
        owner.nozzle.heights.maximum = 0.2667;
        const auto plan = build(input);
        check_visits(input, plan);
        REQUIRE(plan.bands.size() == baseline.bands.size());
        for (size_t i = 0; i < plan.bands.size(); ++i)
            CHECK(plan.bands[i].span.top_z == baseline.bands[i].span.top_z);
    }
}

TEST_CASE("An uninterrupted model run carries the wall and the next purge on its own nozzle", "[MultiDiameter][TowerStructure][SourceSupport]")
{
    auto input = watch_tower();
    input.common_shell = input.fixed_shell = input.use_purge_as_support = input.source_aligned_support = true;
    input.shell_filament = 0;
    input.shell_adhesion_category = 1;
    input.materials.resize(2);
    input.materials[1].nozzle.physical_nozzle_id = 1;
    for (auto &material : input.materials) material.auto_sparse_support = true;

    SECTION("Same diameter retains the shared slot and both purge deadlines") {
        add_visit(input, 0.1, 0, 12.);
        input.anchors.push_back({2, 0.2, 0});
        input.anchors.push_back({3, 0.3, 0});
        add_visit(input, 0.4, 1, 12.);
        const auto plan = build(input);
        REQUIRE(plan.slots.size() == 1);
        check_visits(input, plan);
        for (const auto &band : plan.bands)
            if (band.span.top_z <= 0.3) CHECK(band.filament_id == 0);
    }

    SECTION("Fine turns sit on the last 0.16 mm support layer without repacking the layer below") {
        input.materials[0].nozzle = {0, 0, 0.4, {0.08, 0.28}};
        input.materials[0].line_width = 0.45;
        input.materials[0].preferred_height = 0.16;
        input.materials[1].line_width = 0.225;
        input.materials[1].preferred_height = 0.08;
        input.layout.minimum_slot_depth = 26.13;
        add_visit(input, 0.16, 0, 12.);
        input.anchors.push_back({2, 0.32, 0});
        input.anchors.push_back({3, 0.48, 0});
        add_visit(input, 0.56, 1, 12.);
        const auto plan = build(input);
        check_visits(input, plan);
        std::vector<size_t> points;
        for (const auto &band : plan.bands)
            if (band.kind == TowerBandKind::Interior && plan.slots[band.slot].nozzle_diameter == 0.2 && band.filament_id == 0)
                points.push_back(band.paths.front().path.polyline.points.size());
        // 62 ordinary rows, then one extra row and two inward turns.
        const std::vector<size_t> expected{124, 128};
        CHECK(points == expected);
    }

    SECTION("A wider supporting nozzle uses its own height and bead within the finer purge footprint") {
        input.materials[0].nozzle = {0, 0, 0.4, {0.08, 0.28}};
        input.materials[0].line_width = 0.45;
        input.materials[0].preferred_height = 0.2;
        add_visit(input, 0.2, 0, 45.);
        input.anchors.push_back({2, 0.4, 0});
        input.anchors.push_back({3, 0.6, 0});
        add_visit(input, 0.7, 1, 45.);
        auto plan = build(input);
        REQUIRE(plan.slots.size() == 2);
        check_visits(input, plan);
        std::vector<TowerBand *> covered;
        for (auto &band : plan.bands)
            if (band.kind == TowerBandKind::Interior && plan.slots[band.slot].nozzle_diameter == 0.2)
                covered.push_back(&band);
        REQUIRE(covered.size() == 5);
        for (size_t i = 0; i < covered.size(); ++i) {
            const auto &band = *covered[i];
            const bool aligned = i == 2 || i == 3;
            CHECK(band.filament_id == (aligned ? 0 : 1));
            CHECK(band.span.height == Approx(aligned ? 0.2 : 0.1));
            CHECK(band.paths.front().path.width == Approx(aligned ? 0.45 : 0.22));
            if (i) CHECK(band.supporting_bands == std::vector<PlanId>{covered[i - 1]->id});
        }
        CHECK(covered.back()->before_event_id == 4);
        CHECK(covered.back()->demand_id == 104);
        input.source_aligned_support = false;
        CHECK(TowerPlanning::signature(input, plan) != plan.signature);
        CHECK(validate_multi_diameter_tower_plan(input, plan).has_value());
        input.source_aligned_support = true;
        covered.back()->supporting_bands.clear();
        plan.signature = TowerPlanning::signature(input, plan);
        CHECK(validate_multi_diameter_tower_plan(input, plan).has_value());
    }
}

TEST_CASE("Source support preserves intervening native purges across repeated nozzle visits", "[MultiDiameter][TowerStructure][SourceSupport]")
{
    auto input = watch_tower();
    input.common_shell = input.fixed_shell = input.use_purge_as_support = input.source_aligned_support = true;
    input.shell_filament = 0;
    input.shell_adhesion_category = 1;
    input.materials.resize(2);
    input.materials[0].nozzle = {0, 0, 0.4, {0.08, 0.28}};
    input.materials[0].line_width = 0.45;
    input.materials[0].preferred_height = 0.2;
    input.materials[1].nozzle.physical_nozzle_id = 1;
    for (auto &material : input.materials) material.auto_sparse_support = true;

    add_visit(input, 0.2, 0, 12.);
    input.anchors.push_back({2, 0.36, 0});
    input.anchors.push_back({3, 0.36, 0});
    input.anchors.push_back({4, 0.6, 0});
    add_visit(input, 0.7, 1, 12.);
    input.anchors.push_back({6, 0.8, 1});
    add_visit(input, 1., 0, 12.);
    input.anchors.push_back({8, 1.18, 0});
    add_visit(input, 1.27, 1, 12.);
    const auto runs = TowerPlanning::source_support_runs(input, {});
    REQUIRE(runs.size() == 2);
    auto plan = build(input);
    check_visits(input, plan);
    std::vector<PlanId> aligned;
    for (const auto &band : plan.bands) {
        if (band.kind != TowerBandKind::Interior || plan.slots[band.slot].nozzle_diameter != 0.2) continue;
        if (band.filament_id == 0) {
            aligned.push_back(band.before_event_id);
            CHECK(band.demand_id == 0);
        }
        if (band.demand_id == 109) CHECK(band.span.bottom_z == Approx(1.18));
        if (band.span.top_z > 0.6 && band.span.top_z <= 1.) CHECK(band.filament_id == 1);
    }
    const std::vector<PlanId> expected{2, 4, 8};
    CHECK(aligned == expected);
}

TEST_CASE("Four active purge partitions follow the same model run and retain their own deadlines", "[MultiDiameter][TowerStructure][SourceSupport]")
{
    auto input = watch_tower();
    input.common_shell = input.fixed_shell = input.use_purge_as_support = input.source_aligned_support = true;
    input.shell_filament = 0;
    input.shell_adhesion_category = 1;
    input.materials = {
        {{0, 0, 0.4, {0.08, 0.28}}, 1, 0.45, 0.2, 1.},
        {{1, 1, 0.2, {0.04, 0.14}}, 1, 0.225, 0.1, 1.},
        {{2, 2, 0.6, {0.12, 0.42}}, 1, 0.675, 0.3, 1.},
        {{3, 3, 0.8, {0.16, 0.56}}, 1, 0.9, 0.4, 1.}
    };
    for (auto &material : input.materials) material.auto_sparse_support = true;
    add_visit(input, 1.4, 0, 45.);
    input.anchors.push_back({2, 1.6, 0});
    input.anchors.push_back({3, 1.8, 0});
    add_visit(input, 1.9, 1, 45.);
    add_visit(input, 2.1, 2, 45.);
    add_visit(input, 2.4, 3, 45.);
    add_visit(input, 2.6, 0, 45.);
    input.anchors.push_back({8, 2.76, 0});
    add_visit(input, 2.84, 1, 45.);

    auto plan = build(input);
    REQUIRE(plan.slots.size() == 4);
    check_visits(input, plan);
    std::map<PlanId, size_t> count;
    for (auto &band : plan.bands) {
        if (band.kind != TowerBandKind::Interior) continue;
        if (plan.slots[band.slot].nozzle_diameter == 0.6 && band.span.top_z <= 1.4)
            CHECK(band.span.height == Approx(band.span.bottom_z == 0. ? 0.3 : 0.275));
        if (band.before_event_id != 2 && band.before_event_id != 3 && band.before_event_id != 8) continue;
        ++count[band.before_event_id];
        CHECK(band.filament_id == 0);
        CHECK(band.demand_id == 0);
        CHECK(band.paths.front().path.width == Approx(0.45));
        if (band.before_event_id == 8) band.filament_id = 1;
    }
    CHECK(count[2] == 4);
    CHECK(count[3] == 4);
    CHECK(count[8] == 1);
    plan.signature = TowerPlanning::signature(input, plan);
    CHECK(validate_multi_diameter_tower_plan(input, plan).has_value());
}

TEST_CASE("A source support trial requires compatible runs and exact transitions", "[MultiDiameter][TowerStructure][SourceSupport]")
{
    auto input = watch_tower();
    input.common_shell = input.fixed_shell = input.use_purge_as_support = input.source_aligned_support = true;
    input.shell_filament = 0;
    input.materials.resize(2);
    input.materials[1].nozzle.physical_nozzle_id = 1;
    for (auto &material : input.materials) material.auto_sparse_support = true;
    add_visit(input, 0.1, 0, 12.);
    input.anchors.push_back({2, 0.2, 0});
    add_visit(input, 0.3, 1, 12.);
    REQUIRE(TowerPlanning::source_support_runs(input, {}).size() == 1);
    SECTION("Explicit wall") { input.wall_filament = 0; }
    SECTION("Different adhesion group") { input.materials[1].adhesion_category = 2; }
    SECTION("Unqualified material") { input.materials[0].auto_sparse_support = false; }
    SECTION("Material replacement") { input.materials[1].nozzle.physical_nozzle_id = 0; }
    SECTION("Compacted tower") { input.anchors.front().layer_z = 0.1; }
    SECTION("Priming") { input.anchors.front().kind = TowerAnchorKind::Priming; }
    SECTION("Wrong automatic wall") { input.shell_filament = 1; }
    SECTION("An ambiguous second primary") { input.demands.push_back(input.demands.back()); }
    SECTION("A zero-volume change") { input.demands.back().required_volume = 0.; }
    SECTION("An additional source change lacks its purge") {
        input.anchors.push_back({4, 0.4, 0});
        input.anchors.push_back({5, 0.5, 1});
    }
    SECTION("Same-Z change") { input.anchors.back().print_z = 0.2; }
    SECTION("The target purge starts above the last supporting model layer") {
        input.anchors.back().print_z = 0.4;
        const auto result = build_multi_diameter_tower_plan(input);
        REQUIRE(std::holds_alternative<PlanError>(result));
        CHECK(std::get<PlanError>(result).code == PlanErrorCode::NoLegalBandCover);
        input.source_aligned_support = false;
        check_visits(input, build(input));
        return;
    }
    CHECK(TowerPlanning::source_support_runs(input, {}).empty());
}

TEST_CASE("A shrinking tower retains physical support below each remaining line", "[MultiDiameter][TowerStructure]")
{
    auto input = watch_tower();
    input.layout.rotation_degrees = 12.;
    input.layout.origin = Vec2d(50., 10.);
    add_visit(input, 0.100, 0, 60.);
    add_visit(input, 0.300, 0, 7.);
    add_visit(input, 0.500, 0, 35.);
    add_visit(input, 0.700, 0, 3.);
    auto plan = build(input);
    check_visits(input, plan);

    SECTION("Unused upper fill is removed while retaining the full bed foundation and physical support") {
        input.compact_structure = false;
        const auto dense = build(input);
        double compact_volume = 0., dense_volume = 0., compact_bed = 0., dense_bed = 0.;
        for (const auto &band : dense.bands) {
            dense_volume += band.effective_volume;
            if (band.span.bottom_z == 0.)
                dense_bed += band.effective_volume;
        }
        for (const auto &band : plan.bands) {
            compact_volume += band.effective_volume;
            if (band.span.bottom_z == 0.) {
                compact_bed += band.effective_volume;
                continue;
            }
            // Reconstruct coverage from the printed strokes at the touching
            // Z, independently of the planner's support IDs and area caches.
            Polygons lower;
            for (const auto &below : plan.bands) {
                if (below.slot != band.slot || below.span.top_z != Approx(band.span.bottom_z))
                    continue;
                for (const auto &stroke : below.paths)
                    stroke.path.polygons_covered_by_width(lower, 0.f);
            }
            const auto support = offset_ex(union_ex(lower), 2.f);
            for (const auto &stroke : band.paths) {
                const Polylines uncovered = diff_pl(Polylines{stroke.path.polyline}, support);
                for (const auto &piece : uncovered)
                    REQUIRE(piece.length() <= 2.);
            }
        }
        REQUIRE(compact_bed == Approx(dense_bed));
        REQUIRE(compact_volume < dense_volume - 1.);
    }
    SECTION("An automatic wall can retreat on its previous bead while fixed walls retain their perimeter") {
        const auto perimeter = [](const MultiDiameterTowerPlan &tower, double z) {
            const auto wall = std::find_if(tower.bands.begin(), tower.bands.end(), [&](const TowerBand &band) {
                return band.kind == TowerBandKind::OuterWall && band.span.top_z == Approx(z);
            });
            REQUIRE(wall != tower.bands.end());
            REQUIRE(wall->paths.front().path.first_point() == wall->paths.back().path.last_point());
            double length = 0.;
            for (const auto &part : wall->paths)
                length += part.path.length();
            return length;
        };
        REQUIRE(perimeter(plan, 0.700) < perimeter(plan, 0.100));
        input.wall_filament = 1;
        const auto fixed = build(input);
        REQUIRE(perimeter(fixed, 0.700) == Approx(perimeter(fixed, 0.100)));
    }
    SECTION("An auxiliary purge can expand a previously shortened structural band before geometry is frozen") {
        const auto found = std::find_if(plan.bands.begin(), plan.bands.end(), [](const TowerBand &band) {
            return band.kind == TowerBandKind::Interior && !band.demand_id && band.span.top_z == Approx(0.600);
        });
        REQUIRE(found != plan.bands.end());
        const auto &slot = plan.slots.at(found->slot);
        const TowerBandReference target{found->id, slot.adhesion_category, slot.nozzle_diameter, slot.lane,
            found->kind, found->filament_id, found->span};
        input.auxiliary_demands.push_back({501, 601, target, 35.});
        const auto replayed = build(input);
        const auto ledger = std::find_if(replayed.purge.begin(), replayed.purge.end(),
            [](const auto &row) { return row.demand_id == 501; });
        REQUIRE(ledger != replayed.purge.end());
        REQUIRE(ledger->transaction_id == 601);
        const auto band = std::find_if(replayed.bands.begin(), replayed.bands.end(),
            [](const auto &entry) { return entry.demand_id == 501; });
        REQUIRE(band != replayed.bands.end());
        REQUIRE(band->id == found->id);
        REQUIRE(band->span.top_z == found->span.top_z);
        REQUIRE(band->before_event_id == found->before_event_id);
        REQUIRE(band->paths.front().kind == TowerPathKind::Purge);
        REQUIRE(band->paths.front().path.total_volume() == Approx(ledger->actual_volume));
        REQUIRE(ledger->actual_volume + EPSILON >= 35.);
        REQUIRE(band->effective_volume > found->effective_volume + 1.);
    }
    SECTION("A geometrically valid but too shallow middle band leaves the larger upper purge unsupported") {
        auto small_input = input;
        small_input.demands[2].required_volume = 2.;
        const auto small = build(small_input);
        const auto at = [](auto &tower, double z) {
            return std::find_if(tower.bands.begin(), tower.bands.end(), [&](const auto &band) {
                return band.kind == TowerBandKind::Interior && band.span.top_z == Approx(z);
            });
        };
        const auto original_support = at(plan, 0.400);
        const auto shallow_support = at(small, 0.400);
        const auto upper = at(plan, 0.500);
        REQUIRE(original_support != plan.bands.end());
        REQUIRE(shallow_support != small.bands.end());
        REQUIRE(upper != plan.bands.end());
        REQUIRE(shallow_support->id == original_support->id);
        REQUIRE(shallow_support->effective_volume < original_support->effective_volume);
        const auto &upper_purge = upper->paths.front();
        REQUIRE(upper_purge.kind == TowerPathKind::Purge);
        const auto unsupported = diff_pl(Polylines{upper_purge.path.polyline}, offset_ex(shallow_support->area, 2.f));
        REQUIRE(std::any_of(unsupported.begin(), unsupported.end(), [](const Polyline &line) {
            return line.length() > scaled<double>(1.);
        }));
        // The replacement is itself a valid set of paths, declared volumes
        // and swept polygons. Its identity, support IDs and foundation match.
        *original_support = *shallow_support;
        plan.signature = TowerPlanning::signature(input, plan);
        const auto error = validate_multi_diameter_tower_plan(input, plan);
        REQUIRE(error.has_value());
        REQUIRE(error->code == PlanErrorCode::InvalidReference);
        REQUIRE(error->task_id == upper->id);
    }
    SECTION("Removing actual support of an upper extrusion invalidates its chain even with a matching signature") {
        const auto top = std::find_if(plan.bands.begin(), plan.bands.end(), [](const auto &band) {
            return band.demand_id && band.span.top_z == Approx(0.500);
        });
        REQUIRE(top != plan.bands.end());
        REQUIRE_FALSE(top->supporting_bands.empty());
        top->supporting_bands.clear();
        plan.signature = TowerPlanning::signature(input, plan);
        const auto error = validate_multi_diameter_tower_plan(input, plan);
        REQUIRE(error.has_value());
        REQUIRE(error->code == PlanErrorCode::InvalidReference);
    }
}

TEST_CASE("Automatic structural walls can use the compatible material already visiting their exact Z", "[MultiDiameter][TowerStructure]")
{
    auto input = watch_tower();
    input.anchors.push_back({1, 0.100, 1});
    input.anchors.push_back({2, 0.200, 1});
    add_visit(input, 0.300, 0, 3.);
    unsigned expected_bed = 0, expected_middle = 1, expected_purge_level = 0;
    SECTION("Only the non-bed structural wall follows the visiting material") {}
    SECTION("Fixed wall material remains selected at all heights") {
        input.wall_filament = 2;
        expected_bed = expected_middle = expected_purge_level = 2;
    }
    SECTION("An incompatible adhesion category cannot take the structural wall") {
        input.materials[1].adhesion_category = 2;
        expected_middle = 0;
    }
    SECTION("An incompatible nozzle diameter cannot take the structural wall") {
        input.materials[1].nozzle = {1, 1, 0.4, {0.04, 0.20}};
        input.materials[1].line_width = 0.42;
        expected_middle = 0;
    }
    SECTION("A matching diameter still needs a legal wall height") {
        input.materials[1].nozzle = {1, 1, 0.2, {0.11, 0.14}};
        input.materials[1].preferred_height = 0.125;
        expected_middle = 0;
    }
    const auto plan = build(input);
    check_visits(input, plan);
    const auto wall_at = [&](double z) {
        const auto wall = std::find_if(plan.bands.begin(), plan.bands.end(), [&](const TowerBand &band) {
            return band.kind == TowerBandKind::OuterWall && band.span.top_z == Approx(z);
        });
        REQUIRE(wall != plan.bands.end());
        return wall->filament_id;
    };
    REQUIRE(wall_at(0.100) == expected_bed);
    REQUIRE(wall_at(0.200) == expected_middle);
    REQUIRE(wall_at(0.300) == expected_purge_level);
}

TEST_CASE("A dedicated lane reduces its controlling purge depth at an existing earlier source height", "[MultiDiameter][TowerStructure]")
{
    auto input = watch_tower();
    for (auto &spec : input.materials) {
        spec.nozzle.diameter = 0.4;
        spec.nozzle.heights = {0.08, 0.32};
        spec.line_width = 0.45;
        spec.preferred_height = 0.20;
    }
    input.allow_shared_primary_slots = false;
    add_visit(input, 0.100, 0, 2.);
    add_visit(input, 0.100, 1, 2.);
    input.anchors.push_back({3, 0.425, 0});
    add_visit(input, 0.625, 0, 45.);
    bool preserve_peak = false;
    SECTION("A taller legal purge fits the same net volume in a shallower physical lane") {}
    SECTION("A source at the old bottom prevents changing the existing visit") {
        input.anchors.insert(std::prev(input.anchors.end()), {15, 0.500, 0});
        preserve_peak = true;
    }
    SECTION("A source in another material cannot take a dedicated purge's foundation") {
        input.anchors[2].filament_id = 1;
        preserve_peak = true;
    }
    SECTION("An existing auxiliary purge keeps its original structural deadline and capacity") {
        auto dense_input = input;
        dense_input.compact_structure = false;
        const auto original = build(dense_input);
        const auto &peak = original.reservations.back();
        const auto lower = std::find_if(original.bands.begin(), original.bands.end(), [&](const auto &band) {
            return band.slot == peak.slot && band.kind == TowerBandKind::Interior && band.span.top_z == Approx(0.500);
        });
        REQUIRE(lower != original.bands.end());
        const auto &slot = original.slots.at(peak.slot);
        input.auxiliary_demands.push_back({501, 601, {lower->id, slot.adhesion_category, slot.nozzle_diameter,
            slot.lane, lower->kind, lower->filament_id, lower->span}, 1.});
        preserve_peak = true;
    }
    SECTION("A separate fixed wall retains its original legal height ladder") {
        input.materials[2].nozzle = {2, 1, 0.4, {0.08, 0.18}};
        input.materials[2].preferred_height = 0.15;
        input.wall_filament = 2;
        preserve_peak = true;
    }
    const auto optimized = build(input);
    check_visits(input, optimized);
    input.compact_structure = false;
    const auto dense = build(input);
    REQUIRE(optimized.slots.size() == 2);
    REQUIRE(dense.slots.size() == optimized.slots.size());
    REQUIRE(dense.reservations.size() == optimized.reservations.size());
    for (size_t i = 0; i < dense.reservations.size(); ++i) {
        const auto &before = dense.reservations[i];
        const auto &after = optimized.reservations[i];
        REQUIRE(before.demand_id == after.demand_id);
        REQUIRE(before.slot == after.slot);
        REQUIRE(before.span.top_z == after.span.top_z);
        if (i + 1 != dense.reservations.size())
            REQUIRE(before.span.bottom_z == after.span.bottom_z);
    }
    const auto &last = optimized.reservations.back();
    const auto &old_last = dense.reservations.back();
    REQUIRE(old_last.span.bottom_z == Approx(0.500));
    REQUIRE(last.span.top_z == Approx(0.625));
    const auto depth = [&](const auto &plan) {
        const auto &slot = plan.slots.at(last.slot);
        return slot.maximum.y() - slot.minimum.y();
    };
    if (preserve_peak) {
        REQUIRE(last.span.bottom_z == old_last.span.bottom_z);
        REQUIRE(depth(optimized) == Approx(depth(dense)));
    } else {
        REQUIRE(last.span.bottom_z == Approx(0.425));
        REQUIRE(last.span.height == Approx(0.200));
        REQUIRE(depth(optimized) < depth(dense) - 0.1);
    }
}

TEST_CASE("Tower bridges require two real landings on each straight extrusion", "[MultiDiameter][SparseTower]")
{
    auto input = watch_tower();
    input.bridge_limit_mm = 4.;
    input.materials.front().qualified_bridge_span_mm = 4.;
    TowerBand upper;
    upper.filament_id = 0;
    ExtrusionPath line(erWipeTower, 0.04, 0.4f, 0.1f);
    const auto point = [](double x, double y) { return Point::new_scale(x, y); };
    line.polyline = Polyline(point(0., 0.), point(5., 0.));
    upper.paths.push_back({TowerPathKind::SupportFill, std::move(line)});
    const auto strip = [&](double x0, double x1) {
        return ExPolygon{point(x0, -1.), point(x1, -1.), point(x1, 1.), point(x0, 1.)};
    };
    ExPolygons lower{strip(-1., 1.), strip(4., 6.)};
    bool contact = false;
    std::string expected;
    double measured = 0.;

    SECTION("Each end lands and the unsupported length excludes both real bearings") {}
    SECTION("A split between purge and finish cannot end in mid-air") {
        upper.paths.front().path.polyline.points.back() = point(3., 0.);
        expected = "missing_bridge_landing";
    }
    SECTION("A turn cannot take place mid-bridge") {
        upper.paths.front().path.polyline.points.insert(
            upper.paths.front().path.polyline.points.begin() + 1, point(2.5, 0.2));
        expected = "missing_bridge_landing";
    }
    SECTION("A marginal sliver at the far end cannot be counted as an anchor") {
        upper.paths.front().path.polyline.points.back() = point(4.05, 0.);
        expected = "missing_bridge_landing";
    }
    SECTION("Process span limits cap a more capable material") {
        input.bridge_limit_mm = 2.;
        expected = "bridge_span_exceeded";
    }
    SECTION("Actual upper material limits cap a more generous process setting") {
        input.materials.front().qualified_bridge_span_mm = 2.;
        expected = "bridge_span_exceeded";
    }
    SECTION("An unqualified upper material sharing the physical nozzle stays dense") {
        upper.filament_id = 1;
        expected = "upper_span_unqualified";
    }
    SECTION("Different-material contacts have continuous lower support") {
        contact = true;
        expected = "continuous_contact_required";
    }
    SECTION("Walls have continuous lower support") {
        upper.kind = TowerBandKind::OuterWall;
        expected = "continuous_contact_required";
    }
    SECTION("Unqualified materials can still be printed on continuous real support") {
        upper.filament_id = 1;
        lower = {strip(-1., 6.)};
    }
    SECTION("Coverage checks remain cancellable") {
        const TowerPlanning::BridgeBearings empty;
        REQUIRE_THROWS_AS(TowerPlanning::check_emitted_bridge_support(input, upper, {&empty}, contact, measured,
            [] { throw std::runtime_error("cancel"); }), std::runtime_error);
        return;
    }
    TowerBand deposit;
    for (const ExPolygon &box : lower) {
        const BoundingBox bounds = get_extents(box);
        const double x0 = unscale<double>(bounds.min.x()), x1 = unscale<double>(bounds.max.x());
        ExtrusionPath rib(erWipeTower, 0.04, float(x1 - x0), 0.1f);
        rib.polyline = Polyline(point((x0 + x1) / 2., -1.), point((x0 + x1) / 2., 1.));
        deposit.paths.push_back({TowerPathKind::SupportFill, std::move(rib)});
    }
    const auto bearings = TowerPlanning::rounded_bridge_bearings(deposit);
    const char *failure = TowerPlanning::check_emitted_bridge_support(input, upper, {&bearings}, contact, measured, {});
    if (expected.empty()) {
        REQUIRE(failure == nullptr);
        REQUIRE(measured == Approx(lower.size() == 1 ? 0. : 3.).margin(5. * SCALING_FACTOR));
    } else {
        REQUIRE(failure != nullptr);
        REQUIRE(std::string(failure) == expected);
    }
}

TEST_CASE("Sparse tower changes only qualified structure in the winning compact plan", "[MultiDiameter][SparseTower]")
{
    auto input = watch_tower();
    input.layout.width = 24.;
    input.bridge_limit_mm = 4.;
    input.materials[0].qualified_bridge_span_mm = 4.;
    add_visit(input, 0.100, 0, 20.);
    add_visit(input, 0.400, 0, 1.);
    add_visit(input, 0.900, 0, 20.);
    bool expect_change = true;
    SECTION("Both unassigned support and the remainder after a purge may become sparse") {}
    SECTION("A rotated tower still saves supported material") { input.layout.rotation_degrees = 12.; }
    SECTION("Support-only control holds every finish path fixed") { input.sparse_finish_fill = false; }
    SECTION("Without calibration the existing tower is retained") {
        input.materials[0].qualified_bridge_span_mm = 0.;
        expect_change = false;
    }
    SECTION("A zero process limit retains the compact dense tower") {
        input.bridge_limit_mm = 0.;
        expect_change = false;
    }
    SECTION("Binding defers the signature without changing the sparse plan") {
        auto plan = build(input);
        auto standalone = plan;
        REQUIRE(TowerPlanning::apply_sparse_tower_structure(input, standalone));
        REQUIRE(TowerPlanning::apply_sparse_tower_structure(input, plan, {}, TowerPlanning::SignatureMode::DeferToBinding));
        REQUIRE(plan.signature.empty());
        const auto stale = validate_multi_diameter_tower_plan(input, plan);
        REQUIRE(stale);
        CHECK(stale->code == PlanErrorCode::StalePlan);
        plan.signature = TowerPlanning::signature(input, plan);
        CHECK(plan.signature == standalone.signature);
        REQUIRE_FALSE(validate_multi_diameter_tower_plan(input, plan));
        return;
    }
    SECTION("An immediate cancellation propagates before the first transformation") {
        auto plan = build(input);
        const auto original_signature = plan.signature;
        REQUIRE_THROWS_AS(TowerPlanning::apply_sparse_tower_structure(input, plan,
            [] { throw std::runtime_error("cancel"); }), std::runtime_error);
        REQUIRE(TowerPlanning::signature(input, plan) == original_signature);
        return;
    }

    const auto dense = build(input);
    auto plan = dense;
    REQUIRE(TowerPlanning::apply_sparse_tower_structure(input, plan) == expect_change);
    const auto failure = validate_multi_diameter_tower_plan(input, plan);
    if (failure) FAIL("Changed tower rejected at " << failure->task_id << ": " << failure->message);
    REQUIRE(plan.purge.size() == dense.purge.size());
    for (size_t i = 0; i < plan.purge.size(); ++i) {
        REQUIRE(plan.purge[i].demand_id == dense.purge[i].demand_id);
        REQUIRE(plan.purge[i].transaction_id == dense.purge[i].transaction_id);
        REQUIRE(plan.purge[i].actual_volume == dense.purge[i].actual_volume);
        REQUIRE(plan.purge[i].required_volume == dense.purge[i].required_volume);
    }
    REQUIRE(plan.schedule.size() == dense.schedule.size());
    for (size_t i = 0; i < plan.schedule.size(); ++i) {
        REQUIRE(plan.schedule[i].anchor_id == dense.schedule[i].anchor_id);
        REQUIRE(plan.schedule[i].band_id == dense.schedule[i].band_id);
        REQUIRE(plan.schedule[i].filament_id == dense.schedule[i].filament_id);
        REQUIRE(plan.schedule[i].print_z == dense.schedule[i].print_z);
    }
    bool sparse_support = false, sparse_finish = false;
    REQUIRE(plan.bands.size() == dense.bands.size());
    for (size_t i = 0; i < plan.bands.size(); ++i) {
        const auto &old = dense.bands[i], &band = plan.bands[i];
        CAPTURE(band.id, band.span.top_z, band.structure_reason);
        REQUIRE(band.supporting_bands == old.supporting_bands);
        REQUIRE(band.paths.size() == old.paths.size());
        for (size_t j = 0; j < band.paths.size(); ++j) {
            const auto &before = old.paths[j], &after = band.paths[j];
            REQUIRE(after.kind == before.kind);
            REQUIRE(after.path.width == before.path.width);
            REQUIRE(after.path.height == before.path.height);
            REQUIRE(after.path.mm3_per_mm == before.path.mm3_per_mm);
            if (band.sparse_structure && j + 1 == band.paths.size()) {
                REQUIRE(band.span.bottom_z > 0.);
                REQUIRE(band.kind == TowerBandKind::Interior);
                REQUIRE(after.path.length() < before.path.length());
                REQUIRE(after.path.first_point() == before.path.first_point());
                REQUIRE(band.effective_volume < old.effective_volume);
                sparse_support |= after.kind == TowerPathKind::SupportFill;
                sparse_finish |= after.kind == TowerPathKind::FinishFill;
            } else
                REQUIRE(after.path.polyline.points == before.path.polyline.points);
        }
    }
    if (input.layout.rotation_degrees != 0.) {
        // Rounding the rotated tracks to G-code XY leaves fewer full bearings.
        // This fixture still has a supported, shorter tail after a purge.
        REQUIRE(sparse_finish);
    } else {
        REQUIRE(sparse_support == expect_change);
        REQUIRE(sparse_finish == (expect_change && input.sparse_finish_fill));
    }
    if (!expect_change) {
        REQUIRE(plan.signature == dense.signature);
        return;
    }
    const auto frozen_signature = plan.signature;
    REQUIRE_FALSE(TowerPlanning::apply_sparse_tower_structure(input, plan));
    REQUIRE(plan.signature == frozen_signature);
    auto forged = plan;
    auto changed = std::find_if(forged.bands.begin(), forged.bands.end(),
        [](const auto &band) { return band.sparse_structure; });
    changed->max_unsupported_mm += 1.;
    forged.signature = TowerPlanning::signature(input, forged);
    REQUIRE(validate_multi_diameter_tower_plan(input, forged).has_value());
}

TEST_CASE("Automatic tower fill reuses the planned purge strokes and material visits", "[MultiDiameter][SparseTower]")
{
    auto input = watch_tower();
    input.layout.width = 24.;
    input.use_purge_as_support = true;
    input.bridge_limit_mm = 4.;
    input.materials.front().auto_sparse_support = true;
    add_visit(input, 0.10, 0, 20.);
    add_visit(input, 0.40, 0, 1.);
    add_visit(input, 0.90, 0, 20.);
    const auto dense = build(input);
    auto plan = dense;
    REQUIRE(TowerPlanning::apply_sparse_tower_structure(input, plan));
    REQUIRE_FALSE(validate_multi_diameter_tower_plan(input, plan));
    REQUIRE(plan.schedule.size() == dense.schedule.size());
    for (size_t i = 0; i < plan.schedule.size(); ++i) {
        const auto &actual = plan.schedule[i], &planned = dense.schedule[i];
        REQUIRE(actual.band_id == planned.band_id);
        REQUIRE(actual.anchor_id == planned.anchor_id);
        REQUIRE(actual.filament_id == planned.filament_id);
    }
    REQUIRE(plan.bands.size() == dense.bands.size());
    for (size_t i = 0; i < plan.bands.size(); ++i) {
        const auto &actual = plan.bands[i], &planned = dense.bands[i];
        REQUIRE_FALSE(actual.paths.empty());
        REQUIRE(actual.purge_volume == planned.purge_volume);
        if (planned.purge_volume > 0.) {
            REQUIRE(actual.paths.front().kind == TowerPathKind::Purge);
            REQUIRE(actual.paths.front().path.polyline.points == planned.paths.front().path.polyline.points);
        }
    }
}

TEST_CASE("Purge rows can support a sparse tower without changing visits or credit", "[MultiDiameter][SparseTower][PurgeGrid]")
{
    auto input = watch_tower();
    input.materials.resize(1);
    input.materials.front() = {{0, 0, 0.4, {0.08, 0.28}}, 1, 0.45, 0.20, 0.95};
    input.materials.front().auto_sparse_support = true;
    input.common_shell = input.fixed_shell = input.use_purge_as_support = true;
    input.shell_filament = 0;
    input.shell_adhesion_category = 1;
    input.bridge_limit_mm = 10.;
    input.layout.minimum_slot_depth = 9.;
    input.layout.purge_start_offset = 2.;
    for (unsigned layer = 1; layer <= 12; ++layer) add_visit(input, 0.20 * layer, 0, 30.);

    SECTION("An optional grid retains the bed, wall, purge entry and every reservation") {
        input.layout.rotation_degrees = GENERATE(0., 7., 66.);
        CAPTURE(input.layout.rotation_degrees);
        auto selected = build(input);
        REQUIRE(TowerPlanning::apply_sparse_tower_structure(input, selected));
        const auto signature = selected.signature;
        const auto trial = TowerPlanning::purge_grid_candidate(input, selected);
        REQUIRE(trial);
        REQUIRE(trial->purge_grid);
        REQUIRE_FALSE(selected.purge_grid);
        REQUIRE(selected.signature == signature);
        REQUIRE_FALSE(validate_multi_diameter_tower_plan(input, selected));
        if (const auto error = validate_multi_diameter_tower_plan(input, *trial))
            FAIL("Grid validation failed at " << error->task_id << ": " << error->message);
        check_visits(input, *trial);
        REQUIRE(trial->schedule.size() == selected.schedule.size());
        for (size_t i = 0; i < selected.schedule.size(); ++i) {
            CHECK(trial->schedule[i].band_id == selected.schedule[i].band_id);
            CHECK(trial->schedule[i].anchor_id == selected.schedule[i].anchor_id);
            CHECK(trial->schedule[i].filament_id == selected.schedule[i].filament_id);
        }
        double saved = 0.;
        size_t grids = 0;
        REQUIRE(trial->bands.size() == selected.bands.size());
        for (size_t i = 0; i < selected.bands.size(); ++i) {
            const auto &old = selected.bands[i], &band = trial->bands[i];
            CAPTURE(band.id);
            saved += old.effective_volume - band.effective_volume;
            CHECK(band.supporting_bands == old.supporting_bands);
            CHECK(std::abs(old.purge_volume - band.purge_volume) < 0.0001);
            if (band.span.bottom_z <= EPSILON || band.kind == TowerBandKind::OuterWall) {
                REQUIRE(band.paths.size() == old.paths.size());
                for (size_t j = 0; j < band.paths.size(); ++j)
                    CHECK(band.paths[j].path.polyline.points == old.paths[j].path.polyline.points);
            }
            if (std::string_view(band.structure_reason) != "purge_grid") continue;
            ++grids;
            CHECK(band.sparse_structure);
            CHECK(band.span.bottom_z > EPSILON);
            CHECK(band.max_unsupported_mm <= input.bridge_limit_mm + EPSILON);
            REQUIRE(band.paths.size() == 2);
            REQUIRE(band.paths.front().kind == TowerPathKind::Purge);
            const auto &prefix = band.paths.front().path.polyline.points;
            REQUIRE(prefix.size() >= 3);
            REQUIRE(old.paths.front().path.polyline.points.size() >= 3);
            CHECK(std::equal(prefix.begin(), prefix.begin() + 3, old.paths.front().path.polyline.points.begin()));
            CHECK(prefix.back() == band.paths.back().path.polyline.points.front());
            CHECK(band.purge_volume >= 30. - 1.e-8);
        }
        CHECK(grids > 0);
        CHECK(saved > 0.);
    }

    SECTION("Extra backing below a shorter grid must not increase total structure") {
        input.layout.minimum_slot_depth = 8.5;
        auto selected = build(input);
        REQUIRE(TowerPlanning::apply_sparse_tower_structure(input, selected));
        const auto signature = selected.signature;
        CHECK_FALSE(TowerPlanning::purge_grid_candidate(input, selected));
        CHECK(selected.signature == signature);
        CHECK_FALSE(validate_multi_diameter_tower_plan(input, selected));
    }

    SECTION("Protected layouts, materials and process overrides stay on the selected paths") {
        const auto selected = build(input);
        SECTION("Dense structure") { input.compact_structure = false; }
        SECTION("Framework") { input.layout.framework = true; }
        SECTION("Explicit wall") { input.wall_filament = 0; }
        SECTION("Source aligned support") { input.source_aligned_support = true; }
        SECTION("Support only") { input.sparse_finish_fill = false; }
        SECTION("No qualified span") { input.materials.front().auto_sparse_support = false; }
        SECTION("Bridges disabled") { input.bridge_limit_mm = 0.; }
        SECTION("Custom spacing") { input.layout.purge.spacing = 1.1; }
        SECTION("Custom flow") { input.layout.purge.flow = 0.9; }
        CHECK_FALSE(TowerPlanning::purge_grid_candidate(input, selected));
    }
}

TEST_CASE("Calibrated ribs join the common shell without changing purge prefixes or the bed", "[MultiDiameter][CommonTowerShell][SparseTower]")
{
    auto input = watch_tower();
    input.common_shell = true;
    input.layout.width = 24.;
    input.bridge_limit_mm = 4.;
    input.materials.resize(2);
    input.materials[0].qualified_bridge_span_mm = 4.;
    input.materials[1].nozzle = {1, 1, 0.4, {0.06, 0.24}};
    input.materials[1].line_width = 0.45;
    input.materials[1].preferred_height = 0.18;
    input.bed_layer_heights = {{0, 0.10}, {1, 0.18}};
    add_visit(input, 0.10, 0, 20.);
    add_visit(input, 0.18, 1, 12.);
    add_visit(input, 0.40, 0, 1.);
    add_visit(input, 0.48, 1, 1.);
    add_visit(input, 0.90, 0, 20.);
    add_visit(input, 0.90, 1, 12.);

    SECTION("Without a qualified span the common tower keeps every dense row") {
        input.materials[0].qualified_bridge_span_mm = 0.;
        auto plan = build(input);
        REQUIRE(plan.shell_slot < plan.slots.size());
        const auto signature = plan.signature;
        CHECK_FALSE(TowerPlanning::apply_sparse_tower_structure(input, plan));
        CHECK(plan.signature == signature);
    }
    SECTION("Only the calibrated nozzle replaces structure with bonded ribs") {
        const auto dense = build(input);
        auto plan = dense;
        REQUIRE(plan.slots.size() == 2);
        REQUIRE(plan.shell_slot < plan.slots.size());
        REQUIRE(TowerPlanning::apply_sparse_tower_structure(input, plan));
        const auto failure = validate_multi_diameter_tower_plan(input, plan);
        if (failure) FAIL("Sparse common tower rejected at " << failure->task_id << ": " << failure->message);
        check_visits(input, plan);

        auto wall = std::find_if(plan.bands.begin(), plan.bands.end(),
            [](const TowerBand &band) { return band.kind == TowerBandKind::OuterWall; });
        REQUIRE(wall != plan.bands.end());
        const coord_t middle = scaled<coord_t>(input.layout.origin.x() + input.layout.width / 2.);
        bool saw_sparse = false;
        for (size_t i = 0; i < plan.bands.size(); ++i) {
            const TowerBand &band = plan.bands[i], &before = dense.bands[i];
            CAPTURE(band.id, band.span.top_z, band.structure_reason);
            REQUIRE(band.paths.size() == before.paths.size());
            if (band.kind == TowerBandKind::OuterWall)
                CHECK(band.slot == plan.shell_slot);
            for (size_t j = 0; j < band.paths.size(); ++j) {
                const auto &part = band.paths[j];
                if (!band.sparse_structure || j + 1 != band.paths.size()) {
                    CHECK(part.path.polyline.points == before.paths[j].path.polyline.points);
                    continue;
                }
                saw_sparse = true;
                REQUIRE(band.kind == TowerBandKind::Interior);
                REQUIRE(band.span.bottom_z > 0.);
                REQUIRE(band.filament_id == 0);
                REQUIRE((part.kind == TowerPathKind::SupportFill || part.kind == TowerPathKind::FinishFill));
                CHECK(part.path.length() < before.paths[j].path.length());
                Polygons rib_area;
                part.path.polygons_covered_by_width(rib_area, 0.f);
                const ExPolygons bonds = intersection_ex(union_ex(rib_area), wall->area);
                // Both ends of the sparse grid must physically join the two long shell sides.
                bool left = false, right = false;
                for (const ExPolygon &bond : bonds) {
                    const BoundingBox box = get_extents(bond);
                    left |= box.max.x() < middle;
                    right |= box.min.x() > middle;
                }
                CHECK(left);
                CHECK(right);
            }
        }
        REQUIRE(saw_sparse);

        // Holding the recorded coverage fixed isolates the tail-to-wall check:
        // the purge prefix or the old dense area must not stand in for a detached rib.
        auto detached = *std::find_if(plan.bands.begin(), plan.bands.end(),
            [](const TowerBand &band) { return band.sparse_structure; });
        for (Point &p : detached.paths.back().path.polyline.points)
            p.x() += scaled<coord_t>(0.1);
        const auto slot = TowerPlanning::interior_slot(plan, detached.slot);
        const char *reason = TowerPlanning::check_sparse_footprint(input, slot, detached,
            input.bridge_limit_mm, TowerPlanning::common_fill_height(plan));
        REQUIRE(reason);
        CHECK(std::string(reason) == "missing_common_wall_attachment");
    }
}

TEST_CASE("Tower lattice isolates neighbouring nozzles and shared material contact", "[MultiDiameter][SparseTower]")
{
    auto input = watch_tower();
    input.bridge_limit_mm = 4.;
    input.materials[0].qualified_bridge_span_mm = 4.;
    input.layout.width = 24.;
    add_visit(input, 0.100, 0, 20.);
    add_visit(input, 0.100, 1, 12.);
    add_visit(input, 0.400, 0, 1.);
    add_visit(input, 0.400, 1, 1.);
    add_visit(input, 0.900, 0, 20.);
    add_visit(input, 0.900, 1, 12.);
    bool separate_nozzles = false;
    SECTION("One calibrated diameter can save structure alongside an uncalibrated diameter") {
        input.materials[1].nozzle = {1, 1, 0.4, {0.04, 0.20}};
        input.materials[1].line_width = 0.42;
        separate_nozzles = true;
    }
    SECTION("Successive materials sharing a slot retain the original continuous contact") {
        input.materials[1].qualified_bridge_span_mm = 4.;
    }
    SECTION("Two materials sharing a common-shell partition keep dense contact above and below their interface") {
        input.common_shell = true;
        input.materials[1].qualified_bridge_span_mm = 4.;
        input.materials[2].nozzle = {2, 1, 0.4, {0.04, 0.20}};
        input.materials[2].line_width = 0.42;
        add_visit(input, 1.0, 2, 12.);
    }
    const auto dense = build(input);
    auto plan = dense;
    const bool changed = TowerPlanning::apply_sparse_tower_structure(input, plan);
    const auto failure = validate_multi_diameter_tower_plan(input, plan);
    if (failure) FAIL("Mixed tower rejected at " << failure->task_id << ": " << failure->message);
    check_disjoint_visits(plan);
    bool saw_contact = false;
    for (size_t i = 0; i < plan.bands.size(); ++i) {
        const TowerBand &band = plan.bands[i];
        const bool contact = band.paths.back().kind == TowerPathKind::MaterialContact;
        saw_contact |= contact;
        if (contact || (separate_nozzles && band.filament_id == 1)) {
            REQUIRE_FALSE(band.sparse_structure);
            REQUIRE(band.max_unsupported_mm == 0.);
            REQUIRE(band.paths.back().path.polyline.points == dense.bands[i].paths.back().path.polyline.points);
        }
    }
    if (separate_nozzles) {
        REQUIRE(plan.slots.size() == 2);
        REQUIRE(changed);
    } else {
        REQUIRE(plan.slots.size() == (input.common_shell ? 2 : 1));
        CHECK((plan.shell_slot != invalid_index) == input.common_shell);
        REQUIRE(saw_contact);
    }
}

TEST_CASE("Sparse bearings check emitted XY and the rounded corner before accepting an end landing", "[MultiDiameter][SparseTower]")
{
    auto input = watch_tower();
    input.bridge_limit_mm = input.materials.front().qualified_bridge_span_mm = 4.;
    const auto xy = [](double x, double y) { return Point::new_scale(x, y); };
    TowerBand lower, upper;
    upper.filament_id = 0;
    ExtrusionPath ribs(erWipeTower, 0.02, 0.225f, 0.1f);
    ribs.polyline.points = {xy(-1., 0.), xy(0., 0.), xy(0., -2.),
                            xy(3.8, -2.), xy(3.8, 0.), xy(4.8, 0.)};
    lower.paths.push_back({TowerPathKind::SupportFill, std::move(ribs)});
    ExtrusionPath stroke(erWipeTower, 0.02, 0.225f, 0.1f);
    // Export rounds Y to 0.040 mm. The flat portion of a square join
    // provides half a nominal bead. The real corner lands only 0.10515 mm.
    stroke.polyline.points = {xy(0., 0.04029), xy(4., 0.04029)};
    upper.paths.push_back({TowerPathKind::Purge, std::move(stroke)});
    const auto square = union_ex(lower.paths.front().path.polygons_covered_by_width(0.f));
    const Polylines old_landing = intersection_pl(Polylines{Polyline(xy(0., 0.040), xy(0.4, 0.040))}, square);
    REQUIRE(old_landing.size() == 1);
    REQUIRE(unscale<double>(old_landing.front().length()) == Approx(0.1125).margin(2. * SCALING_FACTOR));
    double measured = 0.;
    const auto rounded = TowerPlanning::rounded_bridge_bearings(lower);
    const char *failure = TowerPlanning::check_emitted_bridge_support(input, upper, {&rounded}, false, measured, {});
    REQUIRE(failure != nullptr);
    REQUIRE(std::string(failure) == "missing_bridge_landing");
    upper.paths.front().path.polyline.points.front() = xy(-0.02, 0.04029);
    REQUIRE(TowerPlanning::check_emitted_bridge_support(input, upper, {&rounded}, false, measured, {}) == nullptr);
    REQUIRE(measured == Approx(3.8 - 2. * std::sqrt(0.1125 * 0.1125 - 0.04 * 0.04)).margin(0.0001));
}
