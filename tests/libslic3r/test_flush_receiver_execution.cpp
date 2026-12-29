#include <catch2/catch.hpp>

#include "libslic3r/FDM/FlushReceiver/Execution.hpp"

using namespace Slic3r::FlushReceiver;

namespace {
ReceiverKey execution_group(std::size_t copy = 0, std::size_t root = 2)
{
    return {3, copy, 4, 0, root, ReceiverKind::SupportBody};
}
const ExecutionTransitionKey target_change {0, 1, 0};
void finish_receiver(ExecutionLedger& ledger, const ReceiverKey& group)
{
    ledger.begin_receiver(group);
    ledger.complete_receiver(group);
}
}

TEST_CASE("Receiver preparation can refund only before any execution boundary", "[FlushReceiver][Execution]")
{
    ExecutionLedger ledger;
    const ReceiverKey group = execution_group();
    REQUIRE(ledger.claim(group, target_change));
    REQUIRE(ledger.can_refund(group));
    ledger.release(group);
    CHECK(ledger.state(group) == nullptr);
    CHECK_NOTHROW(ledger.require_event_complete());

    REQUIRE(ledger.claim(group, target_change));
    ledger.note_withheld(group);
    CHECK_FALSE(ledger.can_refund(group));
    CHECK_THROWS_AS(ledger.release(group), std::logic_error);
    CHECK_THROWS_AS(ledger.begin_event(), std::logic_error);
    ledger.begin_template(target_change);
    ledger.complete_template(target_change);
    finish_receiver(ledger, group);
    CHECK(ledger.state(group)->withheld);
    CHECK_NOTHROW(ledger.require_event_complete());
}

TEST_CASE("Discounted templates commit receivers even before original slots are skipped", "[FlushReceiver][Execution]")
{
    ExecutionLedger ledger;
    const ReceiverKey group = execution_group();
    REQUIRE(ledger.claim(group, target_change));
    CHECK_THROWS_AS(ledger.begin_receiver(group), std::logic_error);
    ledger.begin_template(target_change);
    CHECK_FALSE(ledger.state(group)->withheld);
    CHECK_FALSE(ledger.can_refund(group));
    CHECK_THROWS_AS(ledger.release(group), std::logic_error);
    CHECK_THROWS_AS(ledger.begin_receiver(group), std::logic_error);
    CHECK_THROWS_AS(ledger.require_event_complete(), std::logic_error);
    CHECK_THROWS_AS(ledger.claim(execution_group(1), target_change), std::logic_error);
    ledger.complete_template(target_change);
    finish_receiver(ledger, group);
    CHECK_NOTHROW(ledger.require_event_complete());
    CHECK_THROWS_AS(ledger.begin_template(target_change), std::logic_error);
}

TEST_CASE("Receiver first and original slot first both preserve one output receipt", "[FlushReceiver][Execution]")
{
    const bool withheld_first = GENERATE(false, true);
    ExecutionLedger ledger;
    const ReceiverKey group = execution_group();
    REQUIRE(ledger.claim(group, target_change));
    if (withheld_first)
        ledger.note_withheld(group);
    ledger.begin_template(target_change);
    ledger.complete_template(target_change);
    ledger.begin_receiver(group);
    CHECK_FALSE(ledger.can_refund(group));
    ledger.complete_receiver(group);
    if (!withheld_first)
        ledger.note_withheld(group);
    CHECK(ledger.state(group)->withheld);
    CHECK(ledger.state(group)->output == ReceiverOutputState::Completed);
    CHECK_THROWS_AS(ledger.begin_receiver(group), std::logic_error);
    CHECK_THROWS_AS(ledger.complete_receiver(group), std::logic_error);
    CHECK_THROWS_AS(ledger.release(group), std::logic_error);
    CHECK_NOTHROW(ledger.require_event_complete());
}

