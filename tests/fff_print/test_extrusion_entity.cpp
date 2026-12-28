#include <catch2/catch.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/Fill/FillFloatingConcentric.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/libslic3r.h"

#include "test_data.hpp"

using namespace Slic3r;

static inline Slic3r::Point random_point(float LO=-50, float HI=50) 
{
    Vec2f pt = Vec2f(LO, LO) + (Vec2d(rand(), rand()) * (HI-LO) / RAND_MAX).cast<float>();
	return pt.cast<coord_t>();
}

// Use exact grid coordinates for the trace and the strict 2 mm boundary cases.
static Point shell_point_mm(double x, double y)
{
    return Point(coord_t(std::lround(scale_(x))), coord_t(std::lround(scale_(y))));
}

TEST_CASE("The floating stretches of Overhang layer 159 survive every closed seam", "[FloatingShell]")
{
    // Toolpath offsets in mm, before the slicer moves the part to the bed.
    for (const bool outer : {true, false}) {
        const double right = outer ? 23.21949 : 22.84718;
        const double left  = outer ? 21.58599 : 21.95830;
        const double y     = outer ? 11.51540 : 11.14309;
        const double cut = 22.79524;
        const Points vertices{
            shell_point_mm(right, y), shell_point_mm(cut, y), shell_point_mm(cut, y),
            shell_point_mm(left, y), shell_point_mm(left, -y), shell_point_mm(cut, -y),
            shell_point_mm(cut, -y), shell_point_mm(right, -y)};
        const std::vector<bool> marks{true, true, false, false, false, false, true, true};
        const size_t n = vertices.size();
        for (size_t scan = 0; scan < n; ++scan) {
            FloatingThickPolyline line;
            std::vector<bool> input;
            for (size_t j = 0; j <= n; ++j) {
                const size_t i = (scan + j) % n;
                line.points.emplace_back(vertices[i]);
                input.push_back(marks[i]);
                if (j < n) {
                    line.width.push_back(scale_(0.4) + 2 * i);
                    line.width.push_back(scale_(0.4) + 2 * i + 1);
                }
            }
            line.set_smoothed_floating_edges(input, true);
            for (size_t start = 0; start < n; ++start) {
                const auto rotated = line.rebase_at(start);
                REQUIRE(rotated.floating_edges.size() == n);
                for (size_t j = 0; j < n; ++j) {
                    const size_t i = (scan + start + j) % n;
                    CAPTURE(outer, scan, start, i);
                    CHECK(rotated.points[j] == vertices[i]);
                    CHECK(rotated.width[2 * j] == scale_(0.4) + 2 * i);
                    CHECK(rotated.width[2 * j + 1] == scale_(0.4) + 2 * i + 1);
                    if (rotated.points[j] != rotated.points[j + 1])
                        CHECK(rotated.floating_edges[j] == (i == 0 || i == 6 || i == 7));
                }
            }
        }
    }
}

