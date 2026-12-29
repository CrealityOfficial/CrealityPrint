#include <catch2/catch.hpp>

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/FDM/FlushReceiver/Plan.hpp"
#include "libslic3r/FDM/FlushReceiver/Execution.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Flow.hpp"

#include <cmath>
#include <limits>

using namespace Slic3r;
using namespace Slic3r::FlushReceiver;

namespace {
ExtrusionPath program_path(double length = 10.)
{
    const Flow flow(0.44f, 0.2f, 0.4f);
    ExtrusionPath path(erSupportMaterial, flow.mm3_per_mm(), flow.width(), flow.height());
    path.polyline = Polyline(Points{Point::new_scale(0., 0.), Point::new_scale(length, 0.)});
    return path;
}

ExtrusionLoop program_loop(double side = 10.)
{
    auto path = program_path();
    path.polyline = Polyline(Points{Point::new_scale(0., 0.), Point::new_scale(side, 0.),
        Point::new_scale(side, side), Point::new_scale(0., side), Point::new_scale(0., 0.)});
    return ExtrusionLoop(path);
}

ReceiverReservation reservation_program(const ExtrusionEntity* first, const ExtrusionEntity* second)
{
    ReceiverReservation candidate;
    candidate.support_source = SupportReceiverSource::TreeProgram;
    candidate.source_generation = 7;
    candidate.support_program_id = 0;
    candidate.support_program_fingerprint = 91;
    candidate.source_layer_id = 3;
    candidate.source_entity_index = 2;
    candidate.entity = first;
    candidate.expected_print_mm3 = 100.;
    candidate.support_members = {{2, first, 10, 40., 35., 0., true},
                              {5, second, 20, 60., 55., 0., false}};
    return candidate;
}

ReceiverKey member_key(std::size_t root, std::size_t instance = 0)
{
    return {0, instance, 3, 0, root, ReceiverKind::SupportBody};
}

const ExecutionTransitionKey program_transition{0, 1, 0};
}

TEST_CASE("Tree program consumes every physical root and apportions only event credit",
          "[FlushReceiver][TreeProgram][Protocol]")
{
    const auto wall = program_loop();
    const auto infill = program_path();
    auto candidate = reservation_program(&wall, &infill);
    LayerPlan plan;
    auto& event = plan.add_transition(0.6, 0, 1, 50., 0.);
    REQUIRE(plan.reserve(event, candidate, 90.));
    REQUIRE(event.receivers.size() == 1);
    const auto& assigned = event.receivers.front();
    CHECK(assigned.credit_mm3 == 50.);
    CHECK(assigned.support_members[0].credit_mm3 == 35.);
    CHECK(assigned.support_members[1].credit_mm3 == 15.);
    CHECK(assigned.support_members[1].available_credit_mm3 == 55.);
    CHECK(event.external_mm3 == 0.);
    CHECK(plan.is_reserved(member_key(2)));
    CHECK(plan.is_reserved(member_key(5)));

    // A region label and an old TreeInterior classification cannot resell the
    // same native root, including the unused tail of a whole program.
    ReceiverReservation alias;
    alias.support_source = SupportReceiverSource::TreeInterior;
    alias.source_layer_id = 3;
    alias.source_entity_index = 5;
    alias.region_id = 999;
    alias.expected_print_mm3 = 60.;
    auto& later = plan.add_transition(0.6, 1, 0, 80., 0.);
    CHECK_FALSE(plan.reserve(later, alias));
    CHECK(later.external_mm3 == 80.);
}

TEST_CASE("Tree program reservation is atomic on a conflicting later member",
          "[FlushReceiver][TreeProgram][Protocol]")
{
    const auto wall = program_loop();
    const auto infill = program_path();
    LayerPlan plan;
    auto& earlier = plan.add_transition(0.6, 0, 1, 20., 0.);
    ReceiverReservation occupied;
    occupied.source_layer_id = 3;
    occupied.source_entity_index = 5;
    occupied.expected_print_mm3 = 20.;
    REQUIRE(plan.reserve(earlier, occupied));
    auto& event = plan.add_transition(0.6, 1, 0, 80., 0.);
    CHECK_FALSE(plan.reserve(event, reservation_program(&wall, &infill), 90.));
    auto first_key = occupied.key();
    first_key.source_entity_index = 2;
    CHECK_FALSE(plan.is_reserved(first_key));
    CHECK(event.receivers.empty());
    CHECK(event.external_mm3 == 80.);

    auto malformed = reservation_program(&wall, &infill);
    malformed.support_members[1].root_index = 2;
    CHECK_FALSE(plan.reserve(event, malformed, 90.));
    CHECK_FALSE(plan.is_reserved(first_key));
}

TEST_CASE("Tree program output is ordered and every zero-credit tail must complete",
          "[FlushReceiver][TreeProgram][Execution]")
{
    const bool withheld_first = GENERATE(false, true);
    ExecutionLedger ledger;
    const auto owner = member_key(2);
    const std::vector<ReceiverKey> members{owner, member_key(5)};
    REQUIRE(ledger.claim_program(owner, program_transition, members));
    if (withheld_first) {
        ledger.note_withheld_member(owner, 0);
        ledger.note_withheld_member(owner, 1);
    }
    ledger.begin_template(program_transition);
    ledger.complete_template(program_transition);
    ledger.begin_receiver(owner);
    CHECK_THROWS_AS(ledger.begin_member(owner, 1), std::logic_error);
    ledger.begin_member(owner, 0);
    CHECK_THROWS_AS(ledger.complete_member(owner, 0, 0.), std::logic_error);
    ledger.complete_member(owner, 0, 40.);
    CHECK_THROWS_AS(ledger.complete_receiver(owner), std::logic_error);
    CHECK_THROWS_AS(ledger.begin_member(owner, 0), std::logic_error);
    ledger.begin_member(owner, 1);
    ledger.complete_member(owner, 1, 60.);
    ledger.complete_receiver(owner);
    if (!withheld_first) {
        ledger.note_withheld_member(owner, 0);
        ledger.note_withheld_member(owner, 1);
    }
    CHECK_THROWS_AS(ledger.note_withheld_member(owner, 1), std::logic_error);
    CHECK_NOTHROW(ledger.require_event_complete());
    REQUIRE(ledger.state(owner)->support_members.size() == 2);
    CHECK(ledger.state(owner)->support_members[1].actual_mm3 == 60.);
    CHECK_FALSE(ledger.can_refund(owner));
}

