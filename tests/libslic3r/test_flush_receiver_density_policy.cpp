#include <catch2/catch.hpp>

#include "libslic3r/FDM/FlushReceiver/Plan.hpp"
#include "libslic3r/libslic3r.h"

#include <cmath>
#include <limits>
#include <map>
#include <set>

using namespace Slic3r::FlushReceiver;

TEST_CASE("A satisfied native density baseline never requests regeneration",
          "[FlushReceiver][DensityPolicy]")
{
    unsigned calls = 0;
    const auto result = choose_local_receiver_density(true, [&](float) { ++calls; return false; });
    CHECK(result.feasible);
    CHECK_FALSE(result.override_required);
    CHECK(result.requested_density == 0.f);
    CHECK(calls == 0);
}

TEST_CASE("Independent layer density choices do not inherit a global maximum",
          "[FlushReceiver][DensityPolicy]")
{
    const auto low = choose_local_receiver_density(false, [](float density) { return density >= 12.f; });
    const auto high = choose_local_receiver_density(false, [](float density) { return density >= 70.f; });
    REQUIRE(low.feasible);
    REQUIRE(high.feasible);
    CHECK(low.override_required);
    CHECK(high.override_required);
    CHECK(low.requested_density >= 12.f);
    CHECK(low.requested_density < 12.001f);
    CHECK(high.requested_density >= 70.f);
    CHECK(high.requested_density < 70.001f);
    CHECK(low.requested_density < high.requested_density);
}

TEST_CASE("Bounded samples find a lower nonmonotone feasible density band",
          "[FlushReceiver][DensityPolicy][Nonmonotone]")
{
    const auto result = choose_local_receiver_density(false, [](float density) {
        return (density >= 20.f && density <= 30.f) || density >= 80.f;
    });
    REQUIRE(result.feasible);
    CHECK(result.requested_density >= 20.f);
    CHECK(result.requested_density < 20.001f);
    CHECK_FALSE(result.maximum_fallback);
}

TEST_CASE("An invalidated local point falls back only to a rechecked maximum",
          "[FlushReceiver][DensityPolicy][Fallback]")
{
    std::map<float, unsigned> calls;
    const auto result = choose_local_receiver_density(false, [&](float density) {
        const unsigned count = ++calls[density];
        return density >= 30.f && (density != 30.f || count == 1);
    });
    REQUIRE(result.feasible);
    CHECK(result.override_required);
    CHECK(result.maximum_fallback);
    CHECK(result.requested_density == 90.f);
    CHECK(calls[90.f] >= 2);
}

TEST_CASE("A lost maximum-density proof cannot publish an optimistic override",
          "[FlushReceiver][DensityPolicy][Fallback]")
{
    std::map<float, unsigned> calls;
    const auto result = choose_local_receiver_density(false, [&](float density) {
        const unsigned count = ++calls[density];
        if (density == 90.f)
            return count == 1;
        return density >= 30.f && (density != 30.f || count == 1);
    });
    CHECK_FALSE(result.feasible);
    CHECK_FALSE(result.override_required);
    CHECK(result.maximum_fallback);
}

TEST_CASE("Joint floor trial zero is distinct from an untouched native baseline",
          "[FlushReceiver][DensityPolicy]")
{
    const auto result = choose_local_receiver_density(false, [](float) { return true; });
    REQUIRE(result.feasible);
    CHECK(result.override_required);
    CHECK(result.requested_density == 0.f);
    // Caller must still publish explicit per-region max(UI sparse, UI skeleton).
    CHECK_FALSE(result.maximum_fallback);
}

TEST_CASE("Impossible or malformed density bounds retain native paths with bounded work",
          "[FlushReceiver][DensityPolicy][Bounded]")
{
    unsigned calls = 0;
    CHECK_FALSE(choose_local_receiver_density(false, [&](float) { ++calls; return false; }).override_required);
    CHECK(calls == 1);
    calls = 0;
    const auto valid = choose_local_receiver_density(false, [&](float density) { ++calls; return density >= 89.99f; });
    CHECK(valid.feasible);
    CHECK(calls <= 34);
    CHECK_FALSE(choose_local_receiver_density(false, [](float) { return true; },
        std::numeric_limits<float>::quiet_NaN()).feasible);
    CHECK_FALSE(choose_local_receiver_density(false, [](float) { return true; }, 0.f).feasible);
}

TEST_CASE("Density audit identity preserves canonical Z direction and repeated occurrence",
          "[FlushReceiver][DensityPolicy][EventIdentity]")
{
    const auto first = make_density_event_key(0.123456, 0, 1, 0);
    CHECK(first.print_z == std::int64_t(0.123456 / ::SCALING_FACTOR));
    const auto same_z = make_density_event_key(0.123459, 0, 1, 0);
    CHECK(first == same_z);
    const std::set<DensityEventKey> keys{first, make_density_event_key(0.123461, 0, 1, 0),
        make_density_event_key(0.123456, 1, 0, 0), make_density_event_key(0.123456, 0, 1, 1)};
    CHECK(keys.size() == 4);
    CHECK_THROWS_AS(make_density_event_key(std::numeric_limits<double>::quiet_NaN(), 0, 1, 0), std::invalid_argument);
    CHECK_THROWS_AS(make_density_event_key(std::numeric_limits<double>::infinity(), 0, 1, 0), std::invalid_argument);
    CHECK_THROWS_AS(make_density_event_key(std::numeric_limits<double>::max(), 0, 1, 0), std::invalid_argument);
}
