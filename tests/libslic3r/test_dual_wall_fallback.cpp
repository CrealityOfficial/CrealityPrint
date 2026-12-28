#include <catch2/catch.hpp>

#include "libslic3r/Format/DualWallFilamentFallback.hpp"
#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/TriangleSelector.hpp"

#include <cmath>
#include <numeric>
#include <stdexcept>

using namespace Slic3r;

namespace {

MixedFilament fallback_row(unsigned int a, unsigned int b, uint64_t stable_id)
{
    MixedFilament row;
    row.component_a = a;
    row.component_b = b;
    row.stable_id = stable_id;
    row.custom = true;
    return row;
}

ModelVolume* fallback_paint_volume(Model& model)
{
    indexed_triangle_set mesh;
    mesh.vertices = {Vec3f(0, 0, 0), Vec3f(10, 0, 0), Vec3f(0, 10, 0)};
    mesh.indices.emplace_back(0, 1, 2);
    return model.add_object()->add_volume(TriangleMesh(mesh));
}

} // namespace

TEST_CASE("legacy double wall fallback maps owner and helper without shifting ordinary recipes",
          "[MixedFilament][DualWallFallback]")
{
    MixedFilamentManager manager;
    auto& rows = manager.mixed_filaments();
    rows = {fallback_row(1, 1, 101), fallback_row(1, 2, 102), fallback_row(1, 2, 103)};
    rows[0].mix_b_percent = 0;
    rows[0].inner_wall_filaments = {4};
    rows[1].internal = true;
    rows[1].inner_wall_owner_stable_id = 101;
    rows[2].mix_b_percent = 35;
    const auto original_rows = rows;

    const auto fallback = make_dual_wall_filament_fallback(manager, 2);
    CHECK(fallback.needed);
    CHECK(fallback.id_remap == std::vector<unsigned int>{1, 2, 1, 1, 3});
    CHECK(fallback.definitions == "1,2,1,1,35,0,g,w,m2,d0,o0,u103,c,p0,e0,i0");
    CHECK(rows == original_rows);

    MixedFilamentManager loaded;
    loaded.load_custom_entries(fallback.definitions, {"#FF0000", "#00FF00"});
    REQUIRE(loaded.mixed_filaments().size() == 1);
    CHECK(loaded.mixed_filament_from_id(3, 2)->stable_id == 103);
    CHECK(loaded.mixed_filaments().front().mix_b_percent == 35);
    CHECK(loaded.mixed_filaments().front().inner_wall_filaments.empty());

    MixedFilamentManager only_double_wall = manager;
    only_double_wall.mixed_filaments().pop_back();
    const auto only_fallback = make_dual_wall_filament_fallback(only_double_wall, 2);
    CHECK(only_fallback.definitions.empty());
    CHECK(only_fallback.id_remap == std::vector<unsigned int>{1, 2, 1, 1});
}

TEST_CASE("legacy fallback keeps following slots stable when an inner selection is missing",
          "[MixedFilament][DualWallFallback][InnerWallReferences]")
{
    MixedFilamentManager manager;
    auto& rows = manager.mixed_filaments();
    rows = {fallback_row(1, 1, 10), fallback_row(2, 3, 20)};
    SECTION("a solid outer wall") {}
    SECTION("a legacy mixed outer wall") { rows[0].component_b = 2; }
    rows[0].inner_wall_filaments = {MixedFilament::MissingInnerWallFilament};
    rows[0].enabled = false;
    const auto original = rows;
    REQUIRE(manager.virtual_count() == 2);

    const auto fallback = make_dual_wall_filament_fallback(manager, 3);
    CHECK(fallback.needed);
    CHECK(fallback.id_remap == std::vector<unsigned int>{1, 2, 3, 1, 4});
    CHECK(rows == original);
    MixedFilamentManager legacy;
    legacy.load_custom_entries(fallback.definitions, {"#ffffff", "#00ffff", "#ff0080"});
    REQUIRE(legacy.virtual_count() == 1);
    REQUIRE(legacy.mixed_filament_from_id(4, 3) != nullptr);
    CHECK(legacy.mixed_filament_from_id(4, 3)->stable_id == 20);
    CHECK(legacy.is_available(4, 3));
}