TEST_CASE("Prototype copies and repeated transitions have independent execution identities", "[FlushReceiver][Execution]")
{
    ExecutionLedger ledger;
    const ReceiverKey first = execution_group(0);
    const ReceiverKey second = execution_group(1);
    const ExecutionTransitionKey later_change {0, 1, 1};
    REQUIRE(ledger.claim(first, target_change));
    CHECK_FALSE(ledger.claim(first, target_change));
    REQUIRE(ledger.claim(second, later_change));
    ledger.note_withheld(first);
    CHECK_FALSE(ledger.state(second)->withheld);
    ledger.begin_template(target_change);
    ledger.complete_template(target_change);
    finish_receiver(ledger, first);
    CHECK_FALSE(ledger.completed(second));
    CHECK(ledger.can_refund(second));
    CHECK_THROWS_AS(ledger.begin_event(), std::logic_error);
    ledger.begin_template(later_change);
    ledger.complete_template(later_change);
    finish_receiver(ledger, second);
    CHECK_NOTHROW(ledger.begin_event());
    CHECK(ledger.state(first) == nullptr);
    CHECK(ledger.state(second) == nullptr);
}

TEST_CASE("Failed receiver events cannot be cleared as if a later layer repaired them", "[FlushReceiver][Execution]")
{
    ExecutionLedger ledger;
    const ReceiverKey group = execution_group();
    REQUIRE(ledger.claim(group, target_change));
    ledger.begin_template(target_change);
    ledger.complete_template(target_change);
    ledger.begin_receiver(group);
    ledger.fail_receiver(group);
    CHECK_FALSE(ledger.can_refund(group));
    CHECK_THROWS_AS(ledger.require_event_complete(), std::logic_error);
    CHECK_THROWS_AS(ledger.begin_event(), std::logic_error);
    CHECK_THROWS_AS(ledger.note_withheld(group), std::logic_error);
    // Cancellation/re-export explicitly discards the abandoned export state.
    // An ordinary next-Z event must never use this operation to hide failure.
    ledger.reset_export();
    CHECK_NOTHROW(ledger.begin_event());
    REQUIRE(ledger.claim(group, target_change));
    CHECK(ledger.can_refund(group));
}

TEST_CASE("External only transitions still require a verified complete template", "[FlushReceiver][Execution]")
{
    ExecutionLedger ledger;
    ledger.begin_template(target_change);
    CHECK_THROWS_AS(ledger.require_event_complete(), std::logic_error);
    ledger.complete_template(target_change);
    CHECK_NOTHROW(ledger.require_event_complete());
    CHECK_NOTHROW(ledger.begin_event());
}


namespace {
PredecessorExecutionRequirement wall_requirement(std::size_t copy = 0, std::size_t root = 0,
                                                 std::uint64_t generation = 7)
{
    return {{3, copy, 4, root, generation}, 1234567, 0};
}
}

TEST_CASE("Tree wall receipts must precede every discounted template", "[FlushReceiver][Execution][TreeReceiverV1B]")
{
    ExecutionLedger ledger;
    const auto group = execution_group();
    const auto wall = wall_requirement();
    REQUIRE(ledger.claim(group, target_change, {wall}));
    CHECK_FALSE(ledger.predecessors_completed(group));
    CHECK_THROWS_AS(ledger.begin_template(target_change), std::logic_error);
    // Missing readiness did not generate the template. A preflight caller
    // could still release this unused group; withholding independently commits it.
    CHECK(ledger.can_refund(group));
    ledger.note_withheld(group);
    CHECK_FALSE(ledger.can_refund(group));
    CHECK_THROWS_AS(ledger.release(group), std::logic_error);
    CHECK_THROWS_AS(ledger.begin_event(), std::logic_error);
    ledger.complete_predecessor(wall.key, 0, wall.geometry_fingerprint, 0.15);
    CHECK(ledger.predecessors_completed(group));
    ledger.begin_template(target_change);
    ledger.complete_template(target_change);
    finish_receiver(ledger, group);
    CHECK_NOTHROW(ledger.require_event_complete());
}

TEST_CASE("Rejected template readiness leaves an unfrozen preflight refundable", "[FlushReceiver][Execution][TreeReceiverV1B]")
{
    ExecutionLedger ledger;
    const auto group = execution_group();
    const auto wall = wall_requirement();
    REQUIRE(ledger.claim(group, target_change, {wall}));
    CHECK_THROWS_AS(ledger.begin_template(target_change), std::logic_error);
    REQUIRE(ledger.can_refund(group));
    CHECK_NOTHROW(ledger.release(group));
    CHECK(ledger.state(group) == nullptr);
    // No writer/template boundary was crossed. A zero-source fallback may
    // therefore finish externally; no wall receipt or receiver is fabricated.
    CHECK_NOTHROW(ledger.begin_template(target_change));
    ledger.complete_template(target_change);
    CHECK_NOTHROW(ledger.require_event_complete());
}