TEST_CASE("Execution cannot mix normal wall prerequisites with receiver members",
          "[FlushReceiver][TreeProgram][Execution]")
{
    ExecutionLedger ledger;
    const auto owner = member_key(2);
    const auto tail = member_key(5);
    REQUIRE(ledger.claim_program(owner, program_transition, {owner, tail}));
    CHECK_FALSE(ledger.claim(tail, {1, 0, 0}));
    auto later = member_key(8);
    PredecessorExecutionRequirement normal{{0, 0, 3, 5, 7}, 92, 0};
    CHECK_THROWS_AS(ledger.claim(later, {1, 0, 0}, {normal}), std::logic_error);
    REQUIRE(ledger.can_refund(owner));
    ledger.release(owner);
    REQUIRE(ledger.claim(tail, {1, 0, 0}));
    // Conflicting tail must not claim a free anchor or mutate the owner map.
    CHECK_FALSE(ledger.claim_program(owner, program_transition, {owner, tail}));
    CHECK(ledger.state(owner) == nullptr);
    CHECK(ledger.claim(owner, program_transition));
}

TEST_CASE("Program claims retain independent instance output and release all members",
          "[FlushReceiver][TreeProgram][Execution]")
{
    ExecutionLedger ledger;
    REQUIRE(ledger.claim_program(member_key(2), program_transition, {member_key(2), member_key(5)}));
    REQUIRE(ledger.claim_program(member_key(2, 1), program_transition, {member_key(2, 1), member_key(5, 1)}));
    ledger.release(member_key(2));
    CHECK(ledger.state(member_key(2, 1)) != nullptr);
    CHECK(ledger.claim(member_key(5), program_transition));
}

TEST_CASE("Native Loop credit includes seam clipping and split serialization losses",
          "[FlushReceiver][TreeProgram][Capacity]")
{
    const auto loop = program_loop();
    ReceiverRootMetrics metrics;
    REQUIRE(measure_receiver_root(loop, 0.6, metrics));
    CHECK(metrics.nominal_mm3 == Approx(loop.total_volume()));
    CHECK(metrics.seam_clip_loss_mm3 == Approx(loop.paths.front().mm3_per_mm * 0.6));
    const double area = PI * 1.75 * 1.75 / 4.;
    const double flow_ratio = 1.08;
    const double credit = receiver_available_credit_after_clipping_mm3(
        metrics.nominal_mm3 * flow_ratio, metrics.seam_clip_loss_mm3 * flow_ratio,
        metrics.e_quantization_steps, area);
    CHECK(credit > 0.);
    CHECK(credit < (metrics.nominal_mm3 - metrics.seam_clip_loss_mm3) * flow_ratio);
    std::size_t unsplit_steps = 0;
    REQUIRE(accumulate_receiver_e_quantization_steps(loop.paths.front().polyline.points.size(), unsplit_steps));
    CHECK(metrics.e_quantization_steps > unsplit_steps);
    CHECK(loop.paths.front().polyline.points.front() == loop.paths.front().polyline.points.back());
}

TEST_CASE("A clipped-away mandatory Loop cannot hide behind a positive ordered sibling",
          "[FlushReceiver][TreeProgram][Capacity]")
{
    ExtrusionEntityCollection root;
    root.no_sort = true;
    root.append(program_path(50.));
    root.append(program_loop(0.01));
    ReceiverRootMetrics unchanged;
    unchanged.nominal_mm3 = 12.;
    unchanged.seam_clip_loss_mm3 = 3.;
    unchanged.e_quantization_steps = 9;
    CHECK_FALSE(measure_receiver_root(root, 0.6, unchanged));
    CHECK(unchanged.nominal_mm3 == 12.);
    CHECK(unchanged.seam_clip_loss_mm3 == 3.);
    CHECK(unchanged.e_quantization_steps == 9);
    CHECK(root.no_sort);
}

TEST_CASE("Open native walls are measured without re-closing or duplicate clipping",
          "[FlushReceiver][TreeProgram][Capacity]")
{
    ExtrusionEntityCollection root;
    root.no_sort = true;
    root.append(program_path(9.95));
    root.append(program_path(8.95));
    ReceiverRootMetrics metrics;
    REQUIRE(measure_receiver_root(root, 0.6, metrics));
    CHECK(metrics.seam_clip_loss_mm3 == 0.);
    CHECK(metrics.nominal_mm3 == Approx(root.total_volume()));
    CHECK_FALSE(measure_receiver_root(root, -0.1, metrics));
    CHECK(receiver_available_credit_after_clipping_mm3(1., 1., 10, 2.4) == 0.);
    CHECK(receiver_available_credit_after_clipping_mm3(1., 0., 0, 2.4) == 0.);
}
