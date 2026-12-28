#include <catch2/catch.hpp>

#include <algorithm>

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/MultiDiameterContactGrid.hpp"
#include "libslic3r/MultiDiameterModel.hpp"

using namespace Slic3r;
using MultiDiameter::ModelPlanning::geometry_has_overlap;

TEST_CASE("A watch hand inset shares its hole boundary with the surrounding material",
          "[MultiDiameter][Geometry]")
{
    // Integer coordinates from the Hands object at print Z = 0.250 mm. The
    // white island is half a coordinate unit squared. The black patch has a
    // hole with the same three vertices and the opposite winding.
    const ExPolygon inset{{-450119, 29496}, {-450118, 29495}, {-450110, 29488}};
    ExPolygon surround{{-460000, 20000}, {-440000, 20000}, {-440000, 40000}, {-460000, 40000}};

    surround.holes.emplace_back(Points{{-450118, 29495}, {-450119, 29496}, {-450110, 29488}});

    SECTION("A matching hole leaves the inset unoccupied")
    {
        CHECK_FALSE(geometry_has_overlap({inset}, {surround}));
        CHECK_FALSE(geometry_has_overlap({surround}, {inset}));
    }

    SECTION("A one-unit change to the hole still does not cover the inset")
    {
        // In squared coordinate units the island has area 1/2, of which
        // 9/20 is inside the hole. Integer clipping reports full containment.
        surround.holes.front().points[1].y() += 1;
        CHECK_FALSE(geometry_has_overlap({inset}, {surround}));
        CHECK_FALSE(geometry_has_overlap({surround}, {inset}));
    }

    SECTION("Two adjacent pieces can cover the whole inset together")
    {
        const ExPolygon left{{-460000, 20000}, {-450118, 20000}, {-450118, 40000}, {-460000, 40000}};
        const ExPolygon right{{-450118, 20000}, {-440000, 20000}, {-440000, 40000}, {-450118, 40000}};
        CHECK_FALSE(geometry_has_overlap({inset}, {left}));
        CHECK_FALSE(geometry_has_overlap({inset}, {right}));
        CHECK(geometry_has_overlap({inset}, {left, right}));
        CHECK(geometry_has_overlap({left, right}, {inset}));
    }

    SECTION("A filled surround occupies the same inset")
    {
        surround.holes.clear();
        CHECK(geometry_has_overlap({inset}, {surround}));
        CHECK(geometry_has_overlap({surround}, {inset}));
    }

    SECTION("Another thin island occupied by both materials is still detected")
    {
        const ExPolygon strip{{0, 0}, {100, 0}, {100, 1}, {0, 1}};
        CHECK(geometry_has_overlap({inset, strip}, {surround, strip}));
        CHECK(geometry_has_overlap({surround, strip}, {inset, strip}));
    }
}

TEST_CASE("An anchored watch hand records only material taken from another solid",
          "[MultiDiameter][Geometry]")
{
    using namespace MultiDiameter;
    const ExPolygon inset{{-450119, 29496}, {-450118, 29495}, {-450110, 29488}};
    ExPolygon surround{{-460000, 20000}, {-440000, 20000}, {-440000, 40000}, {-460000, 40000}};
    bool has_donor = false;
    SECTION("The surrounding material is empty in the inset") {
        surround.holes.emplace_back(Points{{-450118, 29495}, {-450119, 29496}, {-450110, 29488}});
    }
    SECTION("The inset wins a real overlapping original claim") {
        has_donor = true;
    }
    ModelWallPlan plan;
    plan.grid.print_z = {0.25};
    plan.regions.resize(2);
    for (size_t r = 0; r < plan.regions.size(); ++r) {
        auto &region = plan.regions[r];
        region.source = {1, r};
        region.transfer_group = 0;
        region.nozzle = {unsigned(r), unsigned(r), 0.4, {0.08, 0.32}};
        region.active = {true};
        region.original = {ExPolygons{r == 0 ? inset : surround}};
        region.effective = region.original;
        region.candidates = {{0, 0, {0., 0.25, 0.25}}};
    }
    REQUIRE_FALSE(ModelPlanning::coordinate_materials(plan, {}));
    REQUIRE(plan.regions[0].effective[0].size() == 1);
    CHECK(expolygons_match(plan.regions[0].effective[0].front(), inset));
    CHECK_FALSE(geometry_has_overlap(plan.regions[0].effective[0], plan.regions[1].effective[0]));
    REQUIRE(plan.dispositions.size() == (has_donor ? 1 : 0));
    if (has_donor) {
        const auto &record = plan.dispositions.front();
        CHECK(record.kind == ModelDispositionKind::BandSampling);
        CHECK(record.source_region == 1);
        CHECK(record.target_region == 0);
        REQUIRE(record.area.size() == 1);
        CHECK(expolygons_match(record.area.front(), inset));
    }
}

TEST_CASE("Band sampling records a shared sliver while retaining a separate large claim",
          "[MultiDiameter][Geometry]")
{
    using MultiDiameter::ModelPlanning::sampled_material_intersection;
    const ExPolygon inset{{-450119, 29496}, {-450118, 29495}, {-450110, 29488}};
    ExPolygon surround{{-460000, 20000}, {-440000, 20000}, {-440000, 40000}, {-460000, 40000}};
    surround.holes.emplace_back(Points{{-450118, 29495}, {-450119, 29496}, {-450110, 29488}});
    const ExPolygon large{{0, 0}, {20000000, 0}, {20000000, 10000000}, {0, 10000000}};
    bool shared_sliver = false;
    SECTION("The matching hole has no common solid area") {}
    SECTION("A fractional part of the inset lies in both regions") {
        surround.holes.front().points[1].y() += 1;
        shared_sliver = true;
    }
    const auto recorded = sampled_material_intersection({inset, large}, {surround, large});
    REQUIRE(recorded.size() == (shared_sliver ? 2 : 1));
    CHECK(std::any_of(recorded.begin(), recorded.end(), [&](const ExPolygon &p) { return expolygons_match(p, large); }));
    CHECK(std::any_of(recorded.begin(), recorded.end(), [&](const ExPolygon &p) {
        return expolygons_match(p, inset);
    }) == shared_sliver);
}

TEST_CASE("Re-cutting the watch back plate preserves only islands with real donor material",
          "[MultiDiameter][Geometry]")
{
    using MultiDiameter::ModelPlanning::recovery_remainder;
    const auto has_island = [](const ExPolygons &pieces, const ExPolygon &island) {
        return std::any_of(pieces.begin(), pieces.end(), [&](const ExPolygon &piece) {
            return expolygons_match(piece, island);
        });
    };

    // Shortened contours from the gray back plate, translated to local integer
    // coordinates. The donor spans layers 26-27; the grown part spans 25-27.
    SECTION("The rounded difference creates an island outside the donor")
    {
        const ExPolygon donor{{605, -115}, {0, 0}, {1149, -219}};
        const ExPolygon grown{{-6259, 1527}, {10, -2}, {503, -96}};
        const ExPolygons remainder = recovery_remainder({donor}, {grown});

        // Island 49 has two square grid units, all outside both inputs.
        CHECK_FALSE(has_island(remainder, {{0, 0}, {8, -2}, {10, -2}}));
    }

    SECTION("The grown part already covers the island inside the donor")
    {
        const ExPolygon donor{{-21343, 4077}, {0, 0}, {2306, -320}};
        const ExPolygon grown{{-21343, 4077}, {0, 0}, {44, -6}, {139, -19}, {141, -20}, {0, 3000}};
        const ExPolygon separate_island{{419081, -1035388}, {416345, -1036450}, {413565, -1037530}};
        const ExPolygons remainder = recovery_remainder({donor, separate_island}, {grown});

        // Island 51 has no material left. Island 45 lies clear of the cut.
        CHECK_FALSE(has_island(remainder, {{0, 0}, {44, -6}, {139, -19}, {140, -19}}));
        CHECK(has_island(remainder, separate_island));
    }

    SECTION("An island with some real donor material survives intact")
    {
        const ExPolygon donor{{1878, -61}, {135, 2}, {-1489, -23}};
        const ExPolygon grown{{4, 0}, {-46, -1}, {-63, -1}, {0, -3000}};
        const ExPolygons remainder = recovery_remainder({donor}, {grown});

        // Of island 0's seven square grid units, 120409/23700 lie in donor minus grown.
        CHECK(has_island(remainder, {{0, 0}, {-60, -1}, {-46, -1}}));
    }
}

