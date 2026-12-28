#include <catch2/catch.hpp>

#include "libslic3r/FDM/FlushReceiver/Plan.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <random>
#include <set>

using namespace Slic3r::FlushReceiver;

TEST_CASE("Model allocation groups host capacity before choosing regional quotas",
          "[FlushReceiver][Selection][ModelRegion]")
{
    const auto result = allocate_model_receiver_regions({{20., 0, 0}, {8., 1, 1}, {5., 2, 1}}, 10.);
    REQUIRE(result.size() == 2);
    CHECK(result[0].stable_index == 1);
    CHECK(result[0].volume_mm3 == 8.);
    CHECK(result[1].stable_index == 2);
    CHECK(result[1].volume_mm3 == 2.);
    const auto exact = allocate_model_receiver_regions({{12., 0, 0}, {9., 1, 1}}, 9.);
    REQUIRE(exact.size() == 1);
    CHECK(exact.front().stable_index == 1);
    CHECK(exact.front().volume_mm3 == 9.);
}

TEST_CASE("Model allocation takes a regional prefix instead of finding a whole-group cover",
          "[FlushReceiver][Selection][ModelRegion]")
{
    const auto result = allocate_model_receiver_regions({{6., 0, 0}, {30., 1, 0}, {4., 2, 0}}, 10.);
    REQUIRE(result.size() == 1);
    CHECK(result.front().stable_index == 1);
    CHECK(result.front().volume_mm3 == 10.);
    const auto next = allocate_model_receiver_regions({{6., 0, 0}, {20., 1, 0}, {4., 2, 0}}, 8.);
    REQUIRE(next.size() == 1);
    CHECK(next.front().stable_index == 1);
    CHECK(next.front().volume_mm3 == 8.);
}

TEST_CASE("Model quotas spill across hosts only when no host can cover the demand",
          "[FlushReceiver][Selection][ModelRegion]")
{
    const auto result = allocate_model_receiver_regions({{7., 0, 0}, {8., 1, 1}}, 12.);
    REQUIRE(result.size() == 2);
    CHECK(result[0].stable_index == 1);
    CHECK(result[0].volume_mm3 == 8.);
    CHECK(result[1].stable_index == 0);
    CHECK(result[1].volume_mm3 == 4.);
    const auto insufficient = allocate_model_receiver_regions({{7., 0, 0}, {8., 1, 1}}, 20.);
    REQUIRE(insufficient.size() == 2);
    CHECK(insufficient[0].volume_mm3 + insufficient[1].volume_mm3 == 15.);
}

TEST_CASE("Model quotas have stable ties and cannot create capacity from invalid records",
          "[FlushReceiver][Selection][ModelRegion]")
{
    std::vector<ModelRegionCandidate> candidates{{5., 9, 1}, {5., 3, 0}, {5., 2, 0}};
    const auto selected = allocate_model_receiver_regions(candidates, 6.);
    REQUIRE(selected.size() == 2);
    CHECK(selected[0].stable_index == 2);
    CHECK(selected[1].stable_index == 3);
    std::reverse(candidates.begin(), candidates.end());
    const auto reversed = allocate_model_receiver_regions(candidates, 6.);
    REQUIRE(reversed.size() == selected.size());
    for (std::size_t i = 0; i < selected.size(); ++i) {
        CHECK(reversed[i].stable_index == selected[i].stable_index);
        CHECK(reversed[i].volume_mm3 == selected[i].volume_mm3);
    }
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    const auto valid = allocate_model_receiver_regions({{nan, 0, 0}, {inf, 1, 0}, {-1., 2, 0},
                                                       {0., 3, 0}, {4., 4, 0}, {4., 4, 0}}, 10.);
    REQUIRE(valid.size() == 1);
    CHECK(valid.front().volume_mm3 == 4.);
    CHECK(allocate_model_receiver_regions(candidates, nan).empty());
    CHECK(allocate_model_receiver_regions(candidates, inf).empty());
    CHECK(allocate_model_receiver_regions(candidates, 0.).empty());
}

TEST_CASE("Whole-group selection preserves the later event instead of wasting a group tail",
          "[FlushReceiver][Selection]")
{
    const std::vector<WholeGroupCandidate> groups{{40., 0}, {80., 1}, {40., 2}};
    const auto first = select_receiver_groups(groups, 80.);
    REQUIRE((first.indices == std::vector<std::size_t>{1}));
    CHECK(first.fully_covers);
    CHECK(first.selected_volume_mm3 == 80.);
    const auto second = select_receiver_groups({groups[0], groups[2]}, 80.);
    REQUIRE((second.indices == std::vector<std::size_t>{0, 2}));
    CHECK(second.fully_covers);
    CHECK(second.selected_volume_mm3 == 80.);

    LayerPlan ledger;
    auto& event1 = ledger.add_transition(0.4, 0, 1, 95., 15.);
    ReceiverReservation group;
    group.source_entity_index = first.indices.front();
    group.expected_print_mm3 = 80.;
    REQUIRE(ledger.reserve(event1, group));
    CHECK(event1.external_mm3 == 15.);
    auto& event2 = ledger.add_transition(0.4, 1, 0, 95., 15.);
    for (const auto index : second.indices) {
        group.source_entity_index = index;
        group.expected_print_mm3 = 40.;
        REQUIRE(ledger.reserve(event2, group));
    }
    CHECK(event2.external_mm3 == 15.);
    CHECK(event2.internal_credit_mm3 == 80.);
}

