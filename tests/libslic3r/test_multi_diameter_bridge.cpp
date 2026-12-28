#include <catch2/catch.hpp>

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/Fill/FillRectilinear.hpp"
#include "libslic3r/MultiDiameterModel.hpp"
#include "libslic3r/Surface.hpp"

using namespace Slic3r;

TEST_CASE("A solid fill requires a path only when the island admits its bead",
          "[MultiDiameter][Fill]")
{
    using MultiDiameter::ModelPlanning::solid_island_admits_bead;
    // Self-touching island from the union of 219 fill surfaces at Z 7 mm.
    const ExPolygon sliver{{-1550972, 3377028}, {-1550865, 3380342}, {-1551005, 3382483},
                           {-1551005, 3382487}, {-1551206, 3383709}, {-1551214, 3383772},
                           {-1551207, 3383711}, {-1551005, 3382483}, {-1550865, 3380338},
                           {-1550972, 3377015}, {-1550936, 3376452}};
    const double spacing = 0.35;
    REQUIRE_FALSE(offset_ex(ExPolygons {sliver}, -float(scale_(0.5 * spacing))).empty());
    CHECK_FALSE(solid_island_admits_bead(sliver, spacing));
    const ExPolygon square{{0, 0}, {40000, 0}, {40000, 40000}, {0, 40000}};
    CHECK(solid_island_admits_bead(square, spacing));
    const ExPolygon narrow{{0, 0}, {200000, 0}, {200000, 30000}, {0, 30000}};
    CHECK_FALSE(solid_island_admits_bead(narrow, spacing));

    // Reduced folded bridge at Z 74.74 mm. Its 0.4 mm inset lies outside the
    // source, while a smaller bead has a genuine interior in the same polygon.
    const ExPolygon folded{{5152219, -578003}, {5206328, -522461}, {5210197, -516022},
                           {5206328, -522461}, {5140850, -585050}, {5276897, -956581}};
    REQUIRE_FALSE(offset_ex(ExPolygons {folded}, -float(scale_(0.2))).empty());
    CHECK_FALSE(solid_island_admits_bead(folded, 0.4));
    CHECK(solid_island_admits_bead(folded, 0.1));
}