TEST_CASE("Suppressing an uncovered back plate layer excludes the occupied wall",
          "[MultiDiameter][Geometry]")
{
    using namespace MultiDiameter;
    const ExPolygon boundary_strip{{-1807, 158}, {-70, 6}, {0, 0}, {10053, -877}};
    const ExPolygon uncovered{{60000, 0}, {60100, 0}, {60000, 10}};
    ExPolygon occupied{{-50000, -50000}, {50000, -50000}, {50000, 50000}, {-50000, 50000}};
    occupied.holes.emplace_back(Points{{10053, -877}, {0, 0}, {-70, 6}, {-1810, 158}});
    const ExPolygon owner{{-70000, -70000}, {70000, -70000}, {70000, 70000}, {-70000, 70000}};

    // The strip and four-point hole reproduce suppressed island 6 at grid layer 25.
    // A 0.4 mm wall spans both cells. The uncovered top cell is too thin to print alone.
    ModelWallPlan plan;
    plan.grid.print_z = {0.075, 0.15};
    auto &region = plan.regions.emplace_back();
    region.source = {1, 0};
    region.nozzle = {0, 0, 0.4, {0.08, 0.32}};
    region.active = {true, true};
    region.effective = {{owner}, {owner}};
    plan.add_wall_patch({1, 0, {0, 1, {0., 0.15, 0.15}}, {occupied}});
    plan.residuals.push_back({0, {1, 1, {0.075, 0.15, 0.075}}, {boundary_strip, uncovered},
                              ModelResidualKind::TooThin});

    const auto error = ModelPlanning::recover_model_residuals(plan, [] {});
    INFO((error ? error->message : ""));
    REQUIRE_FALSE(error.has_value());
    REQUIRE(plan.dispositions.size() == 1);
    const ExPolygons &suppressed = plan.dispositions.front().area;
    CHECK_FALSE(geometry_has_overlap(suppressed, {occupied}));
    REQUIRE(suppressed.size() == 1);
    CHECK(expolygons_match(suppressed.front(), uncovered));
}

TEST_CASE("Successive wall recoveries share the updated donor and keep both output layers covered",
          "[MultiDiameter][Geometry]")
{
    using namespace MultiDiameter;
    const auto strip = [](int left, int right) {
        return ExPolygon {{left, 0}, {right, 0}, {right, 1000000}, {left, 1000000}};
    };
    const ExPolygon donor = strip(0, 7000000);
    const ExPolygon first = strip(0, 4000000);
    const ExPolygon second = strip(3000000, 7000000);
    ModelWallPlan plan;
    plan.grid.bottom_z = 0.2;
    plan.grid.print_z = {0.35, 0.425};
    auto &region = plan.regions.emplace_back();
    region.source = {1, 0};
    region.nozzle = {0, 0, 0.4, {0.1, 0.32}};
    region.active = {true, true};
    region.effective = {{donor}, {donor}};
    plan.add_wall_patch({1, 0, {0, 0, {0.2, 0.35, 0.15}}, {donor}});
    const LayerBand upper{1, 1, {0.35, 0.425, 0.075}};
    plan.residuals = {{0, upper, {first}, ModelResidualKind::TooThin},
                      {0, upper, {second}, ModelResidualKind::TooThin}};
    REQUIRE_FALSE(ModelPlanning::recover_model_residuals(plan, {}));
    REQUIRE(plan.wall_patches().size() == 2);
    const auto &a = plan.wall_patches().front();
    const auto &b = plan.wall_patches().back();
    CHECK(a.band.span.height == Approx(0.225));
    CHECK(b.band.span.height == Approx(0.225));
    CHECK_FALSE(geometry_has_overlap(a.area, b.area));
    REQUIRE(a.area.size() == 1);
    REQUIRE(b.area.size() == 1);
    // Patches need not publish in the order the two orphans were offered.
    CHECK(a.area.front().area() + b.area.front().area() == Approx(donor.area()));
    CHECK(ModelPlanning::geometry_is_covered(a.area, {donor}));
    CHECK(ModelPlanning::geometry_is_covered(b.area, {donor}));
    REQUIRE(plan.recoveries.size() == 2);
    for (const ModelRecoveryRecord &record : plan.recoveries) {
        CHECK(record.kind == ModelRecoveryKind::AbsorbDown);
        REQUIRE(record.result_patch_ids.size() == 1);
        CHECK((record.result_patch_ids.front() == a.id || record.result_patch_ids.front() == b.id));
    }
}

TEST_CASE("Thin material can transfer only where all participating regions overlap",
          "[MultiDiameter][Geometry]")
{
    using MultiDiameter::ModelPlanning::ownership_intersection;

    SECTION("The rounded island touches the thin source only along its edge")
    {
        // Local coordinates from the Support object at fine layer 33. Clipping
        // rounds the intersection to an island with zero area inside the thin part.
        const ExPolygon thin{{-2571, -1204}, {6894, 3229}, {-3571, -1672}};
        const ExPolygon neighbour{{45541, 21334}, {-2571, -1204}, {0, -10000}};
        CHECK(ownership_intersection({thin}, {neighbour}).empty());
    }

    SECTION("Only the common area inside the current material may transfer")
    {
        const ExPolygons thin{{{0, 0}, {4, 0}, {4, 4}, {0, 4}}};
        const ExPolygons neighbour{{{2, 0}, {6, 0}, {6, 4}, {2, 4}}};
        const ExPolygons edges{{{0, 0}, {2, 0}, {2, 4}, {0, 4}},
                               {{4, 0}, {6, 0}, {6, 4}, {4, 4}}};
        CHECK(ownership_intersection(thin, neighbour, &edges).empty());

        // The tip covers only 1/6 of a square grid unit. The smallest
        // positive-area triangle on this integer grid is 1/2 unit squared.
        const ExPolygons tip{{{0, 0}, {3, 0}, {0, 1}}};
        CHECK(ownership_intersection(thin, neighbour, &tip).empty());

        const ExPolygons owner{{{3, -1}, {8, -1}, {8, 5}, {3, 5}}};
        const auto pieces = ownership_intersection(thin, neighbour, &owner);
        REQUIRE(pieces.size() == 1);
        CHECK(expolygons_match(pieces.front(), {{3, 0}, {4, 0}, {4, 4}, {3, 4}}));
    }

    SECTION("A complete thin island inside both materials is kept")
    {
        const ExPolygon island{{0, 0}, {6894, 3229}, {-2571, -1204}};
        const ExPolygons material{{{-10000, -10000}, {10000, -10000}, {10000, 10000}, {-10000, 10000}}};
        const ExPolygons pieces = ownership_intersection({island}, material, &material);
        REQUIRE(pieces.size() == 1);
        CHECK(expolygons_match(pieces.front(), island));
    }
}