TEST_CASE("Every tree predecessor is required even when one normal wall completed", "[FlushReceiver][Execution][TreeReceiverV1B]")
{
    ExecutionLedger ledger;
    const auto group = execution_group();
    const auto first = wall_requirement(0, 0);
    const auto second = wall_requirement(0, 1);
    REQUIRE(ledger.claim(group, target_change, {first, second}));
    ledger.complete_predecessor(first.key, 0, first.geometry_fingerprint, 0.25);
    CHECK_FALSE(ledger.predecessors_completed(group));
    CHECK_THROWS_AS(ledger.begin_template(target_change), std::logic_error);
    ledger.complete_predecessor(second.key, 0, second.geometry_fingerprint, 0.25);
    CHECK_NOTHROW(ledger.begin_template(target_change));
    ledger.complete_template(target_change);
    finish_receiver(ledger, group);
    CHECK_NOTHROW(ledger.begin_event());
    CHECK_FALSE(ledger.predecessor_completed(first.key));
}

TEST_CASE("Tree predecessor receipts are private to their instance and generation", "[FlushReceiver][Execution][TreeReceiverV1B]")
{
    ExecutionLedger ledger;
    const auto first = execution_group(0);
    const auto second = execution_group(1);
    const auto first_wall = wall_requirement(0);
    const auto second_wall = wall_requirement(1);
    REQUIRE(ledger.claim(first, target_change, {first_wall}));
    REQUIRE(ledger.claim(second, target_change, {second_wall}));
    ledger.complete_predecessor(first_wall.key, 0, first_wall.geometry_fingerprint, 0.5);
    CHECK(ledger.predecessors_completed(first));
    CHECK_FALSE(ledger.predecessors_completed(second));
    CHECK_THROWS_AS(ledger.begin_template(target_change), std::logic_error);
    const auto stale_wall = wall_requirement(1, 0, 6);
    CHECK_THROWS_AS(ledger.complete_predecessor(stale_wall.key, 0, stale_wall.geometry_fingerprint, 0.5), std::logic_error);
    CHECK_FALSE(ledger.predecessors_completed(second));
    ledger.complete_predecessor(second_wall.key, 0, second_wall.geometry_fingerprint, 0.5);
    ledger.begin_template(target_change);
    ledger.complete_template(target_change);
    finish_receiver(ledger, first);
    finish_receiver(ledger, second);
    CHECK_NOTHROW(ledger.require_event_complete());
}

TEST_CASE("One normal tree wall can satisfy several interiors without printing twice", "[FlushReceiver][Execution][TreeReceiverV1B]")
{
    ExecutionLedger ledger;
    const auto first = execution_group(0, 2);
    const auto second = execution_group(0, 3);
    const auto wall = wall_requirement();
    REQUIRE(ledger.claim(first, target_change, {wall}));
    REQUIRE(ledger.claim(second, target_change, {wall}));
    ledger.complete_predecessor(wall.key, 0, wall.geometry_fingerprint, 0.5);
    CHECK(ledger.predecessors_completed(first));
    CHECK(ledger.predecessors_completed(second));
    CHECK_THROWS_AS(ledger.complete_predecessor(wall.key, 0, wall.geometry_fingerprint, 0.5), std::logic_error);
    ledger.begin_template(target_change);
    ledger.complete_template(target_change);
    finish_receiver(ledger, first);
    finish_receiver(ledger, second);
    CHECK_NOTHROW(ledger.require_event_complete());
}

