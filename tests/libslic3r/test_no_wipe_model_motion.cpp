#include <catch2/catch.hpp>

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/FDM/NoWipeTowerMaterialChange.hpp"
#include "libslic3r/FDM/NoWipeTowerPrintStart.hpp"

using namespace Slic3r;

namespace {
ExtrusionPath model_path(std::initializer_list<Vec2d> points, ExtrusionRole role = erInternalInfill)
{
    ExtrusionPath path(role, .08, .4f, .2f);
    for (const Vec2d& point : points)
        path.polyline.append(Point::new_scale(point.x(), point.y()));
    return path;
}
}

TEST_CASE("Model parking follows bends without joining independent short paths", "[flush_receiver][model_motion]")
{
    const auto bent = model_path({{0., 0.}, {1., 0.}, {1., 3.}});
    const auto entrance = no_wipe_tower_material_change_entrance(bent, scale_(5. * .4));
    REQUIRE(entrance.valid);
    REQUIRE(entrance.start == Point::new_scale(0., 0.));
    // Interpolation and input scaling may round in opposite directions by one unit.
    REQUIRE(entrance.toolchange.distance_to(Point::new_scale(1., 1.)) <= 1.);
    REQUIRE((entrance.reverse_wipe.points == Points{
        entrance.toolchange, Point::new_scale(1., 0.), Point::new_scale(0., 0.)}));

    ExtrusionEntityCollection group;
    group.append(model_path({{0., 0.}, {.5, 0.}}));
    group.append(model_path({{10., 0.}, {10.5, 0.}}));
    REQUIRE_FALSE(no_wipe_tower_material_change_entrance(group, scale_(2.)).valid);
    group.append(model_path({{20., 0.}, {23., 0.}}));
    const auto later = no_wipe_tower_material_change_entrance(group, scale_(2.));
    REQUIRE(later.valid);
    REQUIRE(later.start == Point::new_scale(0., 0.));
    REQUIRE(later.toolchange.distance_to(Point::new_scale(22., 0.)) <= 1.);
    REQUIRE(later.reverse_wipe.last_point() == Point::new_scale(20., 0.));
    REQUIRE(later.reverse_wipe.length() == Approx(scale_(2.)));
}

TEST_CASE("Model start clones retain every source once and preserve the final endpoint", "[flush_receiver][model_motion]")
{
    ExtrusionEntityCollection source;
    source.loop_node_range = {2, 7};
    source.append(model_path({{0., 0.}, {3., 0.}}));
    source.append(model_path({{0., 2.}, {3., 2.}}));
    source.append(model_path({{0., 4.}, {3., 4.}}));
    REQUIRE(no_wipe_tower_print_start_model_eligible(source));

    NoWipeTowerPrintStartCandidate candidate{Point::new_scale(3., 2.), {1}, true};
    auto output = no_wipe_tower_print_start_clone(source, candidate, true);
    REQUIRE(output);
    REQUIRE(output->first_point() == Point::new_scale(3., 2.));
    REQUIRE(output->last_point() == Point::new_scale(3., 4.));
    REQUIRE(output->total_volume() == Approx(.72));
    const auto* group = dynamic_cast<const ExtrusionEntityCollection*>(output.get());
    REQUIRE(group != nullptr);
    REQUIRE(group->entities.size() == 3);
    REQUIRE_FALSE(group->can_sort());
    REQUIRE(group->entities[0]->last_point() == Point::new_scale(0., 2.));
    REQUIRE(group->entities[1]->first_point() == Point::new_scale(0., 0.));
    REQUIRE(group->entities[2]->first_point() == Point::new_scale(0., 4.));
    REQUIRE(source.first_point() == Point::new_scale(0., 0.));
    REQUIRE(source.entities[1]->first_point() == Point::new_scale(0., 2.));
    REQUIRE(source.can_sort());

    candidate = {Point::new_scale(0., 4.), {2}, false};
    REQUIRE_FALSE(no_wipe_tower_print_start_clone(source, candidate, true));
    source.no_sort = true;
    candidate = {Point::new_scale(0., 2.), {1}, false};
    REQUIRE_FALSE(no_wipe_tower_print_start_clone(source, candidate, true));
}

TEST_CASE("Model motion refuses support and special source trees", "[flush_receiver][model_motion]")
{
    const auto support = model_path({{0., 0.}, {3., 0.}}, erSupportMaterial);
    REQUIRE_FALSE(no_wipe_tower_print_start_model_eligible(support));
    ExtrusionEntityCollection nested;
    ExtrusionEntityCollection child;
    child.append(model_path({{0., 0.}, {3., 0.}}));
    nested.append(child);
    REQUIRE_FALSE(no_wipe_tower_print_start_model_eligible(nested));
    REQUIRE_FALSE(no_wipe_tower_print_start_model_eligible(ExtrusionEntityCollection{}));
    const ExtrusionPathSloped sloped(model_path({{0., 0.}, {3., 0.}}), {0., 0.}, {1., 1.});
    REQUIRE_FALSE(no_wipe_tower_print_start_model_eligible(sloped));
}

TEST_CASE("Model handoff history spans the current and previous three physical layers", "[flush_receiver][model_motion]")
{
    NoWipeTowerPrintStartHistory history;
    history.advance(7);
    history.remember(Vec2d(100., 20.));
    REQUIRE_FALSE(history.separated(Vec2d(100.79, 20.), .8));
    REQUIRE(history.separated(Vec2d(100.81, 20.), .8));
    REQUIRE(history.separated(Vec2d(0., 20.), .8));
    history.advance(7);
    REQUIRE_FALSE(history.separated(Vec2d(100., 20.), .8));
    history.advance(10);
    REQUIRE_FALSE(history.separated(Vec2d(100., 20.), .8));
    history.advance(11);
    REQUIRE(history.separated(Vec2d(100., 20.), .8));
    history.remember(Vec2d(100., 20.));
    history.advance(0);
    REQUIRE(history.separated(Vec2d(100., 20.), .8));
}