TEST_CASE("legacy fallback is requested for every unsupported row kind",
          "[MixedFilament][DualWallFallback]")
{
    MixedFilamentManager manager;
    manager.mixed_filaments().push_back(fallback_row(1, 2, 1));
    auto& row = manager.mixed_filaments().front();
    SECTION("standalone pure virtual color") { row.component_b = 1; }
    SECTION("standalone hidden helper") { row.internal = true; }
    SECTION("explicit default inner wall") { row.inner_wall_filaments = {0}; }
    SECTION("deleted pure row still cannot be read by the old loader") {
        row.component_b = 1;
        row.enabled = false;
        row.deleted = true;
    }
    CHECK(make_dual_wall_filament_fallback(manager, 2).needed);
}

TEST_CASE("legacy fallback retains a mixed outer wall and handles standalone pure rows",
          "[MixedFilament][DualWallFallback]")
{
    MixedFilamentManager manager;
    auto& rows = manager.mixed_filaments();
    rows = {fallback_row(1, 2, 10), fallback_row(2, 3, 20), fallback_row(3, 3, 30)};
    rows[0].inner_wall_filaments = {5};
    rows[0].mix_b_percent = 25;
    rows[1].internal = true;
    rows[1].inner_wall_owner_stable_id = 10;

    SECTION("helper follows its owner's ordinary mixed outer recipe") {
        const auto fallback = make_dual_wall_filament_fallback(manager, 3);
        CHECK(fallback.needed);
        CHECK(fallback.id_remap == std::vector<unsigned int>{1, 2, 3, 4, 4, 3});
        CHECK(fallback.definitions == "1,2,1,1,25,0,g,w,m2,d0,o0,u10,c,p0,e0,i0");
    }
    SECTION("orphan helper uses an existing physical component") {
        rows[1].inner_wall_owner_stable_id = 0;
        CHECK(make_dual_wall_filament_fallback(manager, 3).id_remap[4] == 2);
    }
    SECTION("an invalid pure source has no fabricated physical replacement") {
        rows[2].component_a = rows[2].component_b = 9;
        CHECK(make_dual_wall_filament_fallback(manager, 3).id_remap[5] == 0);
    }
}

TEST_CASE("legacy fallback preserves tombstones and incomplete virtual slots",
          "[MixedFilament][DualWallFallback]")
{
    MixedFilamentManager manager;
    auto& rows = manager.mixed_filaments();
    rows = {fallback_row(1, 2, 1), fallback_row(1, 2, 2), fallback_row(0, 2, 3),
            fallback_row(1, 1, 4), fallback_row(1, 2, 5), fallback_row(2, 1, 6)};
    rows[0].enabled = false; // Complete disabled rows own no slot.
    rows[1].enabled = false;
    rows[1].deleted = true;
    rows[2].enabled = false; // Incomplete rows still own slot 3.
    rows[3].inner_wall_filaments = {5};
    rows[4].internal = true;
    rows[4].inner_wall_owner_stable_id = 4;

    const auto fallback = make_dual_wall_filament_fallback(manager, 2);
    CHECK(fallback.needed);
    CHECK(fallback.id_remap == std::vector<unsigned int>{1, 2, 3, 1, 1, 4});
    MixedFilamentManager loaded;
    loaded.load_custom_entries(fallback.definitions, {"#FF0000", "#00FF00"});
    REQUIRE(loaded.mixed_filaments().size() == 4);
    CHECK_FALSE(loaded.mixed_filaments()[0].occupies_virtual_slot());
    CHECK(loaded.mixed_filaments()[1].deleted);
    CHECK_FALSE(loaded.mixed_filaments()[1].occupies_virtual_slot());
    CHECK(loaded.mixed_filament_from_id(3, 2)->stable_id == 3);
    CHECK_FALSE(loaded.mixed_filament_from_id(3, 2)->is_available(2));
    CHECK(loaded.mixed_filament_from_id(4, 2)->stable_id == 6);
}