TEST_CASE("Whole-group selection minimizes consumed volume before group count",
          "[FlushReceiver][Selection]")
{
    const auto result = select_receiver_groups({{60., 0}, {40., 1}, {40., 2}}, 80.);
    CHECK((result.indices == std::vector<std::size_t>{1, 2}));
    CHECK(result.selected_volume_mm3 == 80.);
    CHECK(result.exact);
    const auto fewer = select_receiver_groups({{60., 0}, {40., 1}, {20., 2}, {30., 3}, {50., 4}}, 100.);
    CHECK(fewer.fully_covers);
    CHECK(fewer.selected_volume_mm3 == 100.);
    CHECK(fewer.indices.size() == 2);
}

TEST_CASE("Whole-group equal-cost choices prefer deadline then window width then stable identity",
          "[FlushReceiver][Selection]")
{
    std::vector<WholeGroupCandidate> groups{{50., 0, 0, 3}, {50., 1, 0, 2}, {50., 9, 2, 2}};
    const auto result = select_receiver_groups(groups, 50.);
    CHECK((result.indices == std::vector<std::size_t>{9}));
    std::reverse(groups.begin(), groups.end());
    CHECK(select_receiver_groups(groups, 50.).indices == result.indices);
    CHECK(select_receiver_groups({{50., 7, 1, 2}, {50., 3, 1, 2}}, 50.).indices ==
          std::vector<std::size_t>{3});
}

TEST_CASE("Whole-group invalid and duplicate records cannot manufacture capacity",
          "[FlushReceiver][Selection]")
{
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    const auto result = select_receiver_groups(
        {{nan, 0}, {inf, 1}, {0., 2}, {-2., 3}, {100., 4, 5, 1}, {20., 5}, {20., 5}}, 30.);
    CHECK((result.indices == std::vector<std::size_t>{5}));
    CHECK(result.selected_volume_mm3 == 20.);
    CHECK_FALSE(result.fully_covers);
    CHECK(select_receiver_groups({{20., 0}}, nan).indices.empty());
    CHECK(select_receiver_groups({{20., 0}}, inf).indices.empty());
    CHECK(select_receiver_groups({{20., 0}}, 0.).indices.empty());
    CHECK(select_receiver_groups({}, 10.).indices.empty());
    const auto huge = select_receiver_groups({{std::numeric_limits<double>::max(), 0},
                                               {std::numeric_limits<double>::max(), 1}}, 1.);
    REQUIRE(huge.indices.size() == 1);
    CHECK(std::isfinite(huge.selected_volume_mm3));
}

TEST_CASE("Small whole-group pools agree with independent exhaustive cover cost",
          "[FlushReceiver][Selection][Exhaustive]")
{
    std::mt19937 random(47021);
    for (std::size_t count = 1; count <= 10; ++count) {
        for (unsigned sample = 0; sample < 12; ++sample) {
            std::vector<WholeGroupCandidate> groups;
            double total = 0.;
            for (std::size_t index = 0; index < count; ++index) {
                const double volume = 1. + double(random() % 40);
                groups.push_back({volume, index});
                total += volume;
            }
            const double demand = 1. + double(random() % unsigned(total + 5.));
            double best_volume = std::numeric_limits<double>::infinity();
            std::size_t best_count = count + 1;
            for (std::uint64_t mask = 1; mask < (std::uint64_t(1) << count); ++mask) {
                double volume = 0.;
                std::size_t used = 0;
                for (std::size_t index = 0; index < count; ++index)
                    if (mask & (std::uint64_t(1) << index)) {
                        volume += groups[index].volume_mm3;
                        ++used;
                    }
                if (volume >= demand && (volume < best_volume || (volume == best_volume && used < best_count))) {
                    best_volume = volume;
                    best_count = used;
                }
            }
            const auto selected = select_receiver_groups(groups, demand);
            INFO("pool=" << count << " sample=" << sample << " demand=" << demand);
            CHECK(selected.exact);
            CHECK(selected.fully_covers == std::isfinite(best_volume));
            CHECK(selected.selected_volume_mm3 == (std::isfinite(best_volume) ? best_volume : total));
            CHECK(selected.indices.size() == (std::isfinite(best_volume) ? best_count : count));
            CHECK(std::set<std::size_t>(selected.indices.begin(), selected.indices.end()).size() == selected.indices.size());
            double witness_volume = 0.;
            for (const auto index : selected.indices) {
                REQUIRE(index < groups.size());
                witness_volume += groups[index].volume_mm3;
            }
            CHECK(witness_volume == selected.selected_volume_mm3);
            CHECK(selected.fully_covers == (witness_volume >= demand));
        }
    }
}