TEST_CASE("A missing rectilinear bridge can retry the native grid on just its island",
          "[MultiDiameter][Bridge]")
{
    // The red Support part of the watch, Z 2.575 mm. Its prescribed 50-degree
    // bridge fits a bead, but the normal grid misses the inner contour.
    const ExPolygon island{{741968, 1386350}, {750742, 1399597}, {750720, 1400437},
                           {678488, 1468452}, {661837, 1450767}, {651914, 1428576},
                           {605882, 1449161}, {598957, 1451850}, {670057, 1420485},
                           {670533, 1420261}, {736631, 1387057}, {741884, 1386290}};
    Surface surface(stBottomBridge, island);
    surface.bridge_angle = 50. * PI / 180.;
    surface.thickness = 0.15f;
    surface.thickness_layers = 2;

    PrintConfig print;
    PrintObjectConfig object;
    PrintRegionConfig region;
    region.ai_infill.value = false;
    FillParams params;
    params.config = &region;
    params.pattern = ipRectilinear;
    params.flow = Flow(0.42f, 0.15f, 0.4f);
    params.density = 1.;
    params.dont_adjust = true;
    params.layer_height = surface.thickness;
    params.extrusion_role = erBridgeInfill;

    FillRectilinear fill;
    fill.set_bounding_box(BoundingBox({-2500000, -2500000}, {2500000, 2500000}));
    fill.angle = float(PI / 4.);
    fill.z = 2.575;
    fill.layer_id = 33;
    fill.spacing = params.flow.spacing();
    fill.overlap = 0.;
    fill.link_max_length = 0;
    fill.rotate_angle = true;
    fill.print_object_config = &object;
    fill.print_config = &print;

    SECTION("A translated grid generates the original bridge direction, width and spacing")
    {
        REQUIRE(fill.fill_surface(&surface, params).empty());
        const coord_t phase = fill.centered_bridge_phase(surface, params);
        REQUIRE(phase != 0);
        FillParams retry = params;
        retry.horiz_move = phase;
        const Polylines paths = fill.fill_surface(&surface, retry);
        REQUIRE(paths.size() == 1);
        REQUIRE(paths.front().points.size() == 2);
        // Native replay with the original angle and only the phase changed.
        const Point first{694491, 1450720}, last{670672, 1422333};
        const auto close = [](const Point &a, const Point &b) {
            return (a.cast<double>() - b.cast<double>()).norm() <= 2.;
        };
        CHECK(((close(paths.front().first_point(), first) && close(paths.front().last_point(), last)) ||
               (close(paths.front().first_point(), last) && close(paths.front().last_point(), first))));
        CHECK(fill.spacing == Approx(params.flow.spacing()));
        CHECK(params.horiz_move == 0);
        CHECK(fill.fill_surface(&surface, params).empty());
    }

    SECTION("An internal monotonic bridge keeps its pattern and retries the same line grid")
    {
        surface.surface_type = stInternalBridge;
        params.pattern = ipMonotonic;
        FillMonotonic monotonic;
        monotonic.set_bounding_box(BoundingBox({-2500000, -2500000}, {2500000, 2500000}));
        monotonic.angle = fill.angle;
        monotonic.z = fill.z;
        monotonic.layer_id = fill.layer_id;
        monotonic.spacing = fill.spacing;
        monotonic.rotate_angle = true;
        monotonic.print_object_config = &object;
        monotonic.print_config = &print;
        REQUIRE(monotonic.fill_surface(&surface, params).empty());
        params.horiz_move = monotonic.centered_bridge_phase(surface, params);
        REQUIRE(params.horiz_move != 0);
        const Polylines retry = monotonic.fill_surface(&surface, params);
        REQUIRE(retry.size() == 1);
        CHECK(monotonic.spacing == Approx(params.flow.spacing()));
    }

    SECTION("The thin watch bridge can retry its positive inner contour at the prescribed angle")
    {
        // Maker Watch 0.12 mm, Z=10.48. The native size filter drops the small
        // positive core before either ordinary scan can place a line in it.
        surface.expolygon = ExPolygon{{-1068779, 2842496}, {-1068786, 2842498}, {-1066976, 2849254},
            {-1066982, 2849255}, {-1069085, 2841646}, {-1119918, 2855691}, {-1122928, 2850390},
            {-1118928, 2846537}, {-1075081, 2819035}, {-1075080, 2819035}};
        surface.bridge_angle = PI / 2.;
        surface.thickness = 0.06f;
        surface.thickness_layers = 1;
        params.flow = Flow(0.21f, 0.06f, 0.2f);
        params.layer_height = surface.thickness;
        params.pattern = ipMonotonic;
        FillMonotonic monotonic;
        monotonic.set_bounding_box(BoundingBox({-5000000, -5000000}, {5000000, 5000000}));
        monotonic.angle = fill.angle;
        monotonic.z = 10.48;
        monotonic.layer_id = 173;
        monotonic.spacing = params.flow.spacing();
        monotonic.overlap = 0.;
        monotonic.rotate_angle = true;
        monotonic.print_object_config = &object;
        monotonic.print_config = &print;
        REQUIRE(monotonic.fill_surface(&surface, params).empty());
        CHECK_FALSE(monotonic.centered_bridge_shift(surface, params).has_value());
        params.retain_narrow_bridge_core = true;
        const auto shift = monotonic.centered_bridge_shift(surface, params);
        REQUIRE(shift.has_value());
        params.horiz_move = *shift;
        const Polylines lines = monotonic.fill_surface(&surface, params);
        REQUIRE(lines.size() == 1);
        REQUIRE(lines.front().points.size() == 2);
        const Point a = lines.front().first_point(), b = lines.front().last_point();
        CHECK(std::abs(a.x() - (-1081506)) <= 2);
        CHECK(std::abs(b.x() - (-1081506)) <= 2);
        CHECK(std::abs(std::min(a.y(), b.y()) - 2824227) <= 2);
        CHECK(std::abs(std::max(a.y(), b.y()) - 2844056) <= 2);
        CHECK(monotonic.spacing == Approx(params.flow.spacing()));

        // Moving the grid origin onto that same line leaves a valid zero shift.
        monotonic.set_bounding_box(BoundingBox({-5000000 - *shift, -5000000}, {5000000 - *shift, 5000000}));
        params.horiz_move = 0;
        const auto aligned = monotonic.centered_bridge_shift(surface, params);
        REQUIRE(aligned.has_value());
        CHECK(*aligned == 0);
        CHECK(monotonic.fill_surface(&surface, params).size() == 1);
    }

    SECTION("Existing native paths retain their point order and coordinates")
    {
        surface.expolygon = ExPolygon{{0, 0}, {600000, 0}, {600000, 300000}, {0, 300000}};
        const Polylines original = fill.fill_surface(&surface, params);
        REQUIRE_FALSE(original.empty());
        fill.centered_bridge_phase(surface, params);
        const Polylines repeated = fill.fill_surface(&surface, params);
        REQUIRE(repeated.size() == original.size());
        for (size_t i = 0; i < original.size(); ++i)
            CHECK(repeated[i].points == original[i].points);
    }

    SECTION("An 80 percent bridge centers an existing scanline inside the island")
    {
        // At this density the native generator enumerates only its first line.
        // The nearer line of the infinite grid would lie beyond the last index.
        surface.expolygon = ExPolygon{{-100000, 6500}, {100000, 6500}, {100000, 47400}, {-100000, 47400}};
        surface.bridge_angle = 0.;
        params.density = 0.8f;
        REQUIRE(fill.fill_surface(&surface, params).empty());
        const coord_t phase = fill.centered_bridge_phase(surface, params);
        REQUIRE(phase > 0);
        FillParams retry = params;
        retry.horiz_move = phase;
        const Polylines paths = fill.fill_surface(&surface, retry);
        REQUIRE(paths.size() == 1);
        REQUIRE(paths.front().points.size() == 2);
        CHECK(std::abs(paths.front().first_point().y() - 26950) <= 2);
        CHECK(std::abs(paths.front().last_point().y() - 26950) <= 2);
        CHECK(fill.spacing == Approx(params.flow.spacing()));
        CHECK(retry.density == params.density);

        const ExPolygon left{{-110000, 20000}, {-80000, 20000}, {-80000, 35000}, {-110000, 35000}};
        const ExPolygon right{{80000, 20000}, {110000, 20000}, {110000, 35000}, {80000, 35000}};
        CHECK(MultiDiameter::ModelPlanning::bridge_ends_supported(paths, retry.flow.width(), {left, right}));
        CHECK_FALSE(MultiDiameter::ModelPlanning::bridge_ends_supported(paths, retry.flow.width(), {left}));
    }

    SECTION("An island with no printable inner contour has no retry phase")
    {
        surface.expolygon = ExPolygon{{0, 0}, {200000, 0}, {200000, 1000}, {0, 1000}};
        REQUIRE(fill.fill_surface(&surface, params).empty());
        CHECK(fill.centered_bridge_phase(surface, params) == 0);
        params.retain_narrow_bridge_core = true;
        CHECK_FALSE(fill.centered_bridge_shift(surface, params).has_value());
        CHECK(fill.fill_surface(&surface, params).empty());
    }

    SECTION("A different pattern or a non-bridge surface keeps its native phase")
    {
        params.pattern = ipGrid;
        CHECK(fill.centered_bridge_phase(surface, params) == 0);
        params.pattern = ipRectilinear;
        params.dont_adjust = false;
        CHECK(fill.centered_bridge_phase(surface, params) == 0);
        params.dont_adjust = true;
        surface.surface_type = stInternalSolid;
        CHECK(fill.centered_bridge_phase(surface, params) == 0);
    }
}

