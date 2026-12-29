#include <catch2/catch.hpp>

#include <algorithm>
#include <stdexcept>

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/MultiDiameterFillSurfaceCache.hpp"
#include "libslic3r/MultiDiameterFillGeometry.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PerimeterGenerator.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/VariableWidth.hpp"

using namespace Slic3r;
using namespace Slic3r::MultiDiameter;

namespace {

ModelWallPlan material_band(const std::vector<ExPolygons> &original, const std::vector<ExPolygons> &anchor)
{
    ModelWallPlan plan;
    plan.grid.bottom_z = 0.2;
    plan.grid.print_z = {0.3, 0.4};
    for (size_t i = 0; i < original.size(); ++i) {
        auto &region = plan.regions.emplace_back();
        region.source = {1, i};
        region.transfer_group = 0;
        // Separate configuration regions can deliberately share a filament.
        region.nozzle = {0, 0, 0.4, {0.05, 0.32}};
        region.active = {true, true};
        region.original = {original[i], anchor[i]};
        region.effective = region.original;
        region.candidates.push_back({0, 1, {0.2, 0.4, 0.2}});
    }
    return plan;
}

ExPolygon strip(int left, int right)
{
    return {{left, 0}, {right, 0}, {right, 100}, {left, 100}};
}

} // namespace

TEST_CASE("A sparse clipping tip charges its bent arms without cancelling opposite lobes",
          "[MultiDiameter][FillGeometry]")
{
    using ModelPlanning::sparse_tip_area_bound;
    // #19325: scaled contour from the 38.1 mm solid/sparse junction.
    const Points tip{{1012877, -2487315}, {1003647, -2478841}, {1003171, -2478449},
                     {984583, -2464744}, {999005, -2475378}, {999006, -2475379},
                     {1003173, -2478451}, {1003636, -2478832}, {1012876, -2487315}, {1017787, -2488184}};
    const double remaining = ModelPlanning::sub_bead_area_budget(90000.) - 65745448.5;
    const double hull = 43129782.;
    REQUIRE(hull > remaining);
    const double bound = sparse_tip_area_bound(tip, hull);
    CHECK(bound >= 17127.5);
    CHECK(bound <= remaining);
    const Points folded{{0, 0}, {100, 100}, {0, 100}, {100, 0}};
    CHECK(sparse_tip_area_bound(folded, 10000.) >= 5000.);
    const Points square{{0, 0}, {100, 0}, {100, 100}, {0, 100}};
    CHECK(sparse_tip_area_bound(square, 10000.) == 10000.);
}

TEST_CASE("Material recovery honors existing projections and the order of original claims",
          "[MultiDiameter][MaterialRecovery]")
{
    ExPolygon early = strip(0, 90);
    early.holes.emplace_back(Points{{45, 30}, {45, 70}, {55, 70}, {55, 30}});
    ModelWallPlan plan = material_band({{early}, {strip(10, 120)}},
                                      {{strip(0, 40), strip(100, 110)}, {strip(60, 80)}});
    const auto error = ModelPlanning::coordinate_materials(plan, {});
    INFO((error ? error->message : ""));
    REQUIRE_FALSE(error.has_value());

    const auto &first = plan.regions[0].effective[0];
    const auto &second = plan.regions[1].effective[0];
    CHECK_FALSE(ModelPlanning::geometry_has_overlap(first, second));
    const auto owns = [](const ExPolygons &footprint, int x, int y) {
        return std::any_of(footprint.begin(), footprint.end(), [&](const ExPolygon &p) {
            return p.contains(Point{x, y});
        });
    };
    // An unclaimed overlap goes to the earlier source. A later region's initial
    // projection and an earlier region's projection outside its own slice survive.
    CHECK(owns(first, 43, 50));
    CHECK(owns(second, 70, 50));
    CHECK(owns(first, 105, 50));
    CHECK(owns(second, 115, 50));
    // The hole belongs to the other source, its edge neighbourhood to the first.
    CHECK(owns(second, 50, 50));
    CHECK(owns(first, 50, 20));
}

TEST_CASE("Thin paint transfers only from islands printable on the fine grid",
          "[MultiDiameter][MaterialRecovery]")
{
    const auto rectangle = [](double left, double right) {
        return ExPolygon{Point::new_scale(left, 0.), Point::new_scale(right, 0.),
                         Point::new_scale(right, 1.), Point::new_scale(left, 1.)};
    };
    // Both candidates exceed the minimum area. Only the 0.30 mm island fits the 0.2 mm grid nozzle.
    const ExPolygon sliver = rectangle(0., 0.08);
    const ExPolygon wide = rectangle(1., 1.30);
    const ExPolygon overlap = rectangle(1., 1.05);
    ModelWallPlan plan = material_band({{sliver, wide}, {}}, {{}, {sliver, overlap}});
    auto &donor = plan.regions[0];
    donor.nozzle = {0, 0, 0.8, {0.16, 0.56}};
    donor.candidates.clear();
    auto &receiver = plan.regions[1];
    receiver.nozzle = {1, 1, 0.4, {0.08, 0.32}};
    receiver.candidates = {{0, 0, {0.2, 0.3, 0.1}}, {1, 1, {0.3, 0.4, 0.1}}};

    REQUIRE_FALSE(ModelPlanning::coordinate_materials(plan, {}));
    REQUIRE(plan.dispositions.size() == 1);
    const auto &transfer = plan.dispositions.front();
    CHECK(transfer.kind == ModelDispositionKind::ThinTransfer);
    REQUIRE(transfer.area.size() == 1);
    CHECK(expolygons_match(transfer.area.front(), overlap));
    CHECK(ModelPlanning::geometry_is_covered({sliver}, donor.effective[0]));
    CHECK(ModelPlanning::geometry_is_covered({overlap}, receiver.effective[0]));
    CHECK_FALSE(ModelPlanning::geometry_has_overlap(donor.effective[0], receiver.effective[0]));
}