TEST_CASE("auto recipes surrounding double wall rows survive unseeded loading and legacy fallback",
          "[MixedFilament][DualWallFallback]")
{
    const std::vector<std::string> colors = {"#FF0000", "#00FF00", "#0000FF"};
    MixedFilamentManager source;
    auto& rows = source.mixed_filaments();
    rows = {fallback_row(1, 2, 10), fallback_row(1, 1, 20), fallback_row(1, 3, 30),
            fallback_row(2, 3, 40), fallback_row(1, 3, 50)};
    for (size_t index : {size_t(0), size_t(3)}) {
        rows[index].custom = false;
        rows[index].origin_auto = true;
    }
    rows[0].mix_b_percent = 25;
    rows[3].mix_b_percent = 75;
    rows[1].inner_wall_filaments = {6};
    rows[2].internal = true;
    rows[2].inner_wall_owner_stable_id = 20;
    const std::string original = source.serialize_custom_entries();

    MixedFilamentManager loaded;
    loaded.load_custom_entries(original, colors);
    REQUIRE(loaded.mixed_filaments().size() == rows.size());
    CHECK(loaded.serialize_custom_entries() == original);
    for (size_t i = 0; i < rows.size(); ++i) {
        const auto* row = loaded.mixed_filament_from_id(unsigned(colors.size() + i + 1), colors.size());
        REQUIRE(row != nullptr);
        CHECK(row->stable_id == rows[i].stable_id);
        CHECK(row->custom == rows[i].custom);
    }
    CHECK(loaded.resolve_inner_wall_filament(5, colors.size(), 0) == 6);

    const auto fallback = make_dual_wall_filament_fallback(loaded, colors.size());
    CHECK(fallback.id_remap == std::vector<unsigned int>{1, 2, 3, 4, 1, 1, 5, 6});
    MixedFilamentManager legacy;
    legacy.load_custom_entries(fallback.definitions, colors);
    REQUIRE(legacy.mixed_filaments().size() == 3);
    const std::vector<uint64_t> expected_ids = {10, 40, 50};
    for (size_t i = 0; i < expected_ids.size(); ++i) {
        CHECK(legacy.mixed_filaments()[i].stable_id == expected_ids[i]);
        CHECK(legacy.mixed_filaments()[i].custom); // Accepted by the old unseeded loader too.
    }
    CHECK(legacy.mixed_filaments()[0].origin_auto);
    CHECK(legacy.mixed_filaments()[1].origin_auto);
    CHECK(legacy.mixed_filaments()[0].mix_b_percent == 25);
    CHECK(legacy.mixed_filaments()[1].mix_b_percent == 75);

    SECTION("duplicate auto pairs still retain only their first serialized row") {
        MixedFilamentManager duplicate;
        duplicate.load_custom_entries(original + ";1,2,1,0,50,0,g,w,m2,d0,o1,u99", colors);
        REQUIRE(duplicate.mixed_filaments().size() == rows.size());
        CHECK(duplicate.serialize_custom_entries() == original);
    }
    SECTION("an existing seed still supplies the same auto rows without extra combinations") {
        MixedFilamentManager seeded;
        seeded.mixed_filaments() = {rows[0], rows[3]};
        seeded.load_custom_entries(original, colors);
        CHECK(seeded.serialize_custom_entries() == original);
    }
}

TEST_CASE("ordinary mixed projects need no fallback and retain legacy recipe fields",
          "[MixedFilament][DualWallFallback]")
{
    MixedFilamentManager manager;
    auto& rows = manager.mixed_filaments();
    rows = {fallback_row(1, 2, 11), fallback_row(2, 3, 12)};
    rows[0].gradient_component_ids = "123";
    rows[0].gradient_component_weights = "20/30/50";
    rows[0].distribution_mode = MixedFilament::LayerCycle;
    rows[0].gradient_enabled = true;
    rows[0].per_part_gradient = true;
    rows[0].gradient_curve = parse_gradient_curve("0.0000,0.0000;1.0000,1.0000");
    rows[1].manual_pattern = "1212,1122";
    const auto original_rows = rows;

    const auto fallback = make_dual_wall_filament_fallback(manager, 3);
    CHECK_FALSE(fallback.needed);
    CHECK(fallback.id_remap == std::vector<unsigned int>{1, 2, 3, 4, 5});
    CHECK(fallback.definitions.find(",h") == std::string::npos);
    CHECK(fallback.definitions.find(",n") == std::string::npos);
    CHECK(fallback.definitions.find(",k") == std::string::npos);
    // Default curve tangents are NaN, which the general row equality compares
    // with ==. Check those sentinels explicitly and every other field normally.
    REQUIRE(rows.size() == original_rows.size());
    for (size_t i = 0; i < rows.size(); ++i) {
        auto actual = rows[i];
        auto expected = original_rows[i];
        REQUIRE(actual.gradient_curve.points.size() == expected.gradient_curve.points.size());
        for (size_t j = 0; j < actual.gradient_curve.points.size(); ++j) {
            const auto& a = actual.gradient_curve.points[j];
            const auto& b = expected.gradient_curve.points[j];
            CHECK(a.x == b.x);
            CHECK(a.y == b.y);
            CHECK((a.m_in == b.m_in || (std::isnan(a.m_in) && std::isnan(b.m_in))));
            CHECK((a.m_out == b.m_out || (std::isnan(a.m_out) && std::isnan(b.m_out))));
        }
        actual.gradient_curve.points.clear();
        expected.gradient_curve.points.clear();
        CHECK(actual == expected);
    }

    MixedFilamentManager loaded;
    loaded.load_custom_entries(fallback.definitions, {"#FF0000", "#00FF00", "#0000FF"});
    REQUIRE(loaded.mixed_filaments().size() == 2);
    const auto& first = loaded.mixed_filaments().front();
    CHECK(first.gradient_component_ids == "123");
    CHECK(first.gradient_component_weights == "20/30/50");
    CHECK(first.distribution_mode == MixedFilament::LayerCycle);
    CHECK(first.gradient_enabled);
    CHECK(first.per_part_gradient);
    CHECK(serialize_gradient_curve(first.gradient_curve) == serialize_gradient_curve(rows[0].gradient_curve));
    CHECK(loaded.mixed_filaments()[1].manual_pattern == "1212,1122");

    const auto empty = make_dual_wall_filament_fallback(MixedFilamentManager{}, 0);
    CHECK_FALSE(empty.needed);
    CHECK(empty.id_remap.empty());
    CHECK(empty.definitions.empty());
}