TEST_CASE("Reserving an already empty triangular hole keeps the wall empty there",
          "[MultiDiameter][Geometry]")
{
    using MultiDiameter::ModelPlanning::wall_difference;
    const ExPolygon triangle{{0, 0}, {6894, 3229}, {-2571, -1204}};
    ExPolygon wall{{-10000, -10000}, {10000, -10000}, {10000, 10000}, {-10000, 10000}};
    wall.holes.emplace_back(Points{{-2571, -1204}, {6894, 3229}, {0, 0}});
    const ExPolygon occupied{{-8000, 6000}, {-6000, 6000}, {-6000, 8000}, {-8000, 8000}};

    // A separate solid island can fill the wall's hole and must be cut away.
    const ExPolygons filled{wall, triangle};
    REQUIRE(geometry_has_overlap(filled, {triangle}));
    const ExPolygons cleared = wall_difference(filled, {triangle});
    REQUIRE(cleared.size() == 1);
    CHECK(expolygons_match(cleared.front(), wall));

    // A coarse wall checks its top layer first, then the lower layers' occupancy.
    ExPolygons remainder{wall};
    for (int pass = 1; pass <= 2; ++pass) {
        CAPTURE(pass);
        remainder = wall_difference(remainder, {triangle, occupied});
        REQUIRE(remainder.size() == 1);
        CHECK(remainder.front().holes.size() == 2);
        CHECK_FALSE(geometry_has_overlap(remainder, {triangle}));
        CHECK_FALSE(geometry_has_overlap(remainder, {occupied}));
    }
}

TEST_CASE("A wall cuts overlapping blockers only once inside the same hole",
          "[MultiDiameter][Geometry]")
{
    using MultiDiameter::ModelPlanning::wall_difference;
    const ExPolygon wall{{-20000, -20000}, {20000, -20000}, {20000, 20000}, {-20000, 20000}};
    // The narrow triangle lies wholly inside the larger one and shares one side.
    const ExPolygon larger{{-14623, -7863}, {-7312, -3932}, {0, 0}};
    const ExPolygon smaller{{0, 0}, {-2425, -1304}, {-7312, -3932}};
    const ExPolygons cleared = wall_difference({wall}, {larger, smaller});
    REQUIRE(cleared.size() == 1);
    CHECK(cleared.front().holes.size() == 1);
    CHECK_FALSE(geometry_has_overlap(cleared, {smaller}));

    // This second cut lies inside the bounding box of the L-shaped hole, in solid material.
    ExPolygon notched = wall;
    notched.holes.emplace_back(Points{{0, 0}, {0, 10000}, {3000, 10000},
                                       {3000, 3000}, {10000, 3000}, {10000, 0}});
    const ExPolygon separate{{5000, 5000}, {7000, 5000}, {7000, 7000}, {5000, 7000}};
    const ExPolygons notches = wall_difference({notched}, {separate});
    REQUIRE(notches.size() == 1);
    CHECK(notches.front().holes.size() == 2);
    CHECK_FALSE(geometry_has_overlap(notches, {separate}));
}

TEST_CASE("Settled occupancy is supported by the published wall patches",
          "[MultiDiameter][Geometry]")
{
    using MultiDiameter::ModelPlanning::extend_occupancy;
    std::vector<const ExPolygons *> sources;
    ExPolygons occupied;

    SECTION("Rounding a union cannot reserve an island outside both source walls")
    {
        // Reduced from the watch body at grid layer 10. The extra island
        // touches source vertices, but has zero interior area in either wall.
        const ExPolygons first{{{-10775, 724}, {-1, 2277}, {-23731, 1}}};
        const ExPolygons second{{{-621, 2187}, {-620, 2187}, {-613, 2189}, {-1205, 2047}}};
        const ExPolygons extra{{{-1205, 2047}, {-615, 2188}, {-619, 2187}, {-621, 2187}}};
        extend_occupancy(occupied, sources, first);
        extend_occupancy(occupied, sources, second);

        REQUIRE(occupied.size() == 1);
        CHECK_FALSE(geometry_has_overlap(occupied, extra));
        CHECK(geometry_has_overlap(occupied, first));

        ExPolygons raw = first;
        append(raw, second);
        REQUIRE(union_ex(raw).size() == 2);
        const ExPolygons footprint = MultiDiameter::ModelPlanning::merged_wall_coverage(sources);
        REQUIRE(footprint.size() == 1);
        CHECK(expolygons_match(footprint.front(), occupied.front()));
    }

    SECTION("Two walls together can own a complete single-grid strip")
    {
        const ExPolygons left{{{-1000, 0}, {50, 0}, {50, 1}, {-1000, 1}}};
        const ExPolygons right{{{50, 0}, {1000, 0}, {1000, 1}, {50, 1}}};
        const ExPolygons middle{{{0, 0}, {100, 0}, {100, 1}, {0, 1}}};
        REQUIRE_FALSE(geometry_has_overlap(left, middle));
        REQUIRE_FALSE(geometry_has_overlap(right, middle));
        extend_occupancy(occupied, sources, left);
        extend_occupancy(occupied, sources, right);
        CHECK(geometry_has_overlap(occupied, middle));
    }

    SECTION("Intrusion into part of a wall interior is still detected")
    {
        const ExPolygons left{{{0, 0}, {100, 0}, {100, 100}, {0, 100}}};
        const ExPolygons right{{{100, 0}, {200, 0}, {200, 100}, {100, 100}}};
        const ExPolygons crossing{{{150, 50}, {250, 50}, {250, 150}, {150, 150}}};
        extend_occupancy(occupied, sources, left);
        extend_occupancy(occupied, sources, right);
        CHECK(geometry_has_overlap(occupied, crossing));
    }
}