TEST_CASE("Recovering two nearly coincident Maker Watch slices retains one valid hole",
          "[MultiDiameter][MaterialRecovery]")
{
    // Reduced from the two neighbouring hole boundaries of region 7 at Z 3.700.
    // Subtracting the projected slice from its own source and adding the result
    // back used to attach an extra counter-clockwise hole to the outer ring.
    ExPolygon original{{-3000000, -3000000}, {3000000, -3000000}, {3000000, 3000000}, {-3000000, 3000000}};
    ExPolygon anchor = original;
    original.holes.emplace_back(Points{
        {-17010, -34756}, {0, 0}, {12866, 24369}, {18058, 34184}, {653881, 596049}, {656881, -369197}});
    anchor.holes.emplace_back(Points{
        {-16996, -34727}, {12, 24}, {12460, 23599}, {653810, 596021}, {656802, -331035}});
    REQUIRE(original.is_valid());
    REQUIRE(anchor.is_valid());
    ModelWallPlan plan = material_band({{original}}, {{anchor}});

    const auto error = ModelPlanning::coordinate_materials(plan, {});
    INFO((error ? error->message : ""));
    REQUIRE_FALSE(error.has_value());
    const ExPolygons &result = plan.regions.front().effective.front();
    REQUIRE(result.size() == 1);
    CHECK(result.front().is_valid());
    REQUIRE(result.front().holes.size() == 1);
    CHECK(result.front().contains(Point{-100000, 0}));
    CHECK_FALSE(result.front().contains(Point{350000, 0}));
    CHECK(expolygons_match(plan.regions.front().original.front().front(), original));
}

TEST_CASE("Nearly coincident watch rim projections preserve the material partition",
          "[MultiDiameter][MaterialRecovery][MakerWatch333]")
{
    // Two adjacent Z 8.500 / 8.575 slices, cropped from the watch rim. The
    // two materials have disjoint interiors on each layer. Independent rounded
    // differences and unions used to assign an inverted contour during recovery.
    const ExPolygon rim{{-2626606, -207486}, {-2698126, -150682}, {-2789020, -163996}};
    const ExPolygon rim_anchor{{-2773688, -84608}, {-2789020, -280581}, {-2553634, -280581}};
    const ExPolygon body{{-2553634, 473330}, {-2692577, -155089}, {-2631642, -203486}, {-2553634, -246791}};
    const ExPolygon body_anchor{{-2553634, -178266}, {-2699920, -149078}, {-2690906, -156430}, {-2632365, -202903}};
    ModelWallPlan plan = material_band({{rim}, {body}}, {{rim_anchor}, {body_anchor}});
    plan.regions[1].nozzle.filament_id = 1;

    const auto error = ModelPlanning::coordinate_materials(plan, {});
    INFO((error ? error->message : ""));
    REQUIRE_FALSE(error.has_value());
    const ExPolygons &rim_owner = plan.regions[0].effective[0];
    const ExPolygons &body_owner = plan.regions[1].effective[0];
    REQUIRE(ModelPlanning::valid_footprint(rim_owner));
    REQUIRE(ModelPlanning::valid_footprint(body_owner));
    CHECK_FALSE(ModelPlanning::geometry_has_overlap(rim_owner, body_owner));
    const ExPolygons source = union_ex(ExPolygons{rim, body});
    const ExPolygons result = union_ex(rim_owner, body_owner);
    CHECK(ModelPlanning::geometry_is_covered(source, result));
    CHECK(ModelPlanning::geometry_is_covered(result, source));

    // Both projections reach the lower layer. The two uncovered rim fragments
    // (0.0281 and 0.0017 mm2) and the uncovered body keep their original owners.
    const auto contains = [](const ExPolygons &area, const Point &point) {
        return std::any_of(area.begin(), area.end(), [&](const ExPolygon &p) { return p.contains(point); });
    };
    CHECK(contains(rim_owner, {-2685299, -185194}));
    CHECK(contains(body_owner, {-2643575, -167084}));
    CHECK(contains(rim_owner, {-2675302, -170425}));
    CHECK(contains(rim_owner, {-2782273, -165192}));
    CHECK(contains(body_owner, {-2588129, 161297}));
}

TEST_CASE("Bed anchors preserve later projections and recover active sources without a candidate",
          "[MultiDiameter][MaterialRecovery]")
{
    ModelWallPlan plan = material_band({{strip(0, 30)}, {}}, {{strip(0, 10)}, {strip(40, 50)}});
    plan.grid.bottom_z = 0.;
    plan.grid.print_z = {0.1, 0.2};
    plan.regions[0].candidates = {{0, 1, {0., 0.2, 0.2}}};
    // The second configuration starts above the bed and has no local candidate.
    // Its original material on that layer still needs the recovery pass.
    plan.regions[1].candidates.clear();
    plan.regions[1].active = {false, true};
    const auto error = ModelPlanning::coordinate_materials(plan, {});
    INFO((error ? error->message : ""));
    REQUIRE_FALSE(error.has_value());
    REQUIRE(plan.regions[0].effective[0].size() == 1);
    CHECK(plan.regions[0].effective[0].front().contains(Point{25, 50}));
    CHECK(plan.regions[1].effective[0].empty());
    REQUIRE(plan.regions[1].effective[1].size() == 1);
    CHECK(plan.regions[1].effective[1].front().contains(Point{45, 50}));
}

