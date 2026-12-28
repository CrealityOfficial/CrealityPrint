#include <catch2/catch.hpp>

#include "libslic3r/GCode/ConflictChecker.hpp"

using namespace Slic3r;

namespace {
LineWithID segment(const void *id, double x1, double y1, double x2, double y2,
                   ExtrusionRole role = erSupportMaterial, float width = 0.5f)
{
    return {Line(Point::new_scale(x1, y1), Point::new_scale(x2, y2)), id, role, width};
}

ExtrusionLayer support_layer(float bottom, float height)
{
    ExtrusionPath path(erSupportMaterial, 0.08, 0.5f, height);
    path.polyline.points = {Point::new_scale(0, 0), Point::new_scale(0, 5)};
    return {{path}, nullptr, bottom, height};
}
} // namespace

TEST_CASE("Support overlap accounts for extrusion width across instances", "[ConflictChecker]")
{
    int a, b;
    auto hit = [](const LineWithID &left, const LineWithID &right) {
        return ConflictChecker::find_inter_of_lines({left, right}).has_value();
    };

    // Bug 19194, first layer of the snowmen. Parallel centerlines are 0.068 mm apart.
    CHECK(hit(segment(&a, 98.773, 181.117, 98.773, 193.937), segment(&b, 98.705, 201.904, 98.705, 189.782)));
    CHECK(hit(segment(&a, 0.95, 0, 0.95, 4), segment(&b, 1.05, 1, 1.05, 3)));
    const auto base = segment(&a, 0, 0, 0, 4);
    CHECK(hit(base, segment(&b, 0, 5, 0, 2)));
    CHECK(hit(base, segment(&b, -2, 2, 2, 2)));
    CHECK(hit(base, segment(&b, 0.449, 0, 0.449, 2)));
    CHECK_FALSE(hit(base, segment(&b, 0.45, 0, 0.45, 2)));
    CHECK_FALSE(hit(base, segment(&b, 0.5, 0, 0.5, 2)));
    CHECK_FALSE(hit(base, segment(&b, 0.4, 4.4, 1, 5)));
    CHECK_FALSE(hit(base, segment(&a, 0.05, 0, 0.05, 2)));
    CHECK_FALSE(hit(base, segment(&b, 0, 1, 0, 1)));
    CHECK_FALSE(hit(base, segment(&b, 0, 0, 0, 4, erSupportMaterial, 0.f)));

    const auto interface_path = segment(&a, 0, 0, 0, 4, erSupportMaterialInterface, 0.4f);
    CHECK(hit(interface_path, segment(&b, 0.55, 0, 0.55, 4, erSupportTransition, 0.8f)));
    CHECK_FALSE(hit(interface_path, segment(&b, 0.57, 0, 0.57, 4, erSupportTransition, 0.8f)));

    for (auto role : {erPerimeter, erWipeTower}) {
        CHECK(hit(base, segment(&b, -2, 2, 2, 2, role)));
        CHECK_FALSE(hit(base, segment(&b, 0, 2, 2, 2, role)));
        CHECK_FALSE(hit(base, segment(&b, 0.05, 0, 0.05, 2, role)));
    }
}

TEST_CASE("Support filtering preserves the conflicting pair and mixed path checks", "[ConflictChecker]")
{
    int a, b, c;
    LineWithIDs lines = {
        segment(&a, 0, 0, 0, 4),
        segment(&a, 10, 0, 10, 4),
        segment(&b, 4, 0, 4, 4),
        segment(&b, 6, 0, 6, 4),
        segment(&c, 8, 1, 9, 1, erPerimeter),
    };
    // Group boxes overlap even though each individual path is clear.
    CHECK_FALSE(ConflictChecker::find_inter_of_lines(lines).has_value());
    lines.push_back(segment(&c, 6.2, 2, 6.2, 3));
    const auto hit = ConflictChecker::find_inter_of_lines(lines);
    REQUIRE(hit.has_value());
    CHECK(((hit->_obj1 == &b && hit->_obj2 == &c) || (hit->_obj1 == &c && hit->_obj2 == &b)));

    lines.back() = segment(&c, 5, 2, 7, 2, erWipeTower, 0.f);
    CHECK(ConflictChecker::find_inter_of_lines(lines).has_value());
}

TEST_CASE("Conflict buckets share paths and apply each instance shift", "[ConflictChecker]")
{
    ExtrusionLayers layers;
    layers.push_back(support_layer(0.f, 0.2f));
    auto &paths = layers.front().paths;
    paths.push_back(paths.front());
    paths.back().set_force_no_extrusion(true);
    paths.push_back(paths.front());
    paths.back().mm3_per_mm = 0.;
    int a, b;
    LinesBucketQueue queue;
    queue.emplace_back_bucket(layers, &a, Point::new_scale(0.95, 0));
    queue.emplace_back_bucket(layers, &b, Point::new_scale(1.05, 0));
    const auto lines = queue.getCurLines();
    REQUIRE(lines.size() == 2);
    CHECK(lines[1]._line.a == Point::new_scale(1.05, 0));
    CHECK(ConflictChecker::find_inter_of_lines(lines).has_value());
}

TEST_CASE("Conflict buckets compare only overlapping Z intervals", "[ConflictChecker]")
{
    ExtrusionLayers tall, short_layers;
    tall.push_back(support_layer(0.2f, 0.4f));
    short_layers.push_back(support_layer(0.f, 0.2f));
    short_layers.push_back(support_layer(0.4f, 0.2f));
    short_layers.push_back(support_layer(0.6f, 0.2f));
    int a, b;
    LinesBucketQueue queue;
    queue.emplace_back_bucket(tall, &a, Point(0, 0));
    queue.emplace_back_bucket(short_layers, &b, Point(0, 0));
    for (bool expected : {false, false, true, false}) {
        REQUIRE(queue.valid());
        CHECK(ConflictChecker::find_inter_of_lines(queue.getCurLines()).has_value() == expected);
        queue.getCurrBottomZ();
    }
    CHECK_FALSE(queue.valid());
}
