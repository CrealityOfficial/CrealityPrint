#include <catch2/catch.hpp>

#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/SupportRiskAnalysis.hpp"
#include "libslic3r/TriangleMesh.hpp"

using namespace Slic3r;

static SupportRisk::Input support_risk_snapshot(const DynamicPrintConfig& config)
{
    Model model;
    auto* part = model.add_object();
    part->add_volume(make_cube(5., 5., 2.));
    part->add_instance();
    Print print;
    print.set_status_silent();
    print.apply(model, config);
    REQUIRE(print.objects().size() == 1);
    return SupportRisk::snapshot(*print.objects().front());
}

TEST_CASE("Support risk uses the effective top and bottom contact gaps", "[SupportRisk]")
{
    const bool independent = GENERATE(false, true);
    CAPTURE(independent);
    auto config = DynamicPrintConfig::full_print_config();
    config.set("enable_support", true);
    config.set("independent_support_layer_height", independent);
    config.set("layer_height", 0.12);
    config.set("support_top_z_distance", 0.20);
    config.set("support_bottom_z_distance", 0.15);

    const auto input = support_risk_snapshot(config);
    REQUIRE(input.top_gap_mm == Approx(independent ? 0.20 : 0.24));
    REQUIRE(input.bottom_gap_mm == Approx(independent ? 0.15 : 0.12));
}

TEST_CASE("Plate-only support ignores projected model landings on a continuous branch", "[SupportRisk]")
{
    const bool plate_only = GENERATE(false, true);
    CAPTURE(plate_only);
    auto config = DynamicPrintConfig::full_print_config();
    config.set("enable_support", true);
    config.set("support_on_build_plate_only", plate_only);
    config.set("layer_height", 0.2);
    config.set("support_top_z_distance", 0.2);
    config.set("support_bottom_z_distance", 0.2);
    auto input = support_risk_snapshot(config);
    REQUIRE(input.support_on_build_plate_only == plate_only);

    auto region = [](double x1, double x2) {
        return ExPolygon(Polygon(Points{Point::new_scale(x1, -1.), Point::new_scale(x2, -1.),
                                        Point::new_scale(x2, 1.), Point::new_scale(x1, 1.)}));
    };
    auto bead = [](double x1, double x2) {
        return SupportRisk::Path{Polyline(Points{Point::new_scale(x1, 0.), Point::new_scale(x2, 0.)}),
                                 0.08, 0.4, 0.2};
    };

    // At Z=0.6 the branch centerline extends 0.05 mm past the first layer's edge.
    // The island rests on this branch at Z=1.0 and joins the body at Z=1.2.
    const auto body = region(-2., -1.);
    const auto islands = IndependentIslands::analyze({
        {0.2, 0.2, {region(-2., 0.)}}, {0.4, 0.2, {body}}, {0.6, 0.2, {body}},
        {0.8, 0.2, {body}}, {1.0, 0.2, {body, region(0.3, 15.)}}, {1.2, 0.2, {region(-2., 15.)}}
    });
    input.support = {{0.2, 0.2, {bead(0.4, 1.)}}, {0.4, 0.2, {bead(0.4, 1.)}},
                     {0.6, 0.2, {bead(-0.05, 1.)}}};
    input.model = {{1.0, 0.2, {bead(0.5, 14.8)}}};

    const auto risk = SupportRisk::analyze(islands, input);
    REQUIRE(risk.evidence.size() == 1);
    REQUIRE(risk.evidence.front().anchor_mode == (plate_only ? "plate" : "mixed"));
    REQUIRE(risk.high_risk_count == (plate_only ? 1 : 0));
    REQUIRE(risk.unresolved_count == (plate_only ? 0 : 1));
}