TEST_CASE("A material anchored on this layer is not claimed twice along a nearly shared edge",
          "[MultiDiameter][MaterialRecovery]")
{
    const ExPolygon lower{{-82486, -70000}, {104001, -70000}, {24001, 22227},
                          {16445, 15234}, {6061, 5617}, {-2486, -2304}};
    const ExPolygon upper{{-1854, -1720}, {5313, 4914}, {16418, 15201},
                          {23842, 22085}, {104001, 100000}, {-82486, 100000}};
    ModelWallPlan plan = material_band({{lower}, {upper}}, {{lower}, {upper}});
    size_t anchor_layer = 1;
    SECTION("The normal band is anchored at its top") {}
    SECTION("The first band is anchored at the bed") {
        plan.grid.bottom_z = 0.;
        plan.grid.print_z = {0.1, 0.2};
        for (auto &region : plan.regions)
            region.candidates = {{0, 1, {0., 0.2, 0.2}}};
        anchor_layer = 0;
    }
    const auto error = ModelPlanning::coordinate_materials(plan, {});
    INFO((error ? error->message : ""));
    REQUIRE_FALSE(error.has_value());
    const auto &first = plan.regions[0].effective[anchor_layer];
    const auto &second = plan.regions[1].effective[anchor_layer];
    REQUIRE(first.size() == 1);
    // Repeating ownership recovery previously attached a separate triangle to
    // the second region even though the first already owned that material.
    CHECK(second.size() == 1);
    CHECK_FALSE(ModelPlanning::geometry_has_overlap(first, second));
    CHECK(first.front().contains(Point{0, -50000}));
    CHECK(second.front().contains(Point{0, 50000}));
}

TEST_CASE("A donor split preserves the printable upper orphan beside an existing wall",
          "[MultiDiameter][MaterialRecovery]")
{
    // Reduced from the neighbour, donor and upper orphan of Maker Watch.
    const ExPolygon neighbour{{-1658214, 2680316}, {-1703047, 2670525}, {-1567811, 2568003}};
    const ExPolygon donor{{-1703047, 2670525}, {-1702867, 2670564}, {-1563735, 2816388},
                          {-1855315, 2816388}, {-1855315, 2624470}};
    const ExPolygon orphan{{-1702882, 2670561}, {-1563735, 2695485},
                           {-1855315, 2816388}, {-1855315, 2624482}};
    ModelWallPlan plan;
    plan.grid.bottom_z = 0.2;
    plan.grid.print_z = {0.35, 0.425};
    plan.regions.resize(2);
    for (size_t i = 0; i < plan.regions.size(); ++i) {
        auto &region = plan.regions[i];
        region.source = {1, i};
        region.nozzle = {unsigned(i), unsigned(i), 0.4, {0.1, 0.32}};
        region.active = {true, true};
    }
    plan.regions[0].effective = {{neighbour}, {}};
    plan.regions[1].effective = {{donor}, {orphan}};
    const LayerBand lower{0, 0, {0.2, 0.35, 0.15}};
    plan.add_wall_patch({1, 0, lower, {neighbour}});
    plan.add_wall_patch({2, 1, lower, {donor}});
    plan.residuals.push_back({1, {1, 1, {0.35, 0.425, 0.075}}, {orphan}, ModelResidualKind::TooThin});

    const auto error = ModelPlanning::recover_model_residuals(plan, {});
    INFO((error ? error->message : ""));
    REQUIRE_FALSE(error.has_value());
    const auto grown = std::find_if(plan.wall_patches().begin(), plan.wall_patches().end(), [](const ModelWallPatch &patch) {
        return patch.region == 1 && patch.band.bottom_layer == 0 && patch.band.top_layer == 1;
    });
    REQUIRE(grown != plan.wall_patches().end());
    CHECK(grown->band.span.height == Approx(0.225));
    const ExPolygons eligible = intersection_ex(ExPolygons{orphan}, ExPolygons{donor});
    CHECK(ModelPlanning::printable_model_core(diff_ex(eligible, grown->area), 0.4).empty());
    CHECK(ModelPlanning::geometry_is_covered(grown->area, eligible));
    for (const auto &patch : plan.wall_patches())
        if (patch.region == 1)
            CHECK_FALSE(ModelPlanning::geometry_has_overlap({neighbour}, patch.area));
}