TEST_CASE("Normal tree wall receipts require the original tool geometry and motion", "[FlushReceiver][Execution][TreeReceiverV1B]")
{
    ExecutionLedger ledger;
    const auto group = execution_group();
    const auto wall = wall_requirement();
    REQUIRE(ledger.claim(group, target_change, {wall}));
    CHECK_THROWS_AS(ledger.complete_predecessor(wall.key, 1, wall.geometry_fingerprint, 0.5), std::logic_error);
    CHECK_THROWS_AS(ledger.complete_predecessor(wall.key, 0, wall.geometry_fingerprint + 1, 0.5), std::logic_error);
    CHECK_THROWS_AS(ledger.complete_predecessor(wall.key, 0, wall.geometry_fingerprint, 0.), std::logic_error);
    CHECK_THROWS_AS(ledger.complete_predecessor(wall.key, 0, wall.geometry_fingerprint, -0.5), std::logic_error);
    CHECK_THROWS_AS(ledger.complete_predecessor(wall.key, 0, wall.geometry_fingerprint,
        std::numeric_limits<double>::quiet_NaN()), std::logic_error);
    CHECK_THROWS_AS(ledger.complete_predecessor(wall.key, 0, wall.geometry_fingerprint,
        std::numeric_limits<double>::infinity()), std::logic_error);
    CHECK_FALSE(ledger.predecessor_completed(wall.key));
    CHECK_THROWS_AS(ledger.begin_template(target_change), std::logic_error);
    ledger.complete_predecessor(wall.key, 0, wall.geometry_fingerprint, 0.5);
    CHECK_NOTHROW(ledger.begin_template(target_change));
}

TEST_CASE("Tree predecessor claims reject ambiguous foreign and conflicting walls", "[FlushReceiver][Execution][TreeReceiverV1B]")
{
    const auto group = execution_group();
    const auto wall = wall_requirement();
    SECTION("Foreign copy") {
        ExecutionLedger ledger;
        CHECK_THROWS_AS(ledger.claim(group, target_change, {wall_requirement(1)}), std::logic_error);
    }
    SECTION("Self dependency") {
        ExecutionLedger ledger;
        CHECK_THROWS_AS(ledger.claim(group, target_change, {wall_requirement(0, 2)}), std::logic_error);
    }
    SECTION("Duplicate dependency") {
        ExecutionLedger ledger;
        CHECK_THROWS_AS(ledger.claim(group, target_change, {wall, wall}), std::logic_error);
    }
    SECTION("Unfinalized generation") {
        ExecutionLedger ledger;
        CHECK_THROWS_AS(ledger.claim(group, target_change, {wall_requirement(0, 0, 0)}), std::logic_error);
    }
    SECTION("Shared tool mismatch") {
        ExecutionLedger ledger;
        REQUIRE(ledger.claim(group, target_change, {wall}));
        auto other = wall;
        other.original_extruder = 1;
        CHECK_THROWS_AS(ledger.claim(execution_group(0, 3), target_change, {other}), std::logic_error);
    }
    SECTION("Shared geometry mismatch") {
        ExecutionLedger ledger;
        REQUIRE(ledger.claim(group, target_change, {wall}));
        auto other = wall;
        ++other.geometry_fingerprint;
        CHECK_THROWS_AS(ledger.claim(execution_group(0, 3), target_change, {other}), std::logic_error);
    }
}


namespace {
ProtectionExecutionRequirement contact_requirement(std::size_t copy = 0, std::size_t root = 1,
                                                     std::uint64_t generation = 7)
{
    // Tool 1 is the earliest normal bound. A mixed boundary may also have a
    // later native pass; runtime observation must not rewrite either pass.
    return {{3, copy, 4, root, generation}, 7654321, 1};
}
}

TEST_CASE("Tree wall completion and unstarted protection windows are orthogonal", "[FlushReceiver][Execution][TreeProtectionWindow]")
{
    ExecutionLedger ledger;
    const auto group = execution_group();
    const auto wall = wall_requirement();
    const auto contact = contact_requirement();
    REQUIRE(ledger.claim(group, target_change, {wall}, {contact}));
    CHECK(ledger.protection_window_open(group));
    CHECK_FALSE(ledger.predecessors_completed(group));
    ledger.note_withheld(group);
    CHECK_THROWS_AS(ledger.begin_template(target_change), std::logic_error);
    ledger.complete_predecessor(wall.key, 0, wall.geometry_fingerprint, 0.5);
    CHECK(ledger.predecessors_completed(group));
    CHECK(ledger.protection_window_open(group));
    ledger.begin_template(target_change);
    ledger.complete_template(target_change);
    finish_receiver(ledger, group);
    // Normal protected output still runs AFTER receiving, at its native slot.
    // Its start closes the window but never erases the receiver's completed fact.
    ledger.begin_protection(contact.key, contact.geometry_fingerprint);
    CHECK_FALSE(ledger.protection_window_open(group));
    CHECK_THROWS_AS(ledger.require_event_complete(), std::logic_error);
    ledger.complete_protection(contact.key, contact.geometry_fingerprint);
    CHECK(ledger.completed(group));
    CHECK_NOTHROW(ledger.require_event_complete());
}