TEST_CASE("A narrow bridge needs room for its full bead in its own material",
          "[MultiDiameter][Bridge]")
{
    using MultiDiameter::ModelPlanning::bridge_fits_material;
    // The centerline fits all three examples. A 0.2 mm bead extends another
    // 0.1 mm to either side and past each end of the line.
    const Polylines bridge{Polyline{{0, 0}, {50000, 0}}};
    const double width_mm = 0.2;
    const ExPolygon material{{-15000, -15000}, {65000, -15000}, {65000, 15000}, {-15000, 15000}};
    CHECK(bridge_fits_material(bridge, width_mm, {material}));

    const ExPolygon color_boundary{{-5000, -15000}, {65000, -15000}, {65000, 15000}, {-5000, 15000}};
    CHECK_FALSE(bridge_fits_material(bridge, width_mm, {color_boundary}));

    ExPolygon with_hole = material;
    with_hole.holes.emplace_back(Points{{20000, 5000}, {20000, 12000}, {30000, 12000}, {30000, 5000}});
    CHECK_FALSE(bridge_fits_material(bridge, width_mm, {with_hole}));
}

TEST_CASE("Every bridge line needs physical contact at both ends before publication",
          "[MultiDiameter][Bridge]")
{
    using MultiDiameter::ModelPlanning::bridge_ends_supported;
    const Polylines bridge{Polyline{{0, 0}, {50000, 0}}};
    const double width_mm = 0.2; // The end caps reach 10000 coordinate units.
    const ExPolygon left{{-20000, 5000}, {10000, 5000}, {10000, 15000}, {-20000, 15000}};
    const ExPolygon right{{40000, 5000}, {65000, 5000}, {65000, 15000}, {40000, 15000}};

    SECTION("Extrusion width reaches two banks even with both center points in air")
    {
        CHECK(bridge_ends_supported(bridge, width_mm, {left, right}));
        CHECK_FALSE(bridge_ends_supported(bridge, width_mm, {left}));
        CHECK_FALSE(bridge_ends_supported(bridge, width_mm, {right}));
        CHECK_FALSE(bridge_ends_supported(bridge, width_mm, {}));
        CHECK_FALSE(bridge_ends_supported({}, width_mm, {left, right}));
    }

    SECTION("An unsupported second path cannot borrow the supported path's endpoints")
    {
        Polylines spans = bridge;
        spans.emplace_back(Point{0, 0}, Point{90000, 0});
        CHECK_FALSE(bridge_ends_supported(spans, width_mm, {left, right}));
    }

    SECTION("An empty hole and a tangent provide no positive contact area")
    {
        ExPolygon surround{{-40000, -40000}, {90000, -40000}, {90000, 40000}, {-40000, 40000}};
        surround.holes.emplace_back(Points{{-20000, -21000}, {-20000, 21000}, {70000, 21000}, {70000, -21000}});
        CHECK_FALSE(bridge_ends_supported(bridge, width_mm, {surround}));
        const ExPolygon tangent{{-20000, 10000}, {70000, 10000}, {70000, 20000}, {-20000, 20000}};
        CHECK_FALSE(bridge_ends_supported(bridge, width_mm, {tangent}));
    }
}

