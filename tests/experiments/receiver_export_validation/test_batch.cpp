// Reuse the real source fixture and retain its existing regression cases.
#include "../../libslic3r/test_tree_program_geometry.cpp"
#include "Batch.hpp"

namespace rx = receiver_export_experiment;

namespace {
bool valid_program(NativeContinuityFixture& fixture)
{
    const auto& program = fixture.program(*fixture.receiver);
    return validate_tree_receiver_program(*fixture.object, *fixture.receiver, program.program_id,
        program.source_generation, program.geometry_fingerprint, true);
}

void change_width(SupportLayer& layer)
{
    auto* collection = dynamic_cast<ExtrusionEntityCollection*>(layer.support_fills.entities.front());
    REQUIRE(collection != nullptr);
    auto* loop = dynamic_cast<ExtrusionLoop*>(collection->entities.front());
    REQUIRE(loop != nullptr);
    loop->paths.front().width += .01f;
}
}

TEST_CASE("Experiment reuses a successful native stack only within one layer batch",
          "[ReceiverExportExperiment][Reuse]")
{
    NativeContinuityFixture fixture;
    REQUIRE(capture_native_tree_continuity(*fixture.object, TreeProgramAdmission::NativeResearch));
    fixture.finalize();
    const auto& program = fixture.program(*fixture.receiver);
    const auto valid = [&] {
        return validate_tree_receiver_program(*fixture.object, *fixture.receiver, program.program_id,
            program.source_generation, program.geometry_fingerprint, true);
    };
    rx::counters.reset();
    CHECK(rx::Batch::run([&] {
        for (int i = 0; i < 5; ++i) REQUIRE(valid());
        return 73;
    }) == 73);
    CHECK(rx::counters.requests.load() == 5);
    CHECK(rx::counters.full_passes.load() == (rx::enabled() ? 2 : 5));
    CHECK(rx::counters.hits.load() == (rx::enabled() ? 4 : 0));
    // A new batch must fully validate again, even with unchanged pointers.
    CHECK(rx::Batch::run(valid));
    CHECK(rx::counters.full_passes.load() == (rx::enabled() ? 4 : 6));
    REQUIRE(valid()); // Public calls outside any batch always validate afresh.
    CHECK(rx::counters.full_passes.load() == (rx::enabled() ? 5 : 7));
}

TEST_CASE("Experiment rejects source mutations before publishing a layer result",
          "[ReceiverExportExperiment][Mutation]")
{
    const int mutation = GENERATE(0, 1, 2, 3);
    INFO("mutation: lower width / current width / seam policy / receipt replacement = " << mutation);
    NativeContinuityFixture fixture;
    REQUIRE(capture_native_tree_continuity(*fixture.object, TreeProgramAdmission::NativeResearch));
    fixture.finalize();
    const auto generation = fixture.receiver->tree_receiver_metadata->source_generation;
    bool published = false;
    const auto work = [&] {
        REQUIRE(valid_program(fixture));
        if (mutation == 0) change_width(*fixture.foundation);
        else if (mutation == 1) change_width(*fixture.receiver);
        else if (mutation == 2) {
            for (const auto& region : fixture.object->all_regions())
                const_cast<PrintRegionConfig&>(region.get().config()).seam_gap = ConfigOptionFloatOrPercent(15., true);
        } else fixture.receiver->tree_receiver_metadata->native_continuity.reset();
        CHECK(fixture.receiver->tree_receiver_metadata->source_generation == generation);
        // Current-layer geometry and policy are still checked on every call.
        if (mutation != 0) CHECK_FALSE(valid_program(fixture));
        return true;
    };
    if (rx::enabled()) {
        CHECK_THROWS_AS(published = rx::Batch::run(work), std::logic_error);
        CHECK_FALSE(published);
    } else {
        CHECK(rx::Batch::run(work)); // Baseline has no new closing boundary.
    }
    // A failed batch may not leak its successful pre-mutation observation.
    CHECK_FALSE(valid_program(fixture));
    CHECK_FALSE(rx::Batch::run([&] { return valid_program(fixture); }));
}

TEST_CASE("Experiment keys success by source owner and receipt and never caches failure",
          "[ReceiverExportExperiment][Identity]")
{
    int owner_a = 0, owner_b = 0, receipt_a = 0, receipt_b = 0;
    int passes = 0, closed = 0;
    auto check = [&](const void* owner, const void* receipt, bool success) {
        return rx::checked_stack(owner, receipt, [&] { ++passes; return success; },
            [&] { ++closed; return true; });
    };
    CHECK(rx::Batch::run([&] {
        REQUIRE(check(&owner_a, &receipt_a, true));
        REQUIRE(check(&owner_a, &receipt_a, true));
        CHECK_FALSE(check(&owner_b, &receipt_a, false));
        CHECK_FALSE(check(&owner_b, &receipt_a, false));
        CHECK_FALSE(check(&owner_a, &receipt_b, false));
        REQUIRE(check(&owner_a, &receipt_b, true));
        return true;
    }));
    CHECK(passes == (rx::enabled() ? 5 : 6));
    CHECK(closed == (rx::enabled() ? 2 : 0));
}

TEST_CASE("Experiment nested batches and exceptions cannot leak reusable validation",
          "[ReceiverExportExperiment][Lifetime]")
{
    int owner = 0, receipt = 0, passes = 0, closed = 0;
    auto check = [&] {
        return rx::checked_stack(&owner, &receipt, [&] { ++passes; return true; },
            [&] { ++closed; return true; });
    };
    CHECK_THROWS_AS(rx::Batch::run([&]() -> bool {
        REQUIRE(check());
        CHECK_THROWS_AS(rx::Batch::run([&]() -> bool {
            REQUIRE(check());
            throw std::runtime_error("inner export cancelled");
        }), std::runtime_error);
        REQUIRE(check()); // Restores the outer batch, not the discarded inner batch.
        CHECK(rx::Batch::run(check));
        throw std::runtime_error("outer export cancelled");
    }), std::runtime_error);
    CHECK(passes == (rx::enabled() ? 3 : 4));
    CHECK(closed == (rx::enabled() ? 1 : 0));
    REQUIRE(check()); // An ordinary independent call remains fresh.
    CHECK(passes == (rx::enabled() ? 4 : 5));
    CHECK(rx::Batch::run(check));
    CHECK(passes == (rx::enabled() ? 5 : 6));
    CHECK(closed == (rx::enabled() ? 2 : 0));
}

TEST_CASE("Experiment keeps independent source objects valid without sharing their identities",
          "[ReceiverExportExperiment][Sources]")
{
    NativeContinuityFixture first, second;
    for (auto* fixture : {&first, &second}) {
        REQUIRE(capture_native_tree_continuity(*fixture->object, TreeProgramAdmission::NativeResearch));
        fixture->finalize();
    }
    CHECK(rx::Batch::run([&] {
        REQUIRE(valid_program(first));
        REQUIRE(valid_program(second));
        CHECK_FALSE(validate_tree_receiver_program(*second.object, *first.receiver, 1,
            first.program(*first.receiver).source_generation, first.program(*first.receiver).geometry_fingerprint, true));
        REQUIRE(valid_program(first));
        REQUIRE(valid_program(second));
        return true;
    }));
}