TEST_CASE("Different wall band floors preserve the two materials along a rounded seam",
          "[MultiDiameter][Geometry][WallPartition]")
{
    using namespace MultiDiameter;
    // Two 0.10 mm slices of the 444 watch back plate, cropped around the seam
    // at Z=2.20 and translated in integer coordinates. Each nozzle can span both cells.
    const ExPolygon lower{{0, 0}, {-4993, 11372}, {-5021, 11368}, {-33929, 7964}, {-54592, 5442}};
    const ExPolygon upper{{-64090, 0}, {0, 0}, {-4977, 11374}, {-12007, 10368}, {-50886, 5805}, {-54913, 5492}};
    const ExPolygon neighbor{{-2579, 11656}, {0, 12094}, {0, 16371}, {-64090, 16371}, {-64090, 4668}, {-59090, 5000}};
    // This 3 x 0.20 mm wall has a genuine ownership change on the second cell.
    const ExPolygon narrow{{50000, 30000}, {350000, 30000}, {350000, 50000}, {50000, 50000}};
    const ExPolygon interiors[] = {
        {{-28100, 5550}, {-27900, 5550}, {-27900, 5750}, {-28100, 5750}},
        {{-47600, 8200}, {-47400, 8200}, {-47400, 8400}, {-47600, 8400}}
    };
    const int rotation = GENERATE(0, 1, 2, 3);
    const bool reverse_regions = GENERATE(false, true);
    CAPTURE(rotation, reverse_regions);
    const auto orient = [rotation](ExPolygon p) {
        for (Point &point : p.contour.points)
            for (int turn = 0; turn < rotation; ++turn)
                point = Point(-point.y(), point.x());
        return p;
    };
    ModelWallPlan plan;
    plan.grid.bottom_z = 2.0;
    plan.grid.print_z = {2.1, 2.2};
    plan.regions.resize(2);
    plan.regions[0].original = {{orient(lower), orient(narrow)}, {orient(upper)}};
    plan.regions[1].original = {{orient(neighbor)}, {orient(neighbor), orient(narrow)}};
    for (size_t r = 0; r < plan.regions.size(); ++r) {
        auto &region = plan.regions[r];
        region.source = {1, r};
        region.transfer_group = r;
        region.nozzle = {unsigned(r), unsigned(r), 0.4, {0.08, 0.32}};
        region.active = {true, true};
        region.effective = region.original;
        region.candidates = {{0, 1, {2.0, 2.2, 0.2}}};
    }

    if (reverse_regions)
        std::reverse(plan.regions.begin(), plan.regions.end());
    REQUIRE_FALSE(ModelPlanning::plan_wall_patches(plan, [] {}));
    const auto error = ModelPlanning::recover_model_residuals(plan, [] {});
    INFO((error ? error->message : ""));
    REQUIRE_FALSE(error);
    for (size_t r = 0; r < plan.regions.size(); ++r) {
        const ExPolygons inside{orient(interiors[plan.regions[r].source.region_id])};
        CHECK(std::any_of(plan.wall_patches().begin(), plan.wall_patches().end(), [&](const ModelWallPatch &wall) {
            return wall.region == r && wall.band.bottom_layer == 0 && wall.band.top_layer == 1 &&
                   ModelPlanning::geometry_is_covered(inside, wall.area);
        }));
    }
    const ExPolygons narrow_wall{orient(narrow)};
    CHECK(std::any_of(plan.wall_patches().begin(), plan.wall_patches().end(), [&](const ModelWallPatch &wall) {
        return plan.regions[wall.region].source.region_id == 1 && wall.band.bottom_layer == 1 && wall.band.top_layer == 1 &&
               ModelPlanning::geometry_is_covered(narrow_wall, wall.area);
    }));
}

TEST_CASE("A taller cap and its shorter same-region wall keep independent deposition volumes",
          "[MultiDiameter][Geometry][WallPartition]")
{
    using namespace MultiDiameter;
    // One square millimeter around the 555 lower cap, translated in integer
    // coordinates. The shallow turns are the actual clipped rim on its last
    // slice; straightening them would erase the rounded overlap being tested.
    const ExPolygon body{{100000, 100000}, {0, 100000}, {0, 0}, {100000, 0}};
    const ExPolygon rim{{95065, 38474}, {82320, 41989}, {87283, 40705}, {87312, 40697},
                         {87270, 40709}, {68700, 45512}, {50020, 49996}, {49976, 50005},
                         {50028, 49994}, {53398, 49185}, {39637, 52244}, {39576, 52257},
                         {53449, 49173}, {59051, 47828}, {67926, 45697}, {68327, 45601},
                         {68696, 45512}, {82267, 42002}, {95192, 38438}};
    ModelWallPlan plan;
    plan.grid.bottom_z = 5.780;
    plan.grid.print_z = {5.860, 5.965, 6.020};
    auto &region = plan.regions.emplace_back();
    region.source = {1, 0};
    region.nozzle = {3, 2, 0.4, {0.08, 0.32}};
    region.active = {true, true, true};
    region.original = {{body}, {body}, {rim}};
    region.effective = region.original;
    region.candidates = {{0, 2, {5.780, 6.020, 0.240}}};

    REQUIRE_FALSE(ModelPlanning::plan_wall_patches(plan, [] {}));
    const auto error = ModelPlanning::recover_model_residuals(plan, [] {});
    INFO((error ? error->message : ""));
    REQUIRE_FALSE(error);
    const auto &walls = plan.wall_patches();
    REQUIRE(walls.size() == 2);
    REQUIRE(walls[0].region == walls[1].region);
    CHECK(walls[0].band.bottom_layer == 0);
    CHECK(walls[0].band.top_layer == 2);
    CHECK(walls[1].band.bottom_layer == 0);
    CHECK(walls[1].band.top_layer == 1);
    CHECK(ModelPlanning::geometry_is_covered({rim}, walls[0].area));
    CHECK_FALSE(ModelPlanning::wall_occupancy_conflicts(walls[0].area, walls[1].area));
}

TEST_CASE("A short painted wall and its taller sibling can split at a legal layer boundary",
          "[MultiDiameter][Geometry][WallPartition]")
{
    using namespace MultiDiameter;
    // Two 0.10 mm cells from the dragon at Z=4.00 mm, reduced to four rings.
    // At the upper cell the green and blue edges differ by one coordinate unit.
    ModelWallPlan plan;
    plan.grid.bottom_z = 3.8;
    plan.grid.print_z = {3.9, 4.0};
    plan.regions.resize(2);
    auto &green = plan.regions[0];
    green.source = {1, 0};
    green.transfer_group = 0;
    green.nozzle = {3, 0, 0.2, {0.04, 0.14}};
    green.active = {true, true};
    green.original = {
        {ExPolygon{{208853, 210115}, {-282405, -216221}, {-253285, -225658}, {12828, 23604}}},
        {ExPolygon{{-15756, -33094}, {0, 0}, {21465, 50874}, {32197, 76312}}}
    };
    green.effective = green.original;
    green.candidates = {{0, 0, {3.8, 3.9, 0.1}}, {1, 1, {3.9, 4.0, 0.1}}};
    auto &blue = plan.regions[1];
    blue.source = {1, 1};
    blue.transfer_group = 0;
    blue.nozzle = {0, 3, 0.4, {0.08, 0.32}};
    blue.active = {true, true};
    blue.original = {
        {ExPolygon{{12555, -341291}, {91099, -338291}, {178984, -333602}}},
        {ExPolygon{{75890, -6230}, {32197, 76311}, {0, 0}}}
    };
    blue.effective = blue.original;
    blue.candidates = {{0, 1, {3.8, 4.0, 0.2}}};

    REQUIRE_FALSE(ModelPlanning::plan_wall_patches(plan, [] {}));
    REQUIRE_FALSE(ModelPlanning::recover_model_residuals(plan, [] {}));
    const auto &walls = plan.wall_patches();
    for (size_t layer = 0; layer < blue.original.size(); ++layer) {
        const auto wall = std::find_if(walls.begin(), walls.end(), [layer](const ModelWallPatch &patch) {
            return patch.region == 1 && patch.band.bottom_layer == layer && patch.band.top_layer == layer;
        });
        REQUIRE(wall != walls.end());
        CHECK(wall->band.span.height == Approx(0.1));
        CHECK(ModelPlanning::geometry_is_covered(blue.original[layer], wall->area));
    }

    SECTION("Depositing the upper blue wall twice is still an ownership conflict") {
        const auto upper = std::find_if(walls.begin(), walls.end(), [](const ModelWallPatch &patch) {
            return patch.region == 1 && patch.band.top_layer == 1;
        });
        REQUIRE(upper != walls.end());
        ModelWallPatch duplicate = *upper;
        duplicate.id = walls.back().id + 1;
        const auto duplicate_id = duplicate.id;
        plan.add_wall_patch(std::move(duplicate));
        const auto error = ModelPlanning::validate_model_geometry(plan, false, [] {});
        REQUIRE(error);
        CHECK(error->code == PlanErrorCode::ObjectGeometryConflict);
        CHECK(error->task_id == duplicate_id);
    }
}