TEST_CASE("Floating shell smoothing respects support boundaries and path topology", "[FloatingShell]")
{
    FloatingThickPolyline line;
    const Point a = shell_point_mm(0, 0), b = shell_point_mm(4, 0);
    const Point c = shell_point_mm(4, 4), d = shell_point_mm(0, 4);
    SECTION("A real boundary at the seam keeps both incident edge states after clipping") {
        line.points = {a, b, c, c, d, a};
        line.width.assign(10, scale_(0.4));
        line.set_smoothed_floating_edges({false, false, false, true, true, true}, true);
        auto loop = line.rebase_at(0);
        CHECK_FALSE(loop.floating_edges.front());
        CHECK(loop.floating_edges.back());
        loop.clip_end(scale_(1.));
        REQUIRE(loop.floating_edges.size() + 1 == loop.points.size());
        CHECK(loop.floating_edges.back());
        for (const bool variable : {false, true}) {
            if (variable)
                loop.width[7] = scale_(0.56);
            double length = 0.;
            const auto paths = loop.to_extrusion_paths(erFloatingVerticalShell, Flow(0.42f, 0.2f, 0.4f), 0.012);
            for (const auto& path : paths)
                if (path.get_customize_flag() == CustomizeFlag::cfFloatingVerticalShell)
                    length += unscale<double>(path.length());
            CHECK(length == Approx(7.));
        }
        loop.clip_end(scale_(20.));
        CHECK(loop.floating_edges.empty());
    }
    SECTION("A supported gap across the seam is measured at its full length") {
        for (const double gap : {1. - SCALING_FACTOR, 1., 1. + SCALING_FACTOR}) {
            const Point p = shell_point_mm(1., 0.), q = shell_point_mm(0., gap);
            line.points = {a, p, p, b, c, d, q, q, a};
            line.set_smoothed_floating_edges({false, false, true, true, true, true, true, false, false}, true);
            CHECK(line.floating_edges.front() == (gap < 1.));
            CHECK(line.floating_edges.back() == (gap < 1.));
            CHECK(line.floating_edges[3]);
        }
    }
    SECTION("Only a topologically closed path joins its first and last floating stretches") {
        const Point p = shell_point_mm(0.6, 0.), q = shell_point_mm(0., 1.6);
        line.points = {a, p, p, c, q, q, a};
        for (const bool closed : {false, true}) {
            line.set_smoothed_floating_edges({true, true, false, false, false, true, true}, closed);
            CHECK(line.floating_edges.front() == closed);
            CHECK(line.floating_edges.back() == closed);
            CHECK_FALSE(line.floating_edges[2]);
        }
    }
    SECTION("A fully floating loop uses its circumference and the strict 2 mm threshold") {
        for (const double side : {0.5 - SCALING_FACTOR, 0.5, 0.5 + SCALING_FACTOR}) {
            line.points = {a, shell_point_mm(side, 0.), shell_point_mm(side, side), shell_point_mm(0., side), a};
            line.set_smoothed_floating_edges(std::vector<bool>(5, true), true);
            CHECK(line.floating_edges == std::vector<bool>(4, side >= 0.5));
        }
    }
}

TEST_CASE("Floating shell detection preserves a variable-width line outside and across the unsupported mask", "[FloatingShell]")
{
    struct TestFill : FillFloatingConcentric {
        using FillFloatingConcentric::detect_floating_line;
        using FillFloatingConcentric::resplit_order_loops;
    } fill;
    PrintObjectConfig config;
    config.detect_floating_vertical_shell.value = true;
    fill.print_object_config = &config;

    FloatingShellSupport support;
    support.unsupported_areas.emplace_back(Points{
        shell_point_mm(3, -2), shell_point_mm(9, -2), shell_point_mm(9, 2), shell_point_mm(3, 2)});
    support.unsupported_bounds = get_extents(support.unsupported_areas);
    double y = 0.;
    SECTION("An open line crosses 6 mm of unsupported material") {}
    SECTION("A disjoint line keeps its original widths and edge marks") { y = 4.; }
    SECTION("Disabling detection keeps the crossing line unchanged") { config.detect_floating_vertical_shell.value = false; }

    Arachne::ExtrusionLine line;
    line.junctions = {{shell_point_mm(0, y), scaled<coord_t>(0.4), 0},
                      {shell_point_mm(6, y), scaled<coord_t>(0.5), 0},
                      {shell_point_mm(12, y), scaled<coord_t>(0.6), 0}};
    const ThickPolyline original = Arachne::to_thick_polyline(line);
    const coord_t nominal_width = scaled<coord_t>(0.5);
    const auto paths = fill.resplit_order_loops(line.junctions.front().p, {&line}, support, nominal_width);
    REQUIRE(paths.size() == 1);
    const auto &path = paths.front();
    REQUIRE(path.points.size() == path.floating_edges.size() + 1);
    REQUIRE(path.width.size() == 2 * path.floating_edges.size());
    if (y != 0. || !config.detect_floating_vertical_shell.value) {
        CHECK(path.points == original.points);
        CHECK(path.width == original.width);
        CHECK(path.floating_edges == std::vector<bool>(original.points.size() - 1, false));
    } else {
        // Bypassing the bounds and grid checks gives the exact clipping result, including widths at new cuts.
        const auto clipped = TestFill::detect_floating_line(original, support.unsupported_areas, nominal_width, false, false);
        CHECK(path.points == clipped.points);
        CHECK(path.width == clipped.width);
        CHECK(path.floating_edges == clipped.floating_edges);
        coord_t marked = 0, total = 0;
        for (size_t i = 0; i < path.floating_edges.size(); ++i) {
            const auto x1 = path.points[i].x(), x2 = path.points[i + 1].x();
            if (x1 == x2)
                continue;
            CAPTURE(x1, x2, support.unsupported_bounds.min.x(), support.unsupported_bounds.max.x());
            const bool inside = std::min(x1, x2) >= support.unsupported_bounds.min.x() &&
                                std::max(x1, x2) <= support.unsupported_bounds.max.x();
            CHECK(path.floating_edges[i] == inside);
            total += std::abs(x2 - x1);
            if (path.floating_edges[i])
                marked += std::abs(x2 - x1);
        }
        CHECK(total == scaled<coord_t>(12.));
        CHECK(marked == scaled<coord_t>(6.));
    }
}

