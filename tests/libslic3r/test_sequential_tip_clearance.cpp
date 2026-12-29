#include <catch2/catch.hpp>
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/TriangleMesh.hpp"

using namespace Slic3r;

TEST_CASE("Sequential clearance depends on the earlier object's height and tip spacing", "[Print][661]")
{
    double first = 1., second = 12., gap = 6.;
    bool collision = true;
    auto config = DynamicPrintConfig::full_print_config();
    config.set_key_value("print_sequence", new ConfigOptionEnum<PrintSequence>(PrintSequence::ByObject));
    config.set_key_value("brim_type", new ConfigOptionEnum<BrimType>(btNoBrim));
    config.set("nozzle_height", 4.);
    config.set("extruder_clearance_radius", 20.);
    config.set("extruder_clearance_height_to_rod", 40.);
    config.set("extruder_clearance_height_to_lid", 60.);
    config.set("skirt_loops", 0);
    SECTION("Low plate first") { collision = false; }
    SECTION("Tall object first") { std::swap(first, second); }
    SECTION("Exactly nozzle height is not short") { first = 4.; }
    SECTION("Threshold also applies when no object exceeds the nozzle") { first = 4.; second = 2.; }
    SECTION("Just under nozzle height") { first = 3.99; collision = false; }
    SECTION("Just over nozzle height") { first = 4.01; }
    SECTION("Nozzle tips still overlap") { gap = 2.; }
    SECTION("Both objects tall") { first = 8.; }
    SECTION("Both objects short") { second = 2.; collision = false; }
    SECTION("Outside full clearance") { first = 8.; gap = 25.; collision = false; }
    SECTION("No usable nozzle height") { config.set("nozzle_height", 0.); }
    SECTION("A raft retains full clearance") { config.set("raft_layers", 2); }

    SECTION("Per-object skirts retain full clearance") {
        config.set("skirt_loops", 1);
        config.set_key_value("skirt_type", new ConfigOptionEnum<SkirtType>(stPerObject));
    }
    SECTION("Brims retain full clearance") {
        config.set_key_value("brim_type", new ConfigOptionEnum<BrimType>(btOuterOnly));
        config.set("brim_width", 2.);
    }

    CAPTURE(first, second, gap);
    Model model;
    double x = 30.;
    for (double height : {first, second}) {
        auto *object = model.add_object();
        object->name = "test";
        object->add_volume(make_cube(10., 10., height));
        object->add_instance()->set_offset(Vec3d(x, 30., 0.));
        object->ensure_on_bed();
        x += 10. + gap;
    }
    Print print;
    print.set_status_silent();
    print.apply(model, config);
    REQUIRE(print.objects().size() == 2);
    Polygons collisions;
    const auto error = Print::sequential_print_clearance_valid(print, &collisions);
    INFO(error.string);
    CHECK(error.string.empty() == !collision);
    CHECK(collisions.size() == (collision ? 2 : 0));
}