TEST_CASE("Started or completed protection forbids a later discounted template", "[FlushReceiver][Execution][TreeProtectionWindow]")
{
    const bool finish_protection = GENERATE(false, true);
    ExecutionLedger ledger;
    const auto group = execution_group();
    const auto contact = contact_requirement();
    REQUIRE(ledger.claim(group, target_change, {}, {contact}));
    ledger.note_withheld(group);
    ledger.begin_protection(contact.key, contact.geometry_fingerprint);
    if (finish_protection)
        ledger.complete_protection(contact.key, contact.geometry_fingerprint);
    CHECK_FALSE(ledger.protection_window_open(group));
    CHECK_THROWS_AS(ledger.begin_template(target_change), std::logic_error);
    CHECK_FALSE(ledger.can_refund(group));
    CHECK_THROWS_AS(ledger.release(group), std::logic_error);
    CHECK_THROWS_AS(ledger.begin_event(), std::logic_error);
}

TEST_CASE("Protection start also guards the gap between template and receiver output", "[FlushReceiver][Execution][TreeProtectionWindow]")
{
    ExecutionLedger ledger;
    const auto group = execution_group();
    const auto contact = contact_requirement();
    REQUIRE(ledger.claim(group, target_change, {}, {contact}));
    ledger.begin_template(target_change);
    ledger.complete_template(target_change);
    ledger.begin_protection(contact.key, contact.geometry_fingerprint);
    ledger.complete_protection(contact.key, contact.geometry_fingerprint);
    CHECK_THROWS_AS(ledger.begin_receiver(group), std::logic_error);
    CHECK_FALSE(ledger.can_refund(group));
    CHECK_THROWS_AS(ledger.require_event_complete(), std::logic_error);
}

TEST_CASE("Related protection state is instance and generation specific", "[FlushReceiver][Execution][TreeProtectionWindow]")
{
    ExecutionLedger ledger;
    const auto first = execution_group(0);
    const auto second = execution_group(1);
    const auto first_contact = contact_requirement(0);
    const auto second_contact = contact_requirement(1);
    const ExecutionTransitionKey later {1, 0, 0};
    REQUIRE(ledger.claim(first, target_change, {}, {first_contact}));
    REQUIRE(ledger.claim(second, later, {}, {second_contact}));
    ledger.begin_protection(first_contact.key, first_contact.geometry_fingerprint);
    ledger.complete_protection(first_contact.key, first_contact.geometry_fingerprint);
    CHECK_FALSE(ledger.protection_window_open(first));
    CHECK(ledger.protection_window_open(second));
    const auto stale = contact_requirement(1, 1, 6);
    CHECK_THROWS_AS(ledger.begin_protection(stale.key, stale.geometry_fingerprint), std::logic_error);
    CHECK(ledger.protection_window_open(second));
    CHECK_NOTHROW(ledger.begin_template(later));
    ledger.complete_template(later);
    finish_receiver(ledger, second);
    CHECK_THROWS_AS(ledger.begin_template(target_change), std::logic_error);
}

TEST_CASE("One shared protection root closes all related interiors and preserves native passes", "[FlushReceiver][Execution][TreeProtectionWindow]")
{
    ExecutionLedger ledger;
    const auto first = execution_group(0, 2);
    const auto second = execution_group(0, 3);
    const auto contact = contact_requirement();
    REQUIRE(ledger.claim(first, target_change, {}, {contact}));
    REQUIRE(ledger.claim(second, target_change, {}, {contact}));
    ledger.begin_protection(contact.key, contact.geometry_fingerprint);
    CHECK_FALSE(ledger.protection_window_open(first));
    CHECK_FALSE(ledger.protection_window_open(second));
    CHECK_THROWS_AS(ledger.begin_protection(contact.key, contact.geometry_fingerprint), std::logic_error);
    ledger.complete_protection(contact.key, contact.geometry_fingerprint);
    // A second ordinary pass is preserved, not consumed as receiver geometry.
    CHECK_NOTHROW(ledger.begin_protection(contact.key, contact.geometry_fingerprint));
    CHECK_NOTHROW(ledger.complete_protection(contact.key, contact.geometry_fingerprint));
    CHECK_FALSE(ledger.protection_window_open(first));
    CHECK_THROWS_AS(ledger.claim(execution_group(0, 4), target_change, {}, {contact}), std::logic_error);
}