TEST_CASE("Published wall coverage keeps region ownership across each fine layer",
          "[MultiDiameter][MaterialRecovery]")
{
    using namespace ModelPlanning;
    ModelWallPlan plan;
    plan.stamp = {plan_schema_version, 1, 17};
    plan.evidence.object_id = 5;
    plan.grid.print_z = {0.1, 0.2, 0.3};
    plan.regions.resize(2);
    plan.regions[0].source = {5, 0};
    plan.regions[1].source = {5, 1};

    ExPolygon shell{{0, 0}, {40000, 0}, {40000, 40000}, {0, 40000}};
    shell.holes.emplace_back(Points{{10000, 10000}, {10000, 30000}, {30000, 30000}, {30000, 10000}});
    const ExPolygon side{{40000, 0}, {60000, 0}, {60000, 40000}, {40000, 40000}};
    const ExPolygon island{{15000, 15000}, {25000, 15000}, {25000, 25000}, {15000, 25000}};
    plan.add_wall_patch({1, 0, {0, 1, {0., 0.2, 0.2}}, {shell}});
    plan.add_wall_patch({2, 0, {1, 1, {0.1, 0.2, 0.1}}, {side}});
    plan.add_wall_patch({3, 1, {1, 2, {0.1, 0.3, 0.2}}, {island}});

    REQUIRE(validate_settled_model_geometry(plan).has_value());

    SECTION("The upper and covered cells share ownership while the adjacent patch stays on one layer")
    {
        REQUIRE_FALSE(publish_settled_model_geometry(plan));
        REQUIRE_FALSE(validate_settled_model_geometry(plan));
        const auto &cells = settled_model_geometry(plan);
        REQUIRE_FALSE(publish_settled_model_geometry(plan));
        CHECK(&cells == &settled_model_geometry(plan));
        REQUIRE(cells.size() == 2);
        REQUIRE(cells[0].size() == 3);
        REQUIRE(cells[1].size() == 3);
        REQUIRE(cells[0][0].size() == 1);
        REQUIRE(cells[0][1].size() == 1);
        CHECK(cells[0][0].front().contains(Point{5000, 20000}));
        CHECK_FALSE(cells[0][0].front().contains(Point{50000, 20000}));
        CHECK(cells[0][1].front().contains(Point{50000, 20000}));
        CHECK_FALSE(cells[0][1].front().contains(Point{20000, 20000}));
        CHECK(cells[0][2].empty());
        CHECK(cells[1][0].empty());
        REQUIRE(cells[1][1].size() == 1);
        REQUIRE(cells[1][2].size() == 1);
        CHECK(cells[1][1].front().contains(Point{20000, 20000}));
        CHECK(cells[1][2].front().contains(Point{20000, 20000}));

    }

    SECTION("Consecutive cells reuse only the same contributing patches")
    {
        plan.grid.print_z = {0.1, 0.2, 0.3, 0.4, 0.5, 0.6, 0.7};
        plan.replace_wall_patches({
            {1, 0, {0, 6, {0., 0.7, 0.7}}, {shell}},
            {2, 0, {0, 2, {0., 0.3, 0.3}}, {side}},
            {3, 0, {3, 4, {0.3, 0.5, 0.2}}, {island}},
            {4, 0, {6, 6, {0.6, 0.7, 0.1}}, {side}}
        });
        REQUIRE_FALSE(publish_settled_model_geometry(plan));
        const auto joined = union_ex(ExPolygons{shell, side});
        const auto inset = union_ex(ExPolygons{shell, island});
        const std::vector<ExPolygons> expected{joined, joined, joined, inset, inset, union_ex(ExPolygons{shell}), joined};
        CHECK(settled_model_geometry(plan)[0] == expected);
    }

    SECTION("Consumers reject coverage from a different plan")
    {
        REQUIRE_FALSE(publish_settled_model_geometry(plan));
        SECTION("A new revision cannot reuse the previous coverage") { ++plan.stamp.revision; }
        SECTION("Another object in the same plate cannot reuse the coverage") { ++plan.evidence.object_id; }
        SECTION("A changed Z at the same layer count cannot reuse the coverage") { plan.grid.print_z[1] = 0.21; }
        const auto failure = validate_settled_model_geometry(plan);
        REQUIRE(failure.has_value());
        CHECK(failure->code == PlanErrorCode::StalePlan);
    }

    SECTION("Replacing wall geometry in the same revision invalidates and republishes its coverage")
    {
        REQUIRE_FALSE(publish_settled_model_geometry(plan));
        plan.replace_wall_patches({{4, 0, {0, 0, {0., 0.1, 0.1}}, {side}}});
        REQUIRE(validate_settled_model_geometry(plan).has_value());
        REQUIRE_FALSE(publish_settled_model_geometry(plan));
        const auto &cells = settled_model_geometry(plan);
        REQUIRE(cells[0][0].size() == 1);
        CHECK(cells[0][0].front().contains(Point{50000, 20000}));
        CHECK_FALSE(cells[0][0].front().contains(Point{5000, 20000}));
        CHECK(cells[0][1].empty());
        CHECK(cells[1][1].empty());
        plan.add_wall_patch({5, 1, {0, 0, {0., 0.1, 0.1}}, {island}});
        CHECK(validate_settled_model_geometry(plan).has_value());
    }

    SECTION("Canceling publication leaves a fresh plan unpublished")
    {
        unsigned checkpoints = 0;
        const auto cancel = [&] {
            if (++checkpoints == 3) throw std::runtime_error("canceled");
        };
        REQUIRE_THROWS_AS(publish_settled_model_geometry(plan, cancel), std::runtime_error);
        REQUIRE(validate_settled_model_geometry(plan).has_value());
        REQUIRE_FALSE(publish_settled_model_geometry(plan));
        REQUIRE_FALSE(validate_settled_model_geometry(plan));
    }
}