TEST_CASE("A white wall sharing a rounded edge with two owners keeps its legal layer height",
          "[MultiDiameter][Geometry][WallPartition]")
{
    using namespace MultiDiameter;
    // Three cells from the dragon near Z=57.30 mm. Splitting the shorter white
    // wall into 0.10 mm cells would violate the 0.60 mm nozzle's 0.12 mm minimum.
    ModelWallPlan plan;
    plan.grid.bottom_z = 57.0;
    plan.grid.print_z = {57.1, 57.2, 57.3};
    plan.regions.resize(2);
    auto &green = plan.regions[0];
    green.source = {1, 0};
    green.transfer_group = 0;
    green.nozzle = {3, 0, 0.2, {0.04, 0.14}};
    green.active = {true, true, true};
    green.original = {
        {ExPolygon{{-1433848, 1336045}, {-738381, -770170}, {101692, 288916}}},
        {ExPolygon{{-763982, -749572}, {-582707, -573911}, {101693, 288916}}},
        {ExPolygon{{-725580, -714628}, {0, 0}, {333710, 777526}}}
    };
    green.effective = green.original;
    green.candidates = {{0, 0, {57.0, 57.1, 0.1}}, {1, 1, {57.1, 57.2, 0.1}}, {2, 2, {57.2, 57.3, 0.1}}};
    auto &white = plan.regions[1];
    white.source = {1, 1};
    white.transfer_group = 0;
    white.nozzle = {1, 1, 0.6, {0.12, 0.42}};
    white.active = {true, true, true};
    white.original = {
        {},
        {ExPolygon{{101693, 288916}, {-582707, -573911}, {-768844, -767224}, {-103119, -247773}}},
        {ExPolygon{{0, 0}, {-725579, -714627}, {-237841, -1113195}}}
    };
    white.effective = white.original;
    white.candidates = {{0, 2, {57.0, 57.3, 0.3}}};

    REQUIRE_FALSE(ModelPlanning::plan_wall_patches(plan, [] {}));
    REQUIRE_FALSE(ModelPlanning::recover_model_residuals(plan, [] {}));
    const auto &walls = plan.wall_patches();
    const auto shorter = std::find_if(walls.begin(), walls.end(), [](const ModelWallPatch &patch) {
        return patch.region == 1 && patch.band.bottom_layer == 1 && patch.band.top_layer == 2;
    });
    REQUIRE(shorter != walls.end());
    CHECK(shorter->band.span.height == Approx(0.2));

    SECTION("A second copy of this white wall remains a physical overlap") {
        ModelWallPatch duplicate = *shorter;
        duplicate.id = walls.back().id + 1;
        const auto duplicate_id = duplicate.id;
        plan.add_wall_patch(std::move(duplicate));
        const auto error = ModelPlanning::validate_model_geometry(plan, false, [] {});
        REQUIRE(error);
        CHECK(error->code == PlanErrorCode::ObjectGeometryConflict);
        CHECK(error->task_id == duplicate_id);
    }
}

TEST_CASE("Wall geometry audit rejects a thin duplicate already occupied by two adjacent walls",
          "[MultiDiameter][Geometry][WallPartition]")
{
    using namespace MultiDiameter;
    const ExPolygons left{{{-1000, 0}, {50, 0}, {50, 1}, {-1000, 1}}};
    const ExPolygons right{{{50, 0}, {1000, 0}, {1000, 1}, {50, 1}}};
    const ExPolygons duplicate{{{0, 0}, {100, 0}, {100, 1}, {0, 1}}};
    REQUIRE_FALSE(geometry_has_overlap(left, duplicate));
    REQUIRE_FALSE(geometry_has_overlap(right, duplicate));
    ModelWallPlan plan;
    plan.grid.print_z = {0.1};
    auto &region = plan.regions.emplace_back();
    region.source = {1, 0};
    region.nozzle = {0, 0, 0.4, {0.08, 0.32}};
    region.active = {true};
    region.effective = {{{{-1000, 0}, {1000, 0}, {1000, 1}, {-1000, 1}}}};
    region.original = region.effective;
    const LayerBand band{0, 0, {0., 0.1, 0.1}};
    plan.add_wall_patch({1, 0, band, left, ModelHeightPolicy::Normal, true});
    plan.add_wall_patch({2, 0, band, right, ModelHeightPolicy::Normal, true});
    plan.add_wall_patch({3, 0, band, duplicate, ModelHeightPolicy::Normal, true});
    const auto error = ModelPlanning::validate_model_geometry(plan, false, [] {});
    REQUIRE(error);
    CHECK(error->code == PlanErrorCode::ObjectGeometryConflict);
    CHECK(error->task_id == 3);
}

TEST_CASE("A rounded seam returns only unclaimed material within its own slab",
          "[MultiDiameter][Geometry][WallPartition]")
{
    using MultiDiameter::ModelPlanning::resolve_wall_seam;
    const ExPolygons left{{{-50, 0}, {0, 0}, {0, 100}, {-50, 100}}};
    const ExPolygons right{{{0, 0}, {50, 0}, {50, 100}, {0, 100}}};
    const std::vector<const ExPolygons *> prior{&left, &right};
    const ExPolygon seam{{-1, 10}, {1, 10}, {1, 110}, {-1, 110}};
    const ExPolygons slab{seam};

    SECTION("A fully occupied strip still requires a duplicate-occupancy error") {
        const ExPolygon duplicate{{-1, 10}, {1, 10}, {1, 90}, {-1, 90}};
        CHECK_FALSE(resolve_wall_seam(duplicate, slab, slab, prior));
    }
    SECTION("A resolvable wall with a true interior overlap cannot be suppressed") {
        const ExPolygon wall{{-20, 10}, {20, 10}, {20, 110}, {-20, 110}};
        CHECK_FALSE(resolve_wall_seam(wall, {wall}, {wall}, prior));
    }
    SECTION("An established two-unit wall must not be cut into a printable square") {
        const ExPolygons square{{{0, 0}, {2000, 0}, {2000, 2000}, {0, 2000}}};
        const ExPolygons crossing{{{-500, 999}, {1000, 999}, {1000, 1001}, {-500, 1001}}};
        const ExPolygons embedded{{{500, 999}, {1500, 999}, {1500, 1001}, {500, 1001}}};
        // The same conflict must survive if a distant printable island belongs
        // to the occupied patch and consequently survives erosion.
        const ExPolygon distant{{-3000, 0}, {-2000, 0}, {-2000, 1000}, {-3000, 1000}};
        for (ExPolygons occupied : {crossing, embedded}) {
            REQUIRE(MultiDiameter::ModelPlanning::wall_occupancy_conflicts(square, occupied));
            CHECK_FALSE(MultiDiameter::ModelPlanning::trim_wall_seam(square, occupied));
            occupied.push_back(distant);
            CHECK_FALSE(MultiDiameter::ModelPlanning::trim_wall_seam(square, occupied));
        }
    }
    SECTION("All of the free tail is outside the intended material") {
        const ExPolygons material{{{-5, 10}, {5, 10}, {5, 90}, {-5, 90}}};
        const auto remainder = resolve_wall_seam(seam, slab, material, prior);
        REQUIRE(remainder);
        CHECK(remainder->empty());
    }
    SECTION("The unoccupied tail stays cut to both its original slab and material") {
        const ExPolygons cut_slab{{{-4, 10}, {4, 10}, {4, 108}, {-4, 108}}};
        const ExPolygons material{{{-5, 105}, {5, 105}, {5, 200}, {-5, 200}}};
        const ExPolygon expected{{-1, 105}, {1, 105}, {1, 108}, {-1, 108}};
        const auto remainder = resolve_wall_seam(seam, cut_slab, material, prior);
        REQUIRE(remainder);
        REQUIRE(remainder->size() == 1);
        CHECK(expolygons_match(remainder->front(), expected));
    }
}