TEST_CASE("Protection recipes reject incomplete or foreign identities without widening a window", "[FlushReceiver][Execution][TreeProtectionWindow]")
{
    const auto group = execution_group();
    const auto contact = contact_requirement();
    SECTION("Foreign instance") {
        ExecutionLedger ledger;
        CHECK_THROWS_AS(ledger.claim(group, target_change, {}, {contact_requirement(1)}), std::logic_error);
    }
    SECTION("Repeated root") {
        ExecutionLedger ledger;
        CHECK_THROWS_AS(ledger.claim(group, target_change, {}, {contact, contact}), std::logic_error);
    }
    SECTION("Self protection") {
        ExecutionLedger ledger;
        CHECK_THROWS_AS(ledger.claim(group, target_change, {}, {contact_requirement(0, 2)}), std::logic_error);
    }
    SECTION("Unfinalized generation") {
        ExecutionLedger ledger;
        CHECK_THROWS_AS(ledger.claim(group, target_change, {}, {contact_requirement(0, 1, 0)}), std::logic_error);
    }
    SECTION("Shared earliest bound mismatch") {
        ExecutionLedger ledger;
        REQUIRE(ledger.claim(group, target_change, {}, {contact}));
        auto changed = contact;
        changed.original_extruder = 0;
        CHECK_THROWS_AS(ledger.claim(execution_group(0, 3), target_change, {}, {changed}), std::logic_error);
    }
    SECTION("Actual geometry mismatch") {
        ExecutionLedger ledger;
        REQUIRE(ledger.claim(group, target_change, {}, {contact}));
        CHECK_THROWS_AS(ledger.begin_protection(contact.key, contact.geometry_fingerprint + 1), std::logic_error);
        CHECK(ledger.protection_window_open(group));
        CHECK_THROWS_AS(ledger.complete_protection(contact.key, contact.geometry_fingerprint), std::logic_error);
    }
}

TEST_CASE("Completed protection observations do not survive a canonical event or export", "[FlushReceiver][Execution][TreeProtectionWindow]")
{
    ExecutionLedger ledger;
    const auto group = execution_group();
    const auto contact = contact_requirement();
    REQUIRE(ledger.claim(group, target_change, {}, {contact}));
    ledger.begin_template(target_change);
    ledger.complete_template(target_change);
    finish_receiver(ledger, group);
    ledger.begin_protection(contact.key, contact.geometry_fingerprint);
    ledger.complete_protection(contact.key, contact.geometry_fingerprint);
    CHECK_NOTHROW(ledger.begin_event());
    REQUIRE(ledger.claim(group, target_change, {}, {contact}));
    CHECK(ledger.protection_window_open(group));
    ledger.reset_export();
    REQUIRE(ledger.claim(group, target_change, {}, {contact}));
    CHECK(ledger.protection_window_open(group));
}

TEST_CASE("Automatic no-tower routes require complete conservative credit", "[FlushReceiver][Execution][AutomaticRoute]")
{
    CHECK(select_toolchange_route(100., 0., 100., 2) == ToolchangeRoute::InternalFullCoverage);
    CHECK(select_toolchange_route(100., 15., 85., 2) == ToolchangeRoute::FullTemplateExternal);
    CHECK(select_toolchange_route(100., 1e-10, 100. - 1e-10, 2) == ToolchangeRoute::FullTemplateExternal);
    CHECK(select_toolchange_route(100., 0., 100., 0) == ToolchangeRoute::FullTemplateExternal);
    CHECK(select_toolchange_route(0., 0., 0., 0) == ToolchangeRoute::FullTemplateExternal);
    CHECK_THROWS_AS(select_toolchange_route(100., -1., 100., 2), std::logic_error);
    CHECK_THROWS_AS(select_toolchange_route(100., 0., 101., 2), std::logic_error);
    CHECK_THROWS_AS(select_toolchange_route(std::numeric_limits<double>::quiet_NaN(), 0., 0., 0), std::logic_error);
}