TEST_CASE("An already filled boundary island is not recorded as unfilled material",
          "[MultiDiameter][MaterialRecovery]")
{
    // The grid-39 Maker Watch difference emitted the three-point wedge between
    // these nearly collinear edges. Its actual unfilled area is zero.
    const ExPolygon eligible{{-1856100, 4081064}, {-2093346, 4145058},
                             {-2126304, 4153948}, {-1856098, 4081062}};
    const ExPolygon carried{{-1856100, 4081064}, {-2126304, 4153948}, {-1856098, 4081062}};
    const ExPolygon owed = strip(0, 10);
    const ExPolygons remaining = ModelPlanning::recovery_remainder({eligible, owed}, {carried});
    REQUIRE(remaining.size() == 1);
    CHECK(expolygons_match(remaining.front(), owed));

    Model model;
    auto *cube = model.add_object();
    cube->add_volume(make_cube(2., 2., 1.));
    cube->add_instance();
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_key_value("multi_nozzle_diameter_mode", new ConfigOptionBool(true));
    config.set_key_value("filament_map", new ConfigOptionInts{1});
    config.set_key_value("printer_model", new ConfigOptionString("Independent Test"));
    config.set_key_value("printer_variant", new ConfigOptionString("0.4"));
    config.set_key_value("multi_diameter_base_variant", new ConfigOptionString("0.4"));
    for (const char *key : {"printer_nozzle_types", "print_nozzle_types", "filament_nozzle_types"})
        config.set_key_value(key, new ConfigOptionStrings{"Direct Drive Standard"});
    for (const char *key : {"printer_extruder_id", "print_extruder_id"})
        config.set_key_value(key, new ConfigOptionInts{1});
    config.set_key_value("filament_diameter_map", new ConfigOptionStrings{"0.4"});
    config.set_key_value("filament_volume_map", new ConfigOptionInts{0});
    // Project the default two-mode motion limits to this one-nozzle test printer.
    config.set_key_value("silent_mode", new ConfigOptionBool(false));
    for (const std::string &key : printer_options_with_variant_2)
        if (auto *limits = dynamic_cast<ConfigOptionVectorBase *>(config.option(key)))
            limits->resize(1);
    config.set("sparse_infill_filament", 1);
    config.set("solid_infill_filament", 1);
    Print print;
    print.set_status_silent();
    print.auto_assign_extruders(cube);
    print.apply(model, config);
    REQUIRE(print.objects().size() == 1);
    const PrintObject &object = *print.objects().front();
    REQUIRE(object.num_printing_regions() == 1);

    ModelWallPlan plan;
    plan.stamp = {plan_schema_version, 1, 17};
    plan.evidence.object_id = object.id().id;
    plan.grid.print_z = {0.2};
    auto &region = plan.regions.emplace_back();
    region.source = {object.id().id, 0};
    region.nozzle = {0, 0, 0.4, {0.08, 0.32}};
    region.active = {true};
    const ExPolygon shell{{-2200000, 4000000}, {-1800000, 4000000},
                          {-1800000, 4200000}, {-2200000, 4200000}};
    region.effective = {{shell}};
    const LayerBand band{0, 0, {0., 0.2, 0.2}};
    plan.add_wall_patch({1, 0, band, {shell}});
    auto &wall = plan.walls.emplace_back();
    wall.patch_id = 1;
    wall.fill_surfaces.surfaces.emplace_back(stInternal, carried);
    plan.fine_surfaces.resize(1);
    auto &fine = plan.fine_surfaces.front().emplace_back();
    fine.surfaces.surfaces.emplace_back(stInternal, eligible);
    REQUIRE_FALSE(ModelPlanning::publish_settled_model_geometry(plan));
    const auto error = ModelPlanning::plan_model_infill(object, plan, {});
    INFO((error ? error->message : ""));
    REQUIRE_FALSE(error.has_value());
    REQUIRE(plan.fill_bands.size() == 1);
    CHECK(plan.fill_suppressions.empty());
}

TEST_CASE("A fill partition preserves native role boundaries and detects missing material",
          "[MultiDiameter][MaterialRecovery][FillPartition]")
{
    const ExPolygon shell{{0, 0}, {100000, 0}, {100000, 100000}, {0, 100000}};
    // Same area as one 17.5-square-coordinate remnant at the Maker Watch
    // safety edge, but physically separate from every emitted fill surface.
    const ExPolygon island{{101000, 40000}, {101007, 40000}, {101000, 40005}};
    ExPolygons demand{shell}, solid{shell};
    std::vector<Surface> emitted{Surface(stInternalSolid, shell)};
    bool mixed = false;
    bool missing = false;
    SECTION("Every part of the solid demand has a surface") {
        demand.push_back(island);
        solid.push_back(island);
        emitted.emplace_back(stInternalSolid, island);
    }
    SECTION("A sub-bead disconnected solid gap is accounted for as an omission") {
        demand.push_back(island);
        solid.push_back(island);
    }
    SECTION("A sub-bead hole in the solid core is allowed") {
        emitted.front().expolygon.holes.emplace_back(Points{{40000, 40000}, {40000, 40050},
                                                           {40050, 40050}, {40050, 40000}});
    }
    SECTION("A mixed band may omit a sub-bead sparse tip") {
        mixed = true;
        demand.push_back(island);
    }
    SECTION("A mixed band cannot omit a printable sparse island") {
        mixed = true;
        demand.emplace_back(Points{{110000, 0}, {210000, 0}, {210000, 100000}, {110000, 100000}});
        missing = true;
    }
    SECTION("The native cut reserves the solid at a sparse, solid and bridge junction") {
        // A 1 mm square from Maker Watch band 432. The three independently
        // emitted surfaces meet the outer contour at the solid reservation.
        // Expanding the shortened surfaces leaves a 17.5-square-coordinate tip.
        mixed = true;
        demand = {ExPolygon{{50000, 50000}, {12129, 50000}, {9838, 25618}, {-5093, -13254},
                            {-13002, -24957}, {-39643, -50000}, {50000, -50000}}};
        solid = {ExPolygon{{50000, 50000}, {12129, 50000}, {9838, 25618}, {5799, 15102},
                           {12107, 12136}, {-5, -8}, {-5093, -13254}, {-13002, -24957},
                           {-39643, -50000}, {50000, -50000}}};
        emitted.clear();
        emitted.emplace_back(stInternalBridge,
            ExPolygon{{50000, 50000}, {49883, 50000}, {-13, -31}, {-4424, -11515},
                      {-4425, -11516}, {-5093, -13255}, {-13002, -24958},
                      {-39643, -50000}, {50000, -50000}});
        emitted.emplace_back(stInternalSolid,
            ExPolygon{{49869, 50000}, {12129, 50000}, {9838, 25618}, {5799, 15102}, {12107, 12136}});
        emitted.emplace_back(stInternal, ExPolygon{{12090, 12133}, {5795, 15093}, {4, 16}});
    }

    ModelWallPlan plan;
    plan.stamp = {plan_schema_version, 1, 17};
    plan.evidence.object_id = 5;
    plan.grid.print_z = {0.16};
    auto &region = plan.regions.emplace_back();
    region.source = {5, 0};
    region.nozzle = {0, 0, 0.4, {0.08, 0.32}};
    region.config.solid_infill_filament.value = 1;
    region.config.sparse_infill_filament.value = 1;
    region.config.sparse_infill_density.value = 15.;
    plan.fine_surfaces.resize(1);
    plan.fine_surfaces.front().resize(1);
    const LayerBand band{0, 0, {0., 0.16, 0.16}};
    plan.add_wall_patch({1, 0, band, demand});
    REQUIRE_FALSE(ModelPlanning::publish_settled_model_geometry(plan));

    auto &domain = plan.fill_bands.emplace_back();
    domain.id = 2;
    domain.region = 0;
    domain.wall_patch_id = 1;
    domain.band = band;
    domain.nozzle = region.nozzle;
    domain.includes_solid = true;
    domain.includes_sparse = mixed;
    domain.area = demand;
    domain.solid_required = solid;
    for (const Surface &surface : emitted) {
        auto &patch = plan.fill_patches.emplace_back();
        patch.id = domain.id + plan.fill_patches.size();
        patch.fill_band_id = domain.id;
        patch.wall_patch_id = domain.wall_patch_id;
        patch.region = domain.region;
        patch.band = band;
        patch.nozzle = domain.nozzle;
        patch.bed_contact = true;
        patch.surface = surface;
        patch.surface.thickness = band.span.height;
    }

    const auto error = ModelPlanning::validate_model_fill_plan(plan, {});
    INFO((error ? error->message : ""));
    if (missing) {
        REQUIRE(error.has_value());
        CHECK(error->code == PlanErrorCode::ObjectGeometryConflict);
        CHECK(error->task_id == domain.id);
    } else {
        CHECK_FALSE(error.has_value());
    }
}

