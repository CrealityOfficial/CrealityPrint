#ifdef _WIN32
// Public headers must also compile after the Windows COM interface macro.
#include <basetyps.h>
#endif

#include "libslic3r/FDM/FlushReceiver/Plan.hpp"

#include <array>
#include <iostream>
#include <stdexcept>
#include <string>

// This standalone value-only executable owns the scale normally defined by libslic3r.cpp.
double SCALING_FACTOR = 0.00001;

using namespace Slic3r::FlushReceiver;

namespace {

void check(bool condition, const char* expression, int line)
{
    if (!condition)
        throw std::runtime_error(std::string("line ") + std::to_string(line) + ": " + expression);
}
#define CHECK(condition) check(bool(condition), #condition, __LINE__)

bool close(double lhs, double rhs)
{
    return std::abs(lhs - rhs) <= 1e-9;
}

ReceiverReservation receiver(double volume, std::size_t entity = 0,
                             ReceiverKind kind = ReceiverKind::SupportBody,
                             std::size_t instance = 0, std::size_t region = 0,
                             std::size_t object = 0, std::size_t layer = 0)
{
    ReceiverReservation result;
    result.object_id = object;
    result.instance_id = instance;
    result.source_layer_id = layer;
    result.region_id = region;
    result.source_entity_index = entity;
    result.kind = kind;
    result.expected_print_mm3 = volume;
    return result;
}

void conserved(const TransitionPlan& transition)
{
    CHECK(std::isfinite(transition.external_mm3));
    CHECK(std::isfinite(transition.internal_credit_mm3));
    CHECK(transition.external_mm3 >= transition.external_min_mm3);
    CHECK(close(transition.support_credit_mm3() + transition.skeleton_credit_mm3(), transition.internal_credit_mm3));
    CHECK(close(transition.external_mm3 + transition.internal_credit_mm3,
                std::max(transition.required_mm3, transition.external_min_mm3)));
    double assigned = 0.;
    for (const auto& group : transition.receivers) {
        CHECK(group.credit_mm3 > 0.);
        CHECK(group.credit_mm3 <= group.expected_print_mm3);
        assigned += group.credit_mm3;
    }
    CHECK(close(assigned, transition.internal_credit_mm3));
}

void partial_capacity_keeps_external_remainder()
{
    LayerPlan plan;
    auto& transition = plan.add_transition(0.6, 0, 1, 100., 10.);
    auto group = receiver(30.);
    group.credit_mm3 = 999.; // Candidates cannot supply their own discount.
    CHECK(plan.reserve(transition, group));
    CHECK(close(transition.internal_credit_mm3, 30.));
    CHECK(close(transition.external_mm3, 70.));
    CHECK(close(transition.remaining_credit_mm3(), 60.));
    CHECK(close(transition.support_credit_mm3(), 30.));
    CHECK(close(transition.skeleton_credit_mm3(), 0.));
    CHECK(plan.is_reserved(group.key()));
    conserved(transition);
}

void shared_pool_covers_demand_above_external_floor()
{
    LayerPlan plan;
    auto& transition = plan.add_transition(0.6, 0, 1, 100., 10.);
    CHECK(plan.reserve(transition, receiver(40., 0)));
    CHECK(plan.reserve(transition, receiver(70., 0, ReceiverKind::Skeleton)));
    CHECK(close(transition.support_credit_mm3(), 40.));
    CHECK(close(transition.skeleton_credit_mm3(), 50.));
    CHECK(close(transition.external_mm3, 10.));
    CHECK(close(transition.remaining_credit_mm3(), 0.));
    CHECK(close(transition.receivers.back().expected_print_mm3, 70.));
    CHECK(!plan.reserve(transition, receiver(5., 1)));
    CHECK(!plan.is_reserved(receiver(5., 1).key()));
    conserved(transition);
}

void floor_exceeding_demand_is_not_transferable()
{
    LayerPlan plan;
    auto& transition = plan.add_transition(0.6, 0, 1, 20., 30.);
    const auto group = receiver(50.);
    CHECK(close(transition.external_mm3, 30.));
    CHECK(!plan.reserve(transition, group));
    CHECK(!plan.is_reserved(group.key()));
    conserved(transition);
    auto& next = plan.add_transition(0.6, 1, 2, 15., 0.);
    CHECK(plan.reserve(next, group)); // A failed reservation did not consume geometry.
    conserved(next);
}

void whole_group_tail_is_never_reused()
{
    LayerPlan plan;
    const auto oversized = receiver(80.);
    auto& first = plan.add_transition(0.6, 0, 1, 50., 0.);
    CHECK(plan.reserve(first, oversized));
    CHECK(close(first.receivers.front().credit_mm3, 50.));
    CHECK(close(first.receivers.front().expected_print_mm3, 80.));
    conserved(first);
    auto& next = plan.add_transition(0.6, 1, 2, 40., 0.);
    CHECK(!plan.reserve(next, oversized)); // The unused 30 mm3 stays in the emitted group.
    CHECK(plan.reserve(next, receiver(20., 1)));
    CHECK(close(next.internal_credit_mm3, 20.));
    CHECK(close(next.external_mm3, 20.));
    conserved(next);
}

void copies_have_independent_reservations()
{
    LayerPlan plan;
    auto& transition = plan.add_transition(0.6, 0, 1, 40., 0.);
    const auto first_copy = receiver(10., 3, ReceiverKind::SupportBody, 0);
    const auto second_copy = receiver(10., 3, ReceiverKind::SupportBody, 1);
    CHECK(plan.reserve(transition, first_copy));
    CHECK(!plan.reserve(transition, first_copy));
    CHECK(plan.reserve(transition, second_copy));
    CHECK(transition.receivers.size() == 2);
    CHECK(close(transition.internal_credit_mm3, 20.));
    conserved(transition);
}

void regions_objects_and_layers_do_not_alias()
{
    LayerPlan plan;
    auto& transition = plan.add_transition(0.6, 0, 1, 100., 0.);
    const std::array<ReceiverReservation, 5> groups {{
        receiver(5., 0, ReceiverKind::Skeleton, 0, 0, 0, 0),
        receiver(5., 0, ReceiverKind::Skeleton, 0, 1, 0, 0),
        receiver(5., 0, ReceiverKind::Skeleton, 0, 0, 1, 0),
        receiver(5., 0, ReceiverKind::Skeleton, 0, 0, 0, 1),
        receiver(5., 1, ReceiverKind::Skeleton, 0, 0, 0, 0),
    }};
    for (const auto& group : groups)
        CHECK(plan.reserve(transition, group));
    for (const auto& group : groups) {
        CHECK(plan.is_reserved(group.key()));
        CHECK(!plan.reserve(transition, group));
    }
    CHECK(transition.receivers.size() == groups.size());
    CHECK(close(transition.internal_credit_mm3, 25.));
    conserved(transition);
}

void repeated_pairs_use_distinct_occurrences()
{
    LayerPlan plan;
    plan.add_transition(0.6, 0, 1, 20., 0.);
    plan.add_transition(0.6, 1, 0, 30., 0.);
    plan.add_transition(0.6, 0, 1, 40., 0.);
    CHECK(plan.transitions[0].occurrence == 0);
    CHECK(plan.transitions[1].occurrence == 0);
    CHECK(plan.transitions[2].occurrence == 1);
    CHECK(plan.find(0, 1) == &plan.transitions[0]);
    CHECK(plan.find(0, 1, 1) == &plan.transitions[2]);
    CHECK(plan.find(0, 1, 2) == nullptr);
    CHECK(plan.find(2, 1) == nullptr);
    CHECK(plan.reserve(plan.transitions[0], receiver(10., 0)));
    CHECK(!plan.reserve(plan.transitions[2], receiver(10., 0)));
    CHECK(plan.reserve(plan.transitions[2], receiver(10., 1)));
    CHECK(close(plan.transitions[0].external_mm3, 10.));
    CHECK(close(plan.transitions[2].external_mm3, 30.));
    conserved(plan.transitions[0]);
    conserved(plan.transitions[2]);
}

void invalid_group_volume_never_consumes_a_key()
{
    const std::array<double, 5> invalid {{0., -1., std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()}};
    for (double volume : invalid) {
        LayerPlan plan;
        auto& transition = plan.add_transition(0.6, 0, 1, 20., 0.);
        const auto group = receiver(volume);
        CHECK(!plan.reserve(transition, group));
        CHECK(!plan.is_reserved(group.key()));
        CHECK(transition.receivers.empty());
        CHECK(close(transition.external_mm3, 20.));
        CHECK(plan.reserve(transition, receiver(5.)));
        conserved(transition);
    }
}

void invalid_demand_and_floor_remain_finite()
{
    const std::array<double, 4> invalid {{-1., std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()}};
    for (double value : invalid) {
        LayerPlan plan;
        auto& no_demand = plan.add_transition(0.6, 0, 1, value, 5.);
        CHECK(close(no_demand.required_mm3, 0.));
        CHECK(!plan.reserve(no_demand, receiver(10.)));
        conserved(no_demand);
        auto& no_floor = plan.add_transition(0.6, 1, 2, 10., value);
        CHECK(close(no_floor.external_min_mm3, 0.));
        CHECK(plan.reserve(no_floor, receiver(20.)));
        CHECK(close(no_floor.external_mm3, 0.));
        conserved(no_floor);
    }
}

void all_events_share_one_layer_balance()
{
    LayerPlan plan;
    const auto support_a = receiver(30., 0);
    const auto skeleton_b = receiver(40., 0, ReceiverKind::Skeleton);
    const auto support_c = receiver(60., 1);
    auto& first = plan.add_transition(0.6, 0, 1, 70., 10.);
    CHECK(plan.reserve(first, support_a));
    CHECK(plan.reserve(first, skeleton_b));
    CHECK(close(first.internal_credit_mm3, 60.));
    conserved(first);
    auto& second = plan.add_transition(0.6, 1, 2, 50., 10.);
    CHECK(!plan.reserve(second, support_a));
    CHECK(!plan.reserve(second, skeleton_b));
    CHECK(plan.reserve(second, support_c));
    CHECK(close(second.internal_credit_mm3, 40.));
    conserved(second);
    auto& third = plan.add_transition(0.6, 2, 1, 40., 0.);
    CHECK(!plan.reserve(third, support_a));
    CHECK(!plan.reserve(third, skeleton_b));
    CHECK(!plan.reserve(third, support_c));
    CHECK(close(third.internal_credit_mm3, 0.));
    CHECK(close(third.external_mm3, 40.));
    conserved(third);
    // Rebuilding a plan starts a new generation without stale reservations.
    LayerPlan rebuilt;
    auto& regenerated = rebuilt.add_transition(0.6, 0, 1, 70., 10.);
    CHECK(rebuilt.reserve(regenerated, support_a));
    conserved(regenerated);
}

void tree_predecessors_never_supply_or_consume_capacity()
{
    LayerPlan plan;
    auto& transition = plan.add_transition(0.6, 0, 1, 100., 10.);
    auto interior = receiver(20., 7);
    interior.support_source = SupportReceiverSource::TreeInterior;
    interior.source_generation = 42;
    TreePredecessorReservation wall;
    wall.root_index = 3;
    wall.source_generation = 42;
    wall.geometry_fingerprint = 876;
    wall.original_extruder = 0;
    interior.tree_predecessors.push_back(wall);
    wall.root_index = 4;
    wall.geometry_fingerprint = 877;
    interior.tree_predecessors.push_back(wall);
    CHECK(plan.reserve(transition, interior));
    CHECK(transition.receivers.size() == 1);
    CHECK(close(transition.internal_credit_mm3, 20.));
    CHECK(close(transition.external_mm3, 80.));
    CHECK(transition.receivers.front().tree_predecessors.size() == 2);
    CHECK(transition.receivers.front().tree_predecessors[0].root_index == 3);
    CHECK(transition.receivers.front().tree_predecessors[1].geometry_fingerprint == 877);
    // Protected walls are execution prerequisites, not additional reservations
    // and not printable group tails that another demand may consume as credit.
    CHECK(!plan.is_reserved(receiver(1., 3).key()));
    CHECK(!plan.is_reserved(receiver(1., 4).key()));
    conserved(transition);
}

void tree_predecessor_recipes_are_copied_per_instance_not_completion_receipts()
{
    LayerPlan plan;
    auto& transition = plan.add_transition(0.6, 0, 1, 35., 5.);
    auto interior = receiver(20., 7);
    interior.support_source = SupportReceiverSource::TreeInterior;
    interior.source_generation = 42;
    TreePredecessorReservation wall;
    wall.root_index = 3;
    wall.source_generation = 42;
    wall.geometry_fingerprint = 876;
    wall.original_extruder = 0;
    interior.tree_predecessors.push_back(wall);
    CHECK(plan.reserve(transition, interior));
    interior.instance_id = 1;
    CHECK(plan.reserve(transition, interior));
    CHECK(transition.receivers.size() == 2);
    CHECK(close(transition.receivers[0].credit_mm3, 20.));
    CHECK(close(transition.receivers[1].credit_mm3, 10.));
    CHECK(close(transition.receivers[1].expected_print_mm3, 20.));
    CHECK(transition.receivers[0].instance_id == 0);
    CHECK(transition.receivers[1].instance_id == 1);
    for (const auto& reserved : transition.receivers) {
        CHECK(reserved.tree_predecessors.size() == 1);
        CHECK(reserved.tree_predecessors[0].source_generation == reserved.source_generation);
        CHECK(reserved.tree_predecessors[0].original_extruder == 0);
        CHECK(reserved.tree_predecessors[0].geometry_fingerprint == 876);
    }
    conserved(transition);

    // Export copies the immutable recipes before preflight. Mutating a failed
    // copy cannot change another instance's recipe or the original planning data.
    LayerPlan executable = plan;
    executable.transitions[0].receivers[0].tree_predecessors.clear();
    CHECK(plan.transitions[0].receivers[0].tree_predecessors.size() == 1);
    CHECK(executable.transitions[0].receivers[1].tree_predecessors.size() == 1);
    LayerPlan rebuilt;
    CHECK(rebuilt.transitions.empty());
    CHECK(!rebuilt.is_reserved(interior.key()));
}

void tree_protection_recipes_never_supply_capacity()
{
    LayerPlan plan;
    auto& transition = plan.add_transition(0.6, 0, 1, 100., 10.);
    auto interior = receiver(20., 7);
    interior.support_source = SupportReceiverSource::TreeInterior;
    interior.source_generation = 42;
    auto& window = interior.tree_protection_window;
    window.source_generation = 42;
    window.region_index = 0;
    window.component_id = 0;
    window.region_scoped = true;
    window.geometry_fingerprint = 555;
    // The region is explicitly proven even with no related protected roots.
    CHECK(plan.reserve(transition, interior));
    CHECK(transition.receivers.front().tree_protection_window.roots.empty());
    CHECK(transition.receivers.front().tree_protection_window.geometry_fingerprint == 555);
    CHECK(close(transition.internal_credit_mm3, 20.));
    conserved(transition);

    // A later instance uses a complete global fallback recipe. Its contact
    // roots are upper-bound guards, never extra capacity or receiver keys.
    interior.instance_id = 1;
    window.region_scoped = false;
    window.geometry_fingerprint = 556;
    window.roots.push_back({3, nullptr, 42, 789, 1});
    window.roots.push_back({4, nullptr, 42, 790, 1});
    CHECK(plan.reserve(transition, interior));
    CHECK(transition.receivers.size() == 2);
    CHECK(close(transition.internal_credit_mm3, 40.));
    CHECK(close(transition.external_mm3, 60.));
    CHECK(!plan.is_reserved(receiver(1., 3, ReceiverKind::SupportBody, 1).key()));
    CHECK(!plan.is_reserved(receiver(1., 4, ReceiverKind::SupportBody, 1).key()));
    CHECK(transition.receivers[1].tree_protection_window.roots.size() == 2);
    conserved(transition);
}

void tree_region_proofs_cannot_mint_another_group_identity()
{
    LayerPlan plan;
    auto& transition = plan.add_transition(0.6, 0, 1, 100., 10.);
    auto interior = receiver(20., 7);
    interior.support_source = SupportReceiverSource::TreeInterior;
    interior.source_generation = 42;
    interior.tree_protection_window.source_generation = 42;
    interior.tree_protection_window.region_index = 0;
    interior.tree_protection_window.component_id = 0;
    interior.tree_protection_window.region_scoped = true;
    interior.tree_protection_window.geometry_fingerprint = 555;
    interior.tree_protection_window.roots.push_back({3, nullptr, 42, 789, 1});
    CHECK(plan.reserve(transition, interior));
    interior.tree_protection_window.region_index = 1;
    interior.tree_protection_window.component_id = 1;
    interior.tree_protection_window.geometry_fingerprint = 556;
    CHECK(!plan.reserve(transition, interior));
    CHECK(transition.receivers.size() == 1);
    CHECK(close(transition.internal_credit_mm3, 20.));
    conserved(transition);

    LayerPlan executable = plan;
    executable.transitions[0].receivers[0].tree_protection_window.roots.clear();
    executable.transitions[0].receivers[0].tree_protection_window.region_scoped = false;
    CHECK(plan.transitions[0].receivers[0].tree_protection_window.roots.size() == 1);
    CHECK(plan.transitions[0].receivers[0].tree_protection_window.region_scoped);
    CHECK(plan.transitions[0].receivers[0].tree_protection_window.region_index == 0);
}

void conservative_credit_preserves_whole_group_identity_and_volume()
{
    LayerPlan plan;
    auto& transition = plan.add_transition(0.6, 0, 1, 10., 0.);
    const auto source = receiver(15.);
    CHECK(!plan.reserve(transition, source, 0.));
    CHECK(!plan.reserve(transition, source, -1.));
    CHECK(!plan.reserve(transition, source, std::numeric_limits<double>::quiet_NaN()));
    CHECK(!plan.is_reserved(source.key()));
    CHECK(plan.reserve(transition, source, 9.));
    CHECK(close(transition.receivers.front().expected_print_mm3, 15.));
    CHECK(close(transition.receivers.front().credit_mm3, 9.));
    CHECK(close(transition.external_mm3, 1.));
    CHECK(!plan.reserve(transition, source, 15.));
    CHECK(plan.reserve(transition, receiver(3., 1), 100.));
    CHECK(close(transition.external_mm3, 0.));
    CHECK(close(transition.internal_credit_mm3, 10.));
    conserved(transition);
}

void fractional_volume_preserves_conservation()
{
    LayerPlan plan;
    auto& transition = plan.add_transition(0.6, 0, 1, 0.3, 0.2);
    CHECK(plan.reserve(transition, receiver(0.2)));
    CHECK(close(transition.internal_credit_mm3, 0.1));
    CHECK(close(transition.external_mm3, 0.2));
    CHECK(!plan.reserve(transition, receiver(0.1, 1)));
    conserved(transition);
}

void complete_matrix_threshold_and_refund()
{
    for (double capacity : {76.999999, 77., 90.}) {
        LayerPlan plan;
        auto& event = plan.add_transition(.6, 0, 1, 77., 0.);
        const auto source = receiver(capacity);
        CHECK(plan.reserve(event, source));
        CHECK(event.full_internal_coverage() == (capacity >= 77.));
        if (capacity < 77.) {
            plan.release(event);
            CHECK(event.receivers.empty());
            CHECK(event.internal_credit_mm3 == 0.);
            CHECK(event.external_mm3 == 77.);
            CHECK(!plan.is_reserved(source.key()));
            auto& later = plan.add_transition(.6, 1, 2, 60., 0.);
            CHECK(plan.reserve(later, source));
            CHECK(later.full_internal_coverage());
        }
    }
}

} // namespace