TEST_CASE("triangle fallback matches the existing paint codec for all supported states",
          "[MixedFilament][DualWallFallback]")
{
    Model model;
    ModelVolume* volume = fallback_paint_volume(model);
    std::vector<unsigned int> remap(255);
    for (size_t i = 0; i < remap.size(); ++i)
        remap[i] = unsigned(remap.size() - i);

    for (unsigned int state = 1; state <= remap.size(); ++state) {
        CAPTURE(state);
        TriangleSelector selector(volume->mesh());
        selector.set_facet(0, EnforcerBlockerType(state));
        volume->mmu_segmentation_facets.set(selector);
        const std::string original = volume->mmu_segmentation_facets.get_triangle_as_string(0);
        volume->remap_mmu_painting_states(remap);
        const std::string expected = volume->mmu_segmentation_facets.get_triangle_as_string(0);
        CHECK(remap_dual_wall_paint(original, remap) == expected);
    }
}

TEST_CASE("triangle fallback preserves nested subdivisions and extended states",
          "[MixedFilament][DualWallFallback]")
{
    Model model;
    ModelVolume* volume = fallback_paint_volume(model);
    // Decode order: split3, NONE, state18, split1(state5,state1), state3.
    const std::string original = "0C42C10FC03";
    volume->mmu_segmentation_facets.set_triangle_from_string(0, original);
    std::vector<unsigned int> remap(255);
    std::iota(remap.begin(), remap.end(), 1u);
    remap[0] = 2;
    remap[2] = 1;
    remap[4] = 3;
    remap[17] = 255;
    volume->remap_mmu_painting_states(remap);
    const std::string expected = volume->mmu_segmentation_facets.get_triangle_as_string(0);
    CHECK(expected != original);
    CHECK(remap_dual_wall_paint(original, remap) == expected);
}

TEST_CASE("triangle fallback handles missing states and rejects invalid input",
          "[MixedFilament][DualWallFallback]")
{
    const std::vector<unsigned int> remap = {1, 2, 1};
    CHECK(remap_dual_wall_paint("0C", remap) == "4"); // F3 -> F1.
    CHECK(remap_dual_wall_paint("1C", remap) == "0"); // Unmapped F4 -> NONE.
    CHECK(remap_dual_wall_paint("0", remap) == "0");
    CHECK(remap_dual_wall_paint("4", {0}) == "0");
    CHECK(remap_dual_wall_paint("", remap).empty());
    CHECK(remap_dual_wall_paint("0C", {}) == "0C");
    for (const std::string& invalid : {"C", "FC", "3", "04", "Z", "c0", "0C03"})
        CHECK_THROWS_AS(remap_dual_wall_paint(invalid, remap), std::invalid_argument);
    CHECK_THROWS_AS(remap_dual_wall_paint("4", {256}), std::invalid_argument);
}