TEST_CASE("Large whole-group pools use bounded deterministic candidates",
          "[FlushReceiver][Selection][Bounded]")
{
    std::vector<WholeGroupCandidate> groups;
    for (std::size_t index = 0; index < 2048; ++index)
        groups.push_back({1. + double(index % 5), index});
    const auto selected = select_receiver_groups(groups, 80.25);
    REQUIRE(selected.fully_covers);
    CHECK_FALSE(selected.exact);
    CHECK(selected.selected_volume_mm3 == 81.);
    std::reverse(groups.begin(), groups.end());
    CHECK(select_receiver_groups(groups, 80.25).indices == selected.indices);
    groups.push_back({80.25, 5000});
    const auto exact_single = select_receiver_groups(groups, 80.25);
    CHECK(exact_single.exact);
    CHECK((exact_single.indices == std::vector<std::size_t>{5000}));
}

TEST_CASE("Last-event groups cannot be stranded by a perfect flexible cover",
          "[FlushReceiver][Selection][Deadline]")
{
    const std::vector<WholeGroupCandidate> groups{{60., 0, 0, 1}, {80., 1, 0, 2}, {40., 2, 0, 2}};
    const auto first = select_receiver_groups_for_event(groups, 80., 1);
    CHECK((first.indices == std::vector<std::size_t>{0, 2}));
    CHECK(first.selected_volume_mm3 == 100.);
    CHECK(first.fully_covers);
    const auto second = select_receiver_groups_for_event({groups[1]}, 80., 2);
    CHECK((second.indices == std::vector<std::size_t>{1}));
    CHECK(second.selected_volume_mm3 == 80.);
    CHECK(second.fully_covers);
}

TEST_CASE("Event selection ignores expired and future groups and charges only credit between pools",
          "[FlushReceiver][Selection][Deadline]")
{
    const auto overfull_urgent = select_receiver_groups_for_event(
        {{100., 0, 0, 1}, {80., 1, 0, 2}, {500., 2, 0, 0}, {500., 3, 2, 3}}, 80., 1);
    CHECK((overfull_urgent.indices == std::vector<std::size_t>{0}));
    CHECK(overfull_urgent.selected_volume_mm3 == 100.);
    CHECK(overfull_urgent.fully_covers);
    const auto duplicated = select_receiver_groups_for_event({{40., 0, 0, 1}, {40., 0, 0, 2}}, 80., 1);
    CHECK((duplicated.indices == std::vector<std::size_t>{0}));
    CHECK(duplicated.selected_volume_mm3 == 40.);
    CHECK_FALSE(duplicated.fully_covers);
}


TEST_CASE("A complete tree program retains a zero-credit structural tail without selling that tail",
          "[FlushReceiver][Selection][TreeFirstLedgerRed]")
{
    // The dependency-free ledger treats entities as borrowed opaque identities.
    // No geometry or G-code validation is claimed at this public ledger seam.
    const auto* native = reinterpret_cast<const Slic3r::ExtrusionEntity*>(std::uintptr_t(1));
    const auto* structural_tail = reinterpret_cast<const Slic3r::ExtrusionEntity*>(std::uintptr_t(2));
    ReceiverReservation program;
    program.support_source = SupportReceiverSource::TreeProgram;
    program.source_generation = 1;
    program.support_program_id = 0;
    program.support_program_fingerprint = 7;
    program.entity = native;
    program.expected_print_mm3 = 70.;
    program.support_members.push_back({0, native, 11, 40., 40., 0., true});
    program.support_members.push_back({1, structural_tail, 12, 30., 0., 0., false});
    LayerPlan ledger;
    auto& first = ledger.add_transition(.4, 0, 1, 100., 0.);
    REQUIRE(ledger.reserve(first, program, 40.));
    CHECK(first.internal_credit_mm3 == 40.);
    CHECK(first.external_mm3 == 60.);
    REQUIRE(first.receivers.size() == 1);
    CHECK(first.receivers.front().expected_print_mm3 == 70.);
    CHECK(first.receivers.front().support_members.at(1).credit_mm3 == 0.);
    auto& later = ledger.add_transition(.4, 1, 0, 30., 0.);
    CHECK_FALSE(ledger.reserve(later, program, 40.));
    CHECK(later.internal_credit_mm3 == 0.);
}

TEST_CASE("Model allocation retains the layer's initial regional capacity order across changes",
          "[FlushReceiver][Selection][ModelRegion]")
{
    // Region 0 started with 30, but earlier changes left only 1. The layer's
    // ranking still drains that prefix before moving into region 1's 20.
    const auto next = allocate_model_receiver_regions({{1., 0, 0, 30.}, {20., 1, 0, 20.}}, 5.);
    REQUIRE(next.size() == 2);
    CHECK(next[0].stable_index == 0);
    CHECK(next[0].volume_mm3 == 1.);
    CHECK(next[1].stable_index == 1);
    CHECK(next[1].volume_mm3 == 4.);
}