TEST_CASE("Mixed fill classification preserves settled islands",
          "[MultiDiameter][FillPartition][19332]")
{
    Model model;
    auto *cube = model.add_object();
    cube->add_volume(make_cube(2., 2., 1.));
    cube->add_instance();
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set("top_shell_layers", 0);
    Print print;
    print.set_status_silent();
    print.auto_assign_extruders(cube);
    print.apply(model, config);
    REQUIRE(print.objects().size() == 1);

    ModelWallPlan plan;
    plan.grid.print_z = {0.2};
    plan.regions.emplace_back().source = {1, 0};
    plan.fine_surfaces.resize(1);
    plan.fine_surfaces.front().resize(1);

    ModelFillBand band;
    band.region = 0;
    band.band = {0, 0, {0., 0.2, 0.2}};
    band.includes_solid = band.includes_sparse = true;

    SECTION("A slanted solid tip keeps its coverage") {
        // Six translated vertices from #19332 at Z=63. A second intersection
        // moves the settled tip from (-49509, 3533) to (-43241, 3086).
        const auto footprint = [](int x, int y) {
            return ExPolygon{{0, 0}, {-26004, 1856}, {-39364, 41772}, {-42141, 31308}, {-32437, 2315}, {x, y}};
        };
        band.area = {footprint(-52338, 3735)};
        band.solid_required = {footprint(-49509, 3533)};
        REQUIRE(ModelPlanning::geometry_is_covered(band.solid_required, band.area));
        const auto output = ModelPlanning::collect_band_surfaces(*print.objects().front(), plan, band);
        CHECK(ModelPlanning::solid_fill_is_covered(band.solid_required, output, {}));
        CHECK_FALSE(ModelPlanning::solid_fill_is_covered(band.solid_required, {}, {footprint(-43241, 3086)}));
    }

    SECTION("A recovery island with no solid demand stays sparse") {
        // #19332 at Z=83.7. The whole island disappears in a self-intersection.
        band.area = {ExPolygon{{2091116, -1342841}, {2091118, -1342834}, {2091117, -1342837}, {2091107, -1342876}}};
        REQUIRE(ModelPlanning::valid_footprint(band.area));
        const auto output = ModelPlanning::collect_band_surfaces(*print.objects().front(), plan, band);
        REQUIRE(output.surfaces.size() == 1);
        CHECK(output.surfaces.front().surface_type == stInternal);
        CHECK(output.surfaces.front().expolygon == band.area.front());
    }
}
TEST_CASE("A fully consumed bridge island leaves no second clearance in solid infill",
          "[MultiDiameter][FillPartition][Bridge]")
{
    Model model;
    auto *cube = model.add_object();
    cube->add_volume(make_cube(2., 2., 1.));
    cube->add_instance();
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set("top_shell_layers", 0);
    Print print;
    print.set_status_silent();
    print.auto_assign_extruders(cube);
    print.apply(model, config);
    REQUIRE(print.objects().size() == 1);

    ModelWallPlan plan;
    plan.grid.print_z = {0.2};
    plan.regions.emplace_back().source = {1, 0};
    plan.fine_surfaces.resize(1);
    auto &surfaces = plan.fine_surfaces.front().emplace_back().surfaces.surfaces;
    // The native clearance of the bridge ending at 80 consumes an adjacent
    // narrow bridge. A separate bridge at the same lower angle survives.
    surfaces.emplace_back(stBottomBridge, strip(0, 80));
    surfaces.back().bridge_angle = 1.;
    int solid_start = 0;
    SECTION("A single safety edge already covers the solid demand") {
        surfaces.emplace_back(stBottomBridge, strip(80, 85));
        surfaces.back().bridge_angle = 0.5;
        solid_start = 95; // Preserve the native cut and its existing paths.
    }
    SECTION("Two consumed bridges would take an extra clearance from solid infill") {
        surfaces.emplace_back(stBottomBridge, strip(80, 88));
        surfaces.back().bridge_angle = 0.75;
        surfaces.emplace_back(stBottomBridge, strip(88, 96));
        surfaces.back().bridge_angle = 0.5;
        solid_start = 96; // Solid fills its original extent beside both consumed strips.
    }
    surfaces.emplace_back(stBottomBridge, strip(140, 170));
    surfaces.back().bridge_angle = 0.5;

    ModelFillBand band;
    band.region = 0;
    band.band = {0, 0, {0., 0.2, 0.2}};
    band.includes_solid = true;
    band.area = band.solid_required = {strip(0, 200)};
    const auto output = ModelPlanning::collect_band_surfaces(*print.objects().front(), plan, band);
    ExPolygons bridges, solid;
    for (const Surface &surface : output.surfaces) {
        REQUIRE((surface.surface_type == stBottomBridge || surface.surface_type == stInternalSolid));
        (surface.is_bridge() ? bridges : solid).push_back(surface.expolygon);
    }
    REQUIRE(bridges.size() == 2);
    CHECK(expolygons_match(bridges[0], strip(0, 80)));
    CHECK(expolygons_match(bridges[1], strip(140, 170)));
    REQUIRE(solid.size() == 2);
    const ExPolygons expected{strip(solid_start, 130), strip(180, 200)};
    CHECK(diff_ex(expected, solid).empty());
    CHECK(diff_ex(solid, expected).empty());
}