TEST_CASE("Recovering a printable band retains the body around an earlier reserved hole",
          "[MultiDiameter][Geometry][WallPartition]")
{
    using namespace MultiDiameter;
    // Reduced from the 215 mm2 Maker Watch body recovery at Z=9.10. Cropping a
    // two-cell column at its second cell can round across the first cell's reservation.
    const ExPolygons reserved{{{-40000, 40000}, {-40025, 41144}, {-40016, 40728}}};
    ExPolygon body{{0, 0}, {0, 81144}, {-40915, 81144}, {-40000, 40000}};
    body.holes.emplace_back(Points{{-40025, 41144}, {-40000, 40000}, {-40016, 40728}});
    const ExPolygons original{body};
    ModelWallPlan plan;
    plan.grid.bottom_z = 9.;
    plan.grid.print_z = {9.1, 9.2};
    const LayerBand band{0, 1, {9., 9.2, 0.2}};
    plan.regions.resize(2);
    for (size_t r = 0; r < plan.regions.size(); ++r) {
        auto &region = plan.regions[r];
        region.source = {1, r};
        region.transfer_group = r;
        region.nozzle = {unsigned(r), unsigned(r), 0.4, {0.08, 0.32}};
        region.active = {true, true};
        region.candidates = {band};
    }
    plan.regions[0].effective = {reserved, {}};
    plan.regions[1].effective = {original, original};
    plan.add_wall_patch({1, 0, {0, 0, {9., 9.1, 0.1}}, reserved});
    plan.residuals.push_back({1, band, original, ModelResidualKind::NoBand});

    const auto error = ModelPlanning::recover_model_residuals(plan, [] {});
    INFO((error ? error->message : ""));
    REQUIRE_FALSE(error);
    REQUIRE(plan.wall_patches().size() == 2);
    const auto &recovered = plan.wall_patches().back();
    CHECK(recovered.region == 1);
    CHECK(recovered.band.bottom_layer == 0);
    CHECK(recovered.band.top_layer == 1);
    CHECK_FALSE(geometry_has_overlap(recovered.area, reserved));
    CHECK(ModelPlanning::geometry_is_covered(original, recovered.area));
    CHECK(ModelPlanning::geometry_is_covered(recovered.area, original));
}

TEST_CASE("A thick watch wall preserves the earlier material island through both fine layers",
          "[MultiDiameter][Geometry][WallPartition]")
{
    using namespace MultiDiameter;
    using namespace ModelPlanning;
    // Crop of the 0.16 mm watch at Z=9.06. The lower yellow material owns this
    // thin island beside its main outline. The upper grey anchor excludes it.
    const ExPolygon island{{617533, 1430531}, {617542, 1430123}, {617572, 1428788}};
    const ExPolygons yellow_lower{
        {{618076, 1406319}, {617572, 1428788}, {616844, 1460788}, {585533, 1460788}, {585533, 1396788}, {617945, 1396788}},
        island
    };
    const ExPolygons grey_upper{{{649533, 1460788}, {616855, 1460788}, {618188, 1401326}, {618073, 1396788}, {649533, 1396788}}};
    SECTION("Planning and recovery keep the thick grey wall and the yellow island")
    {
        const LayerBand band{0, 1, {8.98, 9.14, 0.16}};
        ModelWallPlan plan;
        plan.grid.bottom_z = 8.98;
        plan.grid.print_z = {9.06, 9.14};
        plan.regions.resize(2);
        for (size_t r = 0; r < plan.regions.size(); ++r) {
            auto &region = plan.regions[r];
            region.source = {1, r};
            region.transfer_group = 0;
            region.nozzle = {unsigned(r), unsigned(r), 0.4, {0.08, 0.32}};
            region.candidates = {band};
            region.active = {true, true};
        }
        auto &yellow = plan.regions[0];
        auto &grey = plan.regions[1];
        yellow.original = {{{{618079, 1406545}, {616844, 1460788}, {585533, 1460788}, {585533, 1396788}, {617945, 1396788}}}, {}};
        yellow.effective = {yellow_lower, {}};
        grey.original = {{{{649533, 1460788}, {616844, 1460788}, {618190, 1401652}, {618067, 1396788}, {649533, 1396788}}}, grey_upper};
        grey.effective = {{{{649533, 1460788}, {616844, 1460788}, {617572, 1428788}, {618076, 1406319}, {618079, 1406534},
                           {618190, 1401652}, {618185, 1401457}, {618185, 1401456}, {618067, 1396788}, {649533, 1396788}}}, grey_upper};
        REQUIRE_FALSE(plan_wall_patches(plan, [] {}));
        REQUIRE_FALSE(recover_model_residuals(plan, [] {}));
        REQUIRE_FALSE(validate_model_geometry(plan, true, [] {}));
        const auto &walls = plan.wall_patches();
        REQUIRE(walls.size() == 2);
        CHECK(walls[0].region == 0);
        CHECK(std::any_of(walls[0].area.begin(), walls[0].area.end(), [&](const ExPolygon &part) {
            return expolygons_match(part, island);
        }));
        CHECK(walls[1].region == 1);
        CHECK(walls[1].band.bottom_layer == 0);
        CHECK(walls[1].band.top_layer == 1);
        CHECK(geometry_is_covered(grey_upper, walls[1].area));
        CHECK_FALSE(wall_occupancy_conflicts(walls[1].area, walls[0].area));
    }
    SECTION("An anchor containing the same real island cannot authorize a cut")
    {
        const ExPolygons solid{{{600000, 1400000}, {650000, 1400000}, {650000, 1460000}, {600000, 1460000}}};
        REQUIRE(wall_occupancy_conflicts(solid, {island}));
        CHECK_FALSE(trim_wall_seam(solid, {island}, &solid));
    }
}

TEST_CASE("Planning a material at a three-way seam preserves its free tip and printable island",
          "[MultiDiameter][Geometry][WallPartition]")
{
    using namespace MultiDiameter;
    // Reduced from the three contours around patch 206 at watch Z=3.00,
    // with a two-coordinate perturbation at the tip. The rounded intersection
    // of the raw tip and both neighbors depends on the clipping argument order.
    const ExPolygons left{{{-145, -183}, {394, 500}, {-498, 499}}};
    const ExPolygons right{{{500, 500}, {403, 498}, {-37, -45}}};
    const ExPolygon tip{{394, 500}, {-8, -10}, {402, 499}};
    const ExPolygon body{{10000, 10000}, {50000, 10000}, {50000, 50000}, {10000, 50000}};
    const LayerBand band{0, 0, {2.9, 3., 0.1}};
    ModelWallPlan plan;
    plan.grid.bottom_z = 2.9;
    plan.grid.print_z = {3.};
    const ExPolygons inputs[] = {left, right, {tip, body}};
    for (size_t r = 0; r < 3; ++r) {
        auto &region = plan.regions.emplace_back();
        region.source = {1, r};
        region.transfer_group = r;
        region.nozzle = {unsigned(r), unsigned(r), 0.4, {0.08, 0.32}};
        region.original = {inputs[r]};
        region.effective = region.original;
        region.active = {true};
        region.candidates = {band};
    }
    REQUIRE_FALSE(ModelPlanning::plan_wall_patches(plan, [] {}));
    REQUIRE_FALSE(ModelPlanning::recover_model_residuals(plan, [] {}));
    REQUIRE_FALSE(ModelPlanning::validate_model_geometry(plan, true, [] {}));
    const auto &walls = plan.wall_patches();
    const auto material = std::find_if(walls.begin(), walls.end(), [](const ModelWallPatch &p) { return p.region == 2; });
    REQUIRE(material != walls.end());
    CHECK(ModelPlanning::geometry_is_covered({body}, material->area));
    // A tolerant area comparison alone could pass after dropping a tiny island.
    CHECK(std::any_of(material->area.begin(), material->area.end(), [](const ExPolygon &p) {
        return p.contains(Point{195, 245});
    }));

    // Duplicate detection now runs in the geometry audit after recovery.
    const PlanId duplicate_id = walls.back().id + 1;
    plan.add_wall_patch({duplicate_id, 0, band, {body}});
    const auto recovery_error = ModelPlanning::validate_model_geometry(plan, false, [] {});
    REQUIRE(recovery_error);
    CHECK(recovery_error->task_id == duplicate_id);
    const auto final_error = ModelPlanning::validate_model_geometry(plan, true, [] {});
    REQUIRE(final_error);
    CHECK(final_error->code == PlanErrorCode::ObjectGeometryConflict);
    CHECK(final_error->task_id == duplicate_id);
}