int main()
{
    const std::array<std::pair<const char*, void (*)()>, 17> cases {{
        {"complete matrix threshold and refund", complete_matrix_threshold_and_refund},
        {"conservative physical credit", conservative_credit_preserves_whole_group_identity_and_volume},
        {"partial capacity", partial_capacity_keeps_external_remainder},
        {"mixed receiver pool and floor", shared_pool_covers_demand_above_external_floor},
        {"floor above demand", floor_exceeding_demand_is_not_transferable},
        {"whole group tail", whole_group_tail_is_never_reused},
        {"copy identity", copies_have_independent_reservations},
        {"region/object/layer identity", regions_objects_and_layers_do_not_alias},
        {"repeated pair occurrences", repeated_pairs_use_distinct_occurrences},
        {"invalid group volume", invalid_group_volume_never_consumes_a_key},
        {"invalid demand and floor", invalid_demand_and_floor_remain_finite},
        {"shared layer balance", all_events_share_one_layer_balance},
        {"fractional conservation", fractional_volume_preserves_conservation},
        {"tree predecessors have no budget", tree_predecessors_never_supply_or_consume_capacity},
        {"tree predecessor instance recipes", tree_predecessor_recipes_are_copied_per_instance_not_completion_receipts},
        {"tree protection has no budget", tree_protection_recipes_never_supply_capacity},
        {"tree region proof and group identity", tree_region_proofs_cannot_mint_another_group_identity},
    }};
    int failures = 0;
    for (const auto& test : cases) {
        try {
            test.second();
            std::cout << "PASS " << test.first << '\n';
        } catch (const std::exception& error) {
            ++failures;
            std::cerr << "FAIL " << test.first << ": " << error.what() << '\n';
        }
    }
    std::cout << (cases.size() - failures) << '/' << cases.size() << " receiver ledger cases passed\n";
    return failures == 0 ? 0 : 1;
}