TEST_CASE("A bottom bridge uses the deposited wall at the floor of its final band",
          "[MultiDiameter][Bridge]")
{
    Model model;
    auto *cube = model.add_object();
    cube->add_volume(make_cube(2., 2., 1.));
    cube->add_instance();
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set("top_shell_layers", 0);
    config.set("solid_infill_filament", 1);
    config.set_key_value("filament_map", new ConfigOptionInts{1});
    Print print;
    print.set_status_silent();
    print.auto_assign_extruders(cube);
    print.apply(model, config);
    REQUIRE(print.objects().size() == 1);

    ModelWallPlan plan;
    plan.grid.print_z = {0.15, 0.225, 0.30};
    auto &region = plan.regions.emplace_back();
    region.source = {1, 0};
    region.nozzle.filament_id = 0;
    ModelFillBand band;
    band.region = 0;
    band.band = {1, 2, {0.15, 0.30, 0.15}};
    band.nozzle = region.nozzle;
    band.includes_solid = true;
    const ExPolygon island{{0, -5000}, {40000, -5000}, {40000, 5000}, {0, 5000}};
    band.area = band.solid_required = {island};

    LayerBand lower{0, 0, {0., 0.15, 0.15}};
    Point end{50000, 0};
    bool travel = false;
    SurfaceType source_type = stBottomBridge;
    SurfaceType expected = stBottomBridge;
    SECTION("A full same-material wall replaces the fine-grid bridge") { expected = stInternalSolid; }
    SECTION("A wall reaching only one end leaves the original bridge") { end = Point{0, 0}; }
    SECTION("A future thick wall crosses the floor without having deposited there") {
        lower = {0, 1, {0., 0.225, 0.225}};
    }
    SECTION("A wall within the floor Z tolerance still supports the bridge") {
        lower.span.top_z += EPSILON * 0.5;
        expected = stInternalSolid;
    }
    SECTION("A wall just outside the floor Z tolerance cannot support the bridge") {
        lower.span.top_z += EPSILON * 2.;
    }
    SECTION("A second material keeps the interface bridge") { region.nozzle.filament_id = 1; }
    SECTION("A non-extruding move below the whole island cannot be a floor") { travel = true; }
    SECTION("An internal bridge retains the native role over infill") { source_type = expected = stInternalBridge; }
    SECTION("A travel underneath ordinary solid demand exposes a bridge") {
        source_type = stInternalSolid;
        travel = true;
    }

    plan.add_wall_patch({1, 0, lower, {island}});
    auto &wall = plan.walls.emplace_back();
    wall.patch_id = 1;
    ExtrusionPath path(erPerimeter, 0.06, 0.42f, 0.15f, travel);
    path.polyline.points = {Point{-10000, 0}, end};
    wall.perimeters.append(path);
    plan.fine_surfaces.resize(1);
    plan.fine_surfaces[0].resize(3);
    Surface fine_bridge(source_type, island);
    fine_bridge.bridge_angle = 0.75;
    plan.fine_surfaces[0][2].surfaces.surfaces.push_back(fine_bridge);

    ModelPlanning::FillSurfaceCache cache(plan, {});
    // Warm the same Z with a different material. Only the actual filament's
    // deposited wall can discharge a bottom bridge on the second query.
    auto alternate = band;
    alternate.nozzle.filament_id = band.nozzle.filament_id + 3;
    ModelPlanning::collect_band_surfaces(*print.objects().front(), plan, alternate, {}, cache);
    const SurfaceCollection surfaces = ModelPlanning::collect_band_surfaces(*print.objects().front(), plan, band, {}, cache);
    REQUIRE(surfaces.surfaces.size() == 1);
    const auto &result = surfaces.surfaces.front();
    CHECK(result.surface_type == expected);
    if (source_type != stInternalSolid)
        CHECK(result.bridge_angle == (expected == stInternalSolid ? -1. : fine_bridge.bridge_angle));
    CHECK(expolygons_match(result.expolygon, island));
    CHECK(result.thickness == Approx(0.15));
    CHECK(result.thickness_layers == 2);
}