TEST_CASE("A neighboring object constrains only expansion beyond the original fine slices",
          "[MultiDiameter][Geometry][WallPartition]")
{
    using namespace MultiDiameter;
    // At the watch seam the target widens from 2 to 6 mm at Z=2.70. Its
    // first-band counterpart narrows from 6 to 2 mm above the bed. The
    // 1..4 mm neighbor is on the narrow cell, including a real 1 mm overlap.
    const ExPolygon narrow{{0, 0}, {200000, 0}, {200000, 200000}, {0, 200000}};
    const ExPolygon wide{{0, 0}, {600000, 0}, {600000, 200000}, {0, 200000}};
    const ExPolygon neighbor{{100000, 0}, {400000, 0}, {400000, 200000}, {100000, 200000}};
    const bool neighboring_object = GENERATE(false, true);
    const bool bed_contact = GENERATE(false, true);
    CAPTURE(neighboring_object, bed_contact);
    const size_t narrow_cell = bed_contact ? 1 : 0;
    std::vector<ExPolygons> neighbors;
    if (neighboring_object) {
        neighbors.resize(2);
        neighbors[narrow_cell] = {neighbor};
    }
    ModelWallPlan plan;
    plan.grid.bottom_z = bed_contact ? 0. : 2.6;
    plan.grid.print_z = {plan.grid.bottom_z + 0.1, plan.grid.bottom_z + 0.2};
    const LayerBand band{0, 1, {plan.grid.bottom_z, plan.grid.print_z.back(), 0.2}};
    auto &region = plan.regions.emplace_back();
    region.source = {1, 0};
    region.nozzle = {0, 0, 0.4, {0.08, 0.32}};
    region.active = {true, true};
    region.candidates = {band};
    region.original.resize(2);
    region.original[narrow_cell] = {narrow};
    region.original[1 - narrow_cell] = {wide};
    region.effective = region.original;
    REQUIRE_FALSE(ModelPlanning::plan_wall_patches(plan, [] {}, neighbors));
    REQUIRE_FALSE(ModelPlanning::recover_model_residuals(plan, [] {}));
    REQUIRE_FALSE(ModelPlanning::validate_model_geometry(plan, true, [] {}));

    const auto covered_by_band = [&](coord_t x, size_t bottom, size_t top) {
        const auto &walls = plan.wall_patches();
        return std::any_of(walls.begin(), walls.end(), [&](const ModelWallPatch &wall) {
            return wall.band.bottom_layer == bottom && wall.band.top_layer == top &&
                std::any_of(wall.area.begin(), wall.area.end(),
                    [&](const ExPolygon &p) { return p.contains(Point{x, 100000}); });
        });
    };
    CHECK(covered_by_band(50000, 0, 1));  // Original 0.20 mm wall.
    CHECK(covered_by_band(150000, 0, 1)); // Actual overlap stays visible to the plate collision check.
    CHECK(covered_by_band(500000, 0, 1)); // Equally wide overhang with no neighbor keeps the coarse band.
    CHECK(covered_by_band(300000, 0, 1) == !neighboring_object);
    CHECK(covered_by_band(300000, 1 - narrow_cell, 1 - narrow_cell) == neighboring_object);
}

TEST_CASE("Placed model neighbors follow compensated slices across a gap between mesh bounds",
          "[MultiDiameter][Geometry][WallPartition]")
{
    // The cubes have a 0.45 mm mesh gap. With 0.30 mm contour compensation
    // each side extends into that gap; the common area lies outside both meshes.
    const double compensation = GENERATE(0.0, 0.3);
    CAPTURE(compensation);
    Model model;
    auto *tall = model.add_object();
    tall->add_volume(make_cube(2., 2., 1.2));
    tall->add_instance()->set_offset(Vec3d(20., 30., 0.));
    auto *shorter = model.add_object();
    shorter->add_volume(make_cube(2., 2., 0.4));
    shorter->add_instance()->set_offset(Vec3d(22.45, 30., 0.));
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_key_value("filament_map", new ConfigOptionInts{1});
    config.set("wall_filament", 1);
    config.set("sparse_infill_filament", 1);
    config.set("solid_infill_filament", 1);
    config.set("xy_contour_compensation", compensation);
    config.set("elefant_foot_compensation", 0.);
    config.set("initial_layer_print_height", 0.2);
    config.set("layer_height", 0.2);
    Print print;
    print.set_status_silent();
    print.auto_assign_extruders(tall);
    print.auto_assign_extruders(shorter);
    print.apply(model, config);
    REQUIRE(print.objects().size() == 2);
    // A rejected standalone request must not run posSlice on either object
    // as a side effect of preparing the plate's neighbor bounds.
    const MultiDiameter::PlanStamp invalid_stamp{};
    const auto request_error = MultiDiameter::ModelPlanning::validate_source_request(*print.get_object(0), invalid_stamp, {});
    REQUIRE(request_error);
    for (bool walls_only : {true, false}) {
        auto result = walls_only ? MultiDiameter::build_model_wall_plan(*print.get_object(0), invalid_stamp)
                                 : MultiDiameter::build_model_plan(*print.get_object(0), invalid_stamp);
        REQUIRE(std::holds_alternative<MultiDiameter::PlanError>(result));
        CHECK(std::get<MultiDiameter::PlanError>(result).code == request_error->code);
        for (const PrintObject *source : print.objects())
            CHECK_FALSE(source->is_step_done(posSlice));
    }
    const MultiDiameter::ModelPlanning::PlacedModelSlices placed(print, [] {});
    const PrintObject *target = print.get_object(0);
    const PrintObject *neighbor = print.get_object(1);
    if (target->layers().size() < neighbor->layers().size())
        std::swap(target, neighbor);
    REQUIRE_FALSE(neighbor->layers().empty());
    REQUIRE(target->layers().size() > neighbor->layers().size());

    const Point shift = neighbor->instances().front().shift - target->instances().front().shift;
    BoundingBox nominal = neighbor->bounding_box();
    nominal.translate(shift.x(), shift.y());
    REQUIRE_FALSE(nominal.overlap(target->bounding_box()));

    MultiDiameter::LayerGrid grid;
    grid.bottom_z = target->layers().front()->bottom_z();
    for (const Layer *layer : target->layers())
        grid.print_z.push_back(layer->print_z);
    const auto cells = placed.neighbors(*target, grid, [] {});
    ExPolygons expected = neighbor->layers().front()->get_region(0)->raw_slices;
    for (auto &island : expected) island.translate(shift);
    const ExPolygons &own = target->layers().front()->get_region(0)->raw_slices;
    REQUIRE_FALSE(expected.empty());
    REQUIRE_FALSE(own.empty());
    if (compensation == 0.) {
        CHECK(intersection_ex(own, expected).empty());
        CHECK(cells.empty());
    } else {
        REQUIRE_FALSE(intersection_ex(own, expected).empty());
        REQUIRE(cells.size() == grid.print_z.size());
        CHECK(cells.front() == expected);
        CHECK(cells.back().empty()); // The taller object's upper cells are unoccupied.
    }
}

