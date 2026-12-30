#include <catch2/catch.hpp>

#include "libslic3r/GCode/ConflictChecker.hpp"
#include "libslic3r/TriangleMesh.hpp"

using namespace Slic3r;

namespace {

struct ToolpathFixture
{
    Model model;
    PrintRegion region;
    Print print;
    PrintObject *object;

    ToolpathFixture(const Vec3d &origin, ExtrusionRole role, const Point &end)
    {
        auto *model_object = model.add_object();
        model_object->name = "boundary-regression";
        model_object->add_volume(make_cube(10, 10, 1));
        model_object->add_instance();
        print.apply(model, DynamicPrintConfig::full_print_config());
        REQUIRE(print.objects().size() == 1);
        object = print.get_object(0);
        REQUIRE(object->instances().size() == 1);
        print.set_plate_origin(origin);
        object->instances().front().shift = Point::new_scale(origin.x() + 100, origin.y() + 100);

        auto *path = new ExtrusionPath(role, 0.08, 0.4f, 0.2f);
        path->polyline.points = {Point(0, 0), end};
        if (role == erSupportMaterial) {
            object->add_support_layer(0, 0, 0.2, 0.2)->support_fills.entities.push_back(path);
        } else {
            auto *layer_region = object->add_layer(0, 0.2, 0.2, 0.1)->add_region(&region);
            auto &paths = role == erPerimeter ? layer_region->perimeters : layer_region->fills;
            paths.entities.push_back(path);
        }
    }

    Polygons bed() const
    {
        return {Polygon({Point::new_scale(0, 0), Point::new_scale(260, 0),
                         Point::new_scale(260, 260), Point::new_scale(0, 260)})};
    }
};

} // namespace

TEST_CASE("Toolpath bounds are independent of the plate scene origin", "[toolpath-outside]")
{
    const Vec3d origin = GENERATE(Vec3d(0, 0, 0), Vec3d(312, 0, 0), Vec3d(0, -312, 0),
                                 Vec3d(624, -624, 0), Vec3d(-312.25, 312.125, 0));
    const auto role = GENERATE(erPerimeter, erInternalInfill, erSupportMaterial);
    CAPTURE(origin.x(), origin.y(), role);
    ToolpathFixture fixture(origin, role, Point::new_scale(5, 5));
    CHECK_FALSE(ConflictChecker::find_toolpath_outside({fixture.object}, fixture.bed()));
}

TEST_CASE("Real toolpath overruns still report the object on every plate", "[toolpath-outside]")
{
    const Vec3d origin = GENERATE(Vec3d(0, 0, 0), Vec3d(312, 0, 0), Vec3d(0, -312, 0),
                                 Vec3d(624, -624, 0));
    const auto role = GENERATE(erPerimeter, erInternalInfill, erSupportMaterial);
    const Point end = GENERATE(Point::new_scale(-101, 0), Point::new_scale(161, 0),
                               Point::new_scale(0, -101), Point::new_scale(0, 161));
    CAPTURE(origin.x(), origin.y(), role, end.x(), end.y());
    ToolpathFixture fixture(origin, role, end);
    const auto result = ConflictChecker::find_toolpath_outside({fixture.object}, fixture.bed());
    REQUIRE(result);
    CHECK(result->_obj == fixture.object);
    CHECK(result->_objName == "boundary-regression");
}

TEST_CASE("Toolpath bounds check every instance and clear after moving back inside", "[toolpath-outside]")
{
    ToolpathFixture fixture(Vec3d(312, -312, 0), erPerimeter, Point::new_scale(5, 5));
    auto &instances = fixture.object->instances();
    PrintInstance second = instances.front();
    second.shift += Point::new_scale(100, 100);
    instances.push_back(second);
    CHECK_FALSE(ConflictChecker::find_toolpath_outside({fixture.object}, fixture.bed()));
    instances.back().shift += Point::new_scale(100, 0);
    REQUIRE(ConflictChecker::find_toolpath_outside({fixture.object}, fixture.bed()));
    instances.back().shift -= Point::new_scale(100, 0);
    CHECK_FALSE(ConflictChecker::find_toolpath_outside({fixture.object}, fixture.bed()));
    CHECK_FALSE(ConflictChecker::find_toolpath_outside({}, fixture.bed()));
    CHECK_FALSE(ConflictChecker::find_toolpath_outside({fixture.object}, {}));
}