TEST_CASE("A short overhang fragment completes its closed Arachne wall with native flow",
          "[MultiDiameter][Geometry]")
{
    // The two-point overhang cut from the Maker Watch external wall at Z 10.150.
    const Point b{-1771809, -310729};
    const Point a{-1771802, -310726};
    const Flow flow{0.21f, 0.075f, 0.2f};
    const auto fragment = [](const Point &first, const Point &last, coord_t width = 19390) {
        ThickPolyline line;
        line.points = {first, last};
        line.width = {double(width), double(width)};
        return line;
    };
    const auto native = [&](const ThickPolyline &line) {
        return thick_polyline_to_multi_path(line, erOverhangPerimeter, flow, scaled<float>(0.05),
                                            float(SCALED_EPSILON), 5., 2);
    };
    const ThickPolyline short_cut = fragment(b, a);
    REQUIRE(short_cut.length() < SCALED_EPSILON);
    CHECK(native(short_cut).paths.empty());

    const auto kept = closed_wall_fragment_to_path(short_cut, erOverhangPerimeter, flow, 2, 5.);
    REQUIRE(kept.paths.size() == 1);
    const ExtrusionPath &path = kept.paths.front();
    CHECK(path.polyline.points == short_cut.points);
    CHECK(path.role() == erOverhangPerimeter);
    CHECK(path.overhang_degree == 5.);
    CHECK(path.perimeter_index == 2);

    const auto reference = native(fragment(b, Point{b.x() + 100, b.y()}));
    REQUIRE(reference.paths.size() == 1);
    CHECK(path.width == reference.paths.front().width);
    CHECK(path.height == reference.paths.front().height);
    CHECK(path.mm3_per_mm == reference.paths.front().mm3_per_mm);
    CHECK(closed_wall_fragment_to_path(fragment(a, a), erOverhangPerimeter, flow, 2, 5.).paths.empty());
    CHECK(closed_wall_fragment_to_path(fragment(b, a, 0), erOverhangPerimeter, flow, 2, 5.).paths.empty());

    // With no recorded B-to-A clip, the two supported sides stay distinct.
    const auto before = closed_wall_fragment_to_path(fragment(Point{-1770273, -310153}, a),
                                                     erExternalPerimeter, flow, 0, 0.);
    const auto after = closed_wall_fragment_to_path(fragment(b, Point{-1803778, -322713}),
                                                    erExternalPerimeter, flow, 0, 0.);
    REQUIRE(before.paths.size() == 1);
    REQUIRE(after.paths.size() == 1);
    CHECK(before.paths.front().last_point() == a);
    CHECK(after.paths.front().first_point() == b);
    CHECK(before.paths.front().last_point() != after.paths.front().first_point());
}


TEST_CASE("The supported and overhanging portions of a closed Arachne wall meet exactly",
          "[MultiDiameter][Geometry]")
{
    // A slanted wall crosses a nearly parallel edge of the lower layer. The notch
    // on the far left is outside the wall's bounds but affects integer clipping.
    const ExPolygon wall{{-140000, -130000}, {160000, 150000}, {-20000, 350000}, {-320000, 70000}};
    const ExPolygons lower{ExPolygon{{-669794, -450000}, {-262580, -450000}, {-262580, -201346},
        {230000, 280566}, {280000, 530000}, {-669794, 510000}, {-669794, 133436},
        {-739794, 133436}, {-739794, 83436}, {-669794, 83436}}};
    PrintConfig print;
    PrintRegionConfig region;
    PrintObjectConfig object;
    print.resolution.value = 0.001;
    region.wall_loops.value = 1;
    region.overhang_speed_classic.value = false;
    region.detect_overhang_wall.value = true;
    object.wall_generator.value = PerimeterGeneratorType::Arachne;
    SurfaceCollection source, fill;
    source.set(ExPolygons{wall}, stInternal);
    const LayerRegionPtrs regions;
    ExtrusionEntityCollection walls, gaps;
    ExPolygons no_overlap;
    std::vector<LoopNode> nodes;
    PerimeterGenerator generator(&source, &regions, 0.16, 0.26, Flow(0.42f, 0.16f, 0.4f),
                                 &region, &object, &print, false, &walls, &gaps, &fill, &no_overlap, &nodes);
    generator.layer_id = 3;
    generator.bed_contact_override = false;
    generator.nozzle_diameter_override = 0.4;
    generator.lower_slices = &lower;
    generator.process_arachne(true);

    const auto output = walls.flatten();
    REQUIRE(output.entities.size() == 1);
    const auto *loop = dynamic_cast<const ExtrusionLoop *>(output.entities.front());
    REQUIRE(loop != nullptr);
    REQUIRE(loop->paths.size() > 1);
    bool supported = false, overhanging = false;
    for (size_t i = 0; i < loop->paths.size(); ++i) {
        const ExtrusionPath &part = loop->paths[i];
        CHECK(part.last_point() == loop->paths[(i + 1) % loop->paths.size()].first_point());
        supported |= part.role() == erExternalPerimeter;
        overhanging |= part.role() == erOverhangPerimeter;
    }
    CHECK(supported);
    CHECK(overhanging);
}