TEST_CASE("Narrow floating infill refits adjacent paths within the original geometry and material limits", "[FloatingShell]")
{
    const Flow flow(0.42f, 0.2f, 0.4f);
    PrintRegionConfig config;
    config.small_area_infill_flow_compensation.value = false;
    const double spacing[] = {0.40, 0.38, 0.42, 0.48};
    FloatingThickPolyline line;
    line.points = {shell_point_mm(0, 0)};
    const auto edge = [&](double x, double y, double spacing, bool floating = false) {
        line.points.push_back(shell_point_mm(x, y));
        line.width.insert(line.width.end(), 2, scale_(spacing));
        line.floating_edges.push_back(floating);
    };

    SECTION("A refit across an earlier split preserves local width and cumulative material") {
        for (size_t i = 0; i < 4; ++i)
            edge((i + 1) * 0.1, 0, spacing[i]);
        const auto paths = line.to_extrusion_paths(erFloatingVerticalShell, flow, 0.012, &config);
        REQUIRE(paths.size() == 2);
        CHECK(paths[0].first_point() == line.points[0]);
        CHECK(paths[0].last_point() == line.points[3]);
        CHECK(paths[1].first_point() == line.points[3]);
        CHECK(paths[1].last_point() == line.points[4]);
        CHECK(paths[0].mm3_per_mm == Approx(0.08));
        double target = 0., deposited = 0.;
        for (size_t i = 0; i < 4; ++i) {
            const auto& path = paths[i < 3 ? 0 : 1];
            const double printed_spacing = Flow::rounded_rectangle_extrusion_spacing(path.width, path.height);
            CHECK(std::abs(printed_spacing - spacing[i]) <= flow.nozzle_diameter() / 8.);
            target += 0.1 * flow.height() * spacing[i];
            deposited += 0.1 * path.mm3_per_mm;
            CHECK(std::abs(deposited - target) <= flow.height() * flow.nozzle_diameter() * flow.nozzle_diameter() / 64.);
        }
        CHECK(paths[0].total_volume() + paths[1].total_volume() == Approx(0.0336));
    }

    SECTION("Length-dependent compensation and missing settings retain the original three paths") {
        for (size_t i = 0; i < 4; ++i)
            edge((i + 1) * 0.1, 0, spacing[i]);
        const auto original = line.to_extrusion_paths(erFloatingVerticalShell, flow, 0.012);
        REQUIRE(original.size() == 3);
        const double rates[] = {0.078, 0.084, 0.096};
        for (size_t i = 0; i < original.size(); ++i) {
            CHECK(original[i].last_point() == line.points[i + 2]);
            CHECK(original[i].mm3_per_mm == Approx(rates[i]));
        }
        config.small_area_infill_flow_compensation.value = true;
        const PrintRegionConfig* settings[] = {&config, nullptr};
        for (const auto* setting : settings) {
            const auto paths = line.to_extrusion_paths(erFloatingVerticalShell, flow, 0.012, setting);
            REQUIRE(paths.size() == original.size());
            for (size_t i = 0; i < paths.size(); ++i) {
                CHECK(paths[i].polyline.points == original[i].polyline.points);
                CHECK(paths[i].width == original[i].width);
                CHECK(paths[i].height == original[i].height);
                CHECK(paths[i].mm3_per_mm == original[i].mm3_per_mm);
                CHECK(paths[i].role() == original[i].role());
                CHECK(paths[i].get_customize_flag() == original[i].get_customize_flag());
            }
        }
    }

    SECTION("An isolated floating edge retains both boundaries and its extrusion flag") {
        edge(0.1, 0, 0.40);
        edge(0.2, 0, 0.38, true);
        edge(0.3, 0, 0.42);
        edge(0.4, 0, 0.48);
        const auto paths = line.to_extrusion_paths(erFloatingVerticalShell, flow, 0.012, &config);
        size_t marked = 0;
        for (const auto& path : paths) {
            CHECK(path.role() == erFloatingVerticalShell);
            if (path.get_customize_flag() == CustomizeFlag::cfFloatingVerticalShell) {
                CHECK(path.first_point() == line.points[1]);
                CHECK(path.last_point() == line.points[2]);
                ++marked;
            } else {
                CHECK((path.last_point().x() <= line.points[1].x() || path.first_point().x() >= line.points[2].x()));
            }
        }
        CHECK(marked == 1);
    }

    SECTION("A collinear hairpin shorter than the geometry tolerance still reverses direction") {
        edge(0.1, 0, 0.40);
        edge(0.09, 0, 0.38);
        edge(0.19, 0, 0.42);
        edge(0.29, 0, 0.48);
        const auto paths = line.to_extrusion_paths(erFloatingVerticalShell, flow, 0.012, &config);
        double length = 0.;
        for (const auto& path : paths)
            length += unscale<double>(path.length());
        REQUIRE_FALSE(paths.empty());
        CHECK(paths.front().first_point() == line.points.front());
        CHECK(paths.back().last_point() == line.points.back());
        CHECK(length == Approx(0.31));
    }

    SECTION("A refit on a closed loop retains a shallow non-collinear corner") {
        edge(0.1, 0, 0.40);
        edge(0.2, 0.006, 0.38);
        edge(0.3, 0, 0.42);
        edge(0.4, 0, 0.48);
        edge(0.4, 0.3, 0.40, true);
        edge(0, 0.3, 0.40, true);
        edge(0, 0, 0.40, true);
        const auto paths = line.to_extrusion_paths(erFloatingVerticalShell, flow, 0.012, &config);
        REQUIRE(paths.size() >= 2);
        CHECK(paths.front().first_point() == line.points.front());
        CHECK(paths[0].last_point() == line.points[2]);
        CHECK(paths[1].first_point() == line.points[2]);
        CHECK(paths.back().last_point() == line.points.front());
    }

    SECTION("A linear spacing ramp respects the volume budget inside each emitted segment") {
        const bool floating = GENERATE(false, true);
        edge(1, 0, 0.34, floating);
        line.width.back() = scale_(0.44);
        const auto paths = line.to_extrusion_paths(erFloatingVerticalShell, flow, 0.012, &config);
        REQUIRE_FALSE(paths.empty());
        const double limit = flow.height() * flow.nozzle_diameter() * flow.nozzle_diameter() / (floating ? 128. : 64.);
        // Width increases linearly with x. The maximum volume error lies at an endpoint or where the flow rates match.
        const auto expected = [&](double x) { return flow.height() * x * (0.34 + 0.05 * x); };
        double deposited = 0., start = 0.;
        for (const auto& path : paths) {
            CHECK(unscale<double>(path.first_point().x()) == Approx(start));
            const double end = unscale<double>(path.last_point().x());
            REQUIRE(end > start);
            const double extremum = std::clamp((path.mm3_per_mm / flow.height() - 0.34) / 0.1, start, end);
            CHECK(std::abs(deposited + path.mm3_per_mm * (extremum - start) - expected(extremum)) <= limit + 1e-8);
            deposited += path.total_volume();
            CHECK(std::abs(deposited - expected(end)) <= limit + 1e-8);
            start = end;
        }
        CHECK(start == Approx(1.));
        CHECK(deposited == Approx(expected(1.)));
    }

    SECTION("A refit never combines more than 256 original spans") {
        for (size_t i = 0; i < 257; ++i)
            edge((i + 1) * 0.005, 0., i % 2 ? 0.38 : 0.46);
        const auto paths = line.to_extrusion_paths(erFloatingVerticalShell, flow, 0.012, &config);
        REQUIRE_FALSE(paths.empty());
        for (const auto& path : paths)
            CHECK(path.last_point().x() - path.first_point().x() <= shell_point_mm(256 * 0.005, 0).x());
        CHECK(paths.front().first_point() == line.points.front());
        CHECK(paths.back().last_point() == line.points.back());
    }
}