TEST_CASE("Separate object grids preserve the upper bottom or the unchanged lower cap", "[MultiDiameter][ContactGrid]")
{
    using namespace MultiDiameter;
    auto grid = [](double first_top, size_t count) {
        std::vector<double> layers;
        for (size_t i = 0; i < count; ++i) {
            layers.push_back(layers.empty() ? 0. : layers.back());
            layers.push_back(first_top + i * 0.08);
        }
        return layers;
    };
    const ContactInterval contact{5.9650002, 6.0375};
    SECTION("The authored bottom wins and the uncovered lower cap is still sampled")
    {
        const double bottom = priority_contact_z(contact);
        REQUIRE(bottom == Approx(5.965));
        for (bool lower : {false, true}) {
            const auto original = grid(0.1, lower ? 75 : 90);
            auto adjusted = original;
            REQUIRE(rephase_priority_contact_layers(adjusted, contact, 0.04, 0.14, lower));
            const auto found = std::find(adjusted.begin(), adjusted.end(), bottom);
            REQUIRE(found != adjusted.end());
            REQUIRE(found != adjusted.begin());
            REQUIRE(adjusted.end() - found >= 3);
            CHECK(0.5 * (found[-1] + bottom) < contact.floor_z);
            const double cap_sample = 0.5 * (bottom + found[2]);
            CHECK(cap_sample > contact.floor_z);
            CHECK(cap_sample < contact.roof_z);
            CHECK(found[2] == Approx(6.02));
            CHECK(adjusted.front() == original.front());
            CHECK(adjusted.back() == original.back());
            for (size_t i = 0; i < adjusted.size(); i += 2) {
                CHECK(adjusted[i + 1] - adjusted[i] >= 0.04 - 1e-9);
                CHECK(adjusted[i + 1] - adjusted[i] <= 0.14 + 1e-9);
                if (i > 0)
                    CHECK(adjusted[i] == adjusted[i - 1]);
            }
            auto replay = adjusted;
            REQUIRE(rephase_priority_contact_layers(replay, contact, 0.04, 0.14, lower));
            CHECK(replay == adjusted);
        }
    }

    SECTION("Keeping the cap cannot move its terminal plane or lose its last source sample")
    {
        const auto original = grid(0.1, 75);
        auto lower = original;
        // The native last slice samples 5.980, inside this narrow cap. Every
        // legal layer above the requested bottom samples at or above 5.990.
        CHECK_FALSE(rephase_priority_contact_layers(lower, {5.970, 5.983}, 0.04, 0.14, true));
        CHECK(lower == original);
        // The same guarantee applies when the old midpoint (5.980) was below
        // the upper object's floor, but its deposition extends above the floor.
        CHECK_FALSE(rephase_priority_contact_layers(lower, {5.983, 5.990}, 0.02, 0.14, true));
        CHECK(lower == original);
        CHECK_FALSE(rephase_priority_contact_layers(lower, {6.001, 6.0375}, 0.04, 0.14, true));
        CHECK(lower == original);
        CHECK_FALSE(rephase_priority_contact_layers(lower, {6.02, 5.94}, 0.04, 0.14, true));
        CHECK(lower == original);
    }

    SECTION("A lower object shared by unlike placements keeps its original top")
    {
        const auto lower = grid(0.1, 75);
        const auto original_upper = grid(0.09, 90);
        auto upper = original_upper;
        double anchor = 0.;
        REQUIRE(rephase_upper_above_unchanged_lower(lower, upper, contact, 0.04, 0.14, false, &anchor));
        CHECK(anchor == lower.back());
        CHECK(anchor == Approx(6.02));
        const auto found = std::find(upper.begin(), upper.end(), anchor);
        REQUIRE(found != upper.end());
        REQUIRE(found != upper.begin());
        REQUIRE(upper.end() - found >= 3);
        CHECK(0.5 * (found[-1] + anchor) < contact.floor_z);
        CHECK(0.5 * (found[2] + anchor) > contact.roof_z);
        const auto replay = upper;
        REQUIRE(rephase_upper_above_unchanged_lower(lower, upper, contact, 0.04, 0.14));
        CHECK(upper == replay);
        upper = original_upper;
        CHECK_FALSE(rephase_upper_above_unchanged_lower(lower, upper, contact, 0.04, 0.1));
        CHECK(upper == original_upper);
        auto too_short = lower;
        CHECK_FALSE(rephase_upper_above_unchanged_lower(lower, too_short, contact, 0.04, 0.14));
        CHECK(too_short == lower);
    }

    SECTION("The first layer and an existing legal split remain stable")
    {
        const auto original = grid(0.1, 90);
        for (bool lower : {false, true}) {
            auto adjusted = original;
            CHECK_FALSE(rephase_priority_contact_layers(adjusted, {0.08, 0.10}, 0.04, 0.14, lower));
            CHECK(adjusted == original);
            CHECK_FALSE(rephase_priority_contact_layers(adjusted, contact, 0.08, 0.08, lower));
            CHECK(adjusted == original);
            REQUIRE(rephase_priority_contact_layers(adjusted, {6.020, 6.070}, 0.04, 0.14, lower));
            for (size_t i = 0; i < adjusted.size(); ++i)
                CHECK(adjusted[i] == Approx(original[i]).margin(1e-9));
        }
    }
}

TEST_CASE("Crossed wall difference rings retain their positive winding as recoverable material",
          "[MultiDiameter][Geometry][WallWinding]")
{
    using namespace MultiDiameter::ModelPlanning;
    // Top of the watch's lower part, nominal 0.18 mm. Its exterior and hole
    // cross after an integer cut; their algebraic sum is negative.
    ExPolygon cut{{-23833, -1100134}, {-23814, -1100135}, {-23839, -1100134},
                  {-23811, -1100135}, {-23757, -1100136}, {-23562, -1100141}};
    cut.holes.emplace_back(Slic3r::Polygon{{-23794, -1100135}, {-23562, -1100141},
                                   {-23762, -1100136}, {-23797, -1100135}});
    const ExPolygon source{{-24000, -1100200}, {-23500, -1100200},
                           {-23500, -1100100}, {-24000, -1100100}};
    REQUIRE(cut.area() == Approx(-0.5));
    REQUIRE_FALSE(valid_footprint({cut}));
    auto pending = recover_wall_winding(cut, {source});
    REQUIRE(pending);
    REQUIRE_FALSE(pending->empty());
    CHECK(valid_footprint(*pending));
    CHECK(area(*pending) > 0.);
    CHECK(diff_ex(*pending, ExPolygons{source}).empty());
    // No valid source at this position. The caller must retain the original error.
    CHECK_FALSE(recover_wall_winding(cut, {}).has_value());
    // The same malformed outline at printable width must not become a thin residue.
    cut.translate(23800, 1100135);
    cut.scale(1000.);
    const ExPolygon full{{-500000, -500000}, {500000, -500000}, {500000, 500000}, {-500000, 500000}};
    CHECK_FALSE(recover_wall_winding(cut, {full}).has_value());
}