TEST_CASE("Raw template bytes remain frozen without an experimental protocol", "[FlushReceiver][Execution][AutomaticRoute]")
{
    const std::string text = "G1 X277 Y130 F1800\r\nT1\r\n; FLUSH_START\r\nG1 E10\r\n; FLUSH_END\r\n";
    const auto recipe = FrozenToolchangeRecipe::prepare(text);
    REQUIRE(recipe.stamp() != 0);
    CHECK(recipe.matches(text));
    CHECK_FALSE(recipe.matches(text + "; changed\n"));
    CHECK(recipe.stamp() != FrozenToolchangeRecipe::prepare(text + "; changed\n").stamp());
    ExecutionLedger ledger;
    ledger.freeze_recipe(recipe.stamp());
    REQUIRE(ledger.claim(execution_group(), target_change));
    ledger.freeze_route(target_change, ToolchangeRoute::InternalFullCoverage);
    ledger.note_withheld(execution_group());
    CHECK_THROWS_AS(ledger.verify_recipe(recipe.stamp() + 1), std::logic_error);
    CHECK_FALSE(ledger.can_refund(execution_group()));
    CHECK_THROWS_AS(ledger.release(execution_group()), std::logic_error);
    ledger.begin_template(target_change);
    ledger.complete_template(target_change);
    finish_receiver(ledger, execution_group());
    ledger.begin_event();
    CHECK_THROWS_AS(ledger.verify_recipe(recipe.stamp()), std::logic_error);
    CHECK_NOTHROW(ledger.freeze_recipe(recipe.stamp()));
}

TEST_CASE("Execution route freezes before withholding template and receiver boundaries", "[FlushReceiver][Execution][AutomaticRoute]")
{
    const int boundary = GENERATE(0, 1, 2);
    ExecutionLedger ledger;
    const auto group = execution_group();
    ledger.freeze_recipe(13);
    REQUIRE(ledger.claim(group, target_change));
    CHECK_THROWS_AS(ledger.note_withheld(group), std::logic_error);
    CHECK_THROWS_AS(ledger.begin_template(target_change), std::logic_error);
    ledger.freeze_route(target_change, ToolchangeRoute::InternalFullCoverage);
    CHECK_THROWS_AS(ledger.claim(execution_group(1), target_change), std::logic_error);
    CHECK(ledger.route(target_change) == ToolchangeRoute::InternalFullCoverage);
    if (boundary == 0) ledger.note_withheld(group);
    if (boundary >= 1) ledger.begin_template(target_change);
    if (boundary == 2) {
        ledger.complete_template(target_change);
        ledger.begin_receiver(group);
    }
    CHECK_THROWS_AS(ledger.freeze_route(target_change, ToolchangeRoute::FullTemplateExternal), std::logic_error);
    CHECK_THROWS_AS(ledger.freeze_route({1, 0, 0}, ToolchangeRoute::FullTemplateExternal), std::logic_error);
    CHECK_THROWS_AS(ledger.freeze_recipe(14), std::logic_error);
}

TEST_CASE("Refund precedes route freezing and an unplanned pair is always external", "[FlushReceiver][Execution][AutomaticRoute]")
{
    ExecutionLedger ledger;
    ledger.freeze_recipe(13);
    const auto group = execution_group();
    REQUIRE(ledger.claim(group, target_change));
    REQUIRE(ledger.can_refund(group));
    ledger.release(group);
    ledger.freeze_route(target_change, ToolchangeRoute::FullTemplateExternal);
    ledger.begin_template(target_change);
    ledger.complete_template(target_change);
    const ExecutionTransitionKey unplanned {1, 0, 1};
    CHECK(ledger.route(unplanned) == ToolchangeRoute::FullTemplateExternal);
    ledger.begin_template(unplanned);
    CHECK(ledger.route(unplanned) == ToolchangeRoute::FullTemplateExternal);
    ledger.complete_template(unplanned);
    CHECK_NOTHROW(ledger.require_event_complete());
}