// build a sample extrusion entity collection with random start and end points.
static Slic3r::ExtrusionPath random_path(size_t length = 20, float LO = -50, float HI = 50)
{
    ExtrusionPath t {erPerimeter, 1.0, 1.0, 1.0};
    for (size_t j = 0; j < length; ++ j)
        t.polyline.append(random_point(LO, HI));
    return t;
}

static Slic3r::ExtrusionPaths random_paths(size_t count = 10, size_t length = 20, float LO = -50, float HI = 50)
{
    Slic3r::ExtrusionPaths p;
    for (size_t i = 0; i < count; ++ i)
        p.push_back(random_path(length, LO, HI));
    return p;
}

SCENARIO("ExtrusionEntityCollection: Polygon flattening", "[ExtrusionEntity]") {
    srand(0xDEADBEEF); // consistent seed for test reproducibility.

    // Generate one specific random path set and save it for later comparison
    Slic3r::ExtrusionPaths nosort_path_set = random_paths();

    Slic3r::ExtrusionEntityCollection sub_nosort;
    sub_nosort.append(nosort_path_set);
    sub_nosort.no_sort = true;

    Slic3r::ExtrusionEntityCollection sub_sort;
    sub_sort.no_sort = false;
    sub_sort.append(random_paths());

    GIVEN("A Extrusion Entity Collection with a child that has one child that is marked as no-sort") {
        Slic3r::ExtrusionEntityCollection sample;
        Slic3r::ExtrusionEntityCollection output;

        sample.append(sub_sort);
        sample.append(sub_nosort);
        sample.append(sub_sort);

        WHEN("The EEC is flattened with default options (preserve_order=false)") {
			output = sample.flatten();
            THEN("The output EEC contains no Extrusion Entity Collections") {
                CHECK(std::count_if(output.entities.cbegin(), output.entities.cend(), [=](const ExtrusionEntity* e) {return e->is_collection();}) == 0);
            }
        }
        WHEN("The EEC is flattened with preservation (preserve_order=true)") {
			output = sample.flatten(true);
            THEN("The output EECs contains one EEC.") {
                CHECK(std::count_if(output.entities.cbegin(), output.entities.cend(), [=](const ExtrusionEntity* e) {return e->is_collection();}) == 1);
            }
            AND_THEN("The ordered EEC contains the same order of elements than the original") {
                // find the entity in the collection
                for (auto e : output.entities)
                    if (e->is_collection()) {
                        ExtrusionEntityCollection *temp = dynamic_cast<ExtrusionEntityCollection*>(e);
                        // check each Extrusion path against nosort_path_set to see if the first and last match the same
                        CHECK(nosort_path_set.size() == temp->entities.size());
                        for (size_t i = 0; i < nosort_path_set.size(); ++ i) {
                            CHECK(temp->entities[i]->first_point() == nosort_path_set[i].first_point());
                            CHECK(temp->entities[i]->last_point() == nosort_path_set[i].last_point());
                        }
                    }
            }
        }
    }
}