TEST_CASE("A missing bridge needs no second bead only where its material already printed a wall",
          "[MultiDiameter][Bridge]")
{
    using namespace MultiDiameter;
    const double spacing = 0.4;
    const ExPolygon island{{0, 0}, {200000, 0}, {200000, 100000}, {0, 100000}};
    REQUIRE(ModelPlanning::solid_island_admits_bead(island, spacing));
    ModelWallPlan plan;
    plan.grid.print_z = {0.2, 0.3, 0.4};
    plan.regions.resize(2);
    plan.regions[0].source = {1, 0};
    plan.regions[1].source = {1, 1};
    plan.regions[0].nozzle = plan.regions[1].nozzle = {2, 1, 0.4, {0.08, 0.32}};
    ModelFillPatch bridge;
    bridge.region = 0;
    bridge.nozzle = plan.regions[0].nozzle;
    bridge.surface = Surface(stBottomBridge, island);
    bridge.band = {1, 2, {0.2, 0.4, 0.2}};

    LayerBand wall_band = bridge.band;
    coord_t center_y = 50000;
    bool deposited = true, travel = false, thin_fill = false, consumed = false;
    SECTION("The same filament in another region leaves two sub-width strips") { consumed = true; }
    SECTION("A deposited thin fill from the wall generator also occupies the slab") { thin_fill = consumed = true; }
    SECTION("A wall on one side leaves room for a full bridge bead") { center_y = 10000; }
    SECTION("Wall ownership with no deposited path cannot consume the bridge") { deposited = false; }
    SECTION("Another material cannot satisfy the bridge") { plan.regions[1].nozzle.filament_id = 3; }
    SECTION("A wall below the bridge is only a floor") { wall_band = {0, 0, {0., 0.2, 0.2}}; }
    SECTION("A wall present through just half the slab leaves the other half due") { wall_band = {1, 1, {0.2, 0.3, 0.1}}; }
    SECTION("A non-extruding move draws no wall") { travel = true; }

    plan.add_wall_patch({1, 1, wall_band, {island}});
    auto &output = plan.walls.emplace_back();
    output.patch_id = output.wall_carrier_patch_id = 1;
    if (deposited) {
        ExtrusionPath wall(thin_fill ? erGapFill : erPerimeter, 0.1, 0.6f, float(wall_band.span.height), travel);
        wall.polyline.points = {{-50000, center_y}, {250000, center_y}};
        (thin_fill ? output.thin_fills : output.perimeters).append(wall);
    }
    CHECK(ModelPlanning::bridge_island_filled_by_walls(plan, bridge, island, spacing) == consumed);
}
