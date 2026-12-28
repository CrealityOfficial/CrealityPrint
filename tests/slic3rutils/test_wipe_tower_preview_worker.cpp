#include <catch2/catch.hpp>
#include "slic3r/GUI/Jobs/BoostThreadWorker.hpp"
#include "slic3r/GUI/WipeTowerPreviewCache.hpp"

using namespace Slic3r;
using namespace Slic3r::GUI;

TEST_CASE("Tower previews reuse moves and discard superseded work", "[TowerPreview][18799]")
{
    BoostThreadWorker worker(nullptr, "tower_test");
    WipeTowerPreviewCache cache(worker);
    using Use = WipeTowerPreviewCache::Use;
    WipeTowerPreviewInput input{PrintConfig{}, 2, 0.2, 5., {1, 2}};
    input.config.prime_tower_width.value = 50.;
    input.config.filament_diameter.values = {1.75, 1.75};

    auto request = [&](Use use = Use::Scene, ObjectID plate = ObjectID(1)) {
        return cache.request(0, plate, use, input);
    };
    // Publication happens only when the calling thread processes worker events.
    REQUIRE_FALSE(request().ready);
    REQUIRE_FALSE(request(Use::Validation).ready);
    REQUIRE(worker.wait_for_idle(5000));
    auto first = request();
    REQUIRE(first.ready);
    REQUIRE_FALSE(first.preview->tower_mesh.empty());
    auto mesh = first.preview->tower_mesh;
    mesh.merge(first.preview->brim_mesh);
    auto expected = mesh.convex_hull();
    expected.rotate(Geometry::deg2rad(60.));
    REQUIRE(first.preview->footprint(60.).points == expected.points);
    REQUIRE(request(Use::Validation).preview == first.preview);
    REQUIRE(cache.take_changed());
    REQUIRE_FALSE(cache.take_changed());

    input.config.wipe_tower_x.values = {180.};
    input.config.wipe_tower_y.values = {90.};
    input.config.wipe_tower_rotation_angle.value = 43.;
    REQUIRE(request(Use::Placement).ready);
    REQUIRE(request().preview == first.preview);
    REQUIRE(worker.is_idle());

    input.config.prime_tower_width.value = 65.;
    auto pending = request();
    REQUIRE_FALSE(pending.ready);
    REQUIRE(pending.preview == first.preview);
    input.config.prime_tower_width.value = 75.;
    REQUIRE_FALSE(request().ready);
    REQUIRE(worker.wait_for_idle(5000));
    auto newest = request();
    REQUIRE(newest.ready);
    REQUIRE(newest.preview != first.preview);
    REQUIRE(newest.preview->size == input.estimate().size);

    auto replacement_plate = request(Use::Scene, ObjectID(2));
    REQUIRE_FALSE(replacement_plate.ready);
    REQUIRE_FALSE(replacement_plate.preview);
    cache.clear();
    REQUIRE(worker.wait_for_idle(5000));
    REQUIRE_FALSE(cache.take_changed());
    input.height = std::numeric_limits<double>::quiet_NaN();
    REQUIRE(request().ready);
    REQUIRE(request().preview->tower_mesh.empty());
    REQUIRE(worker.is_idle());
}


TEST_CASE("An in-bounds loaded tower leaves room for timed purges", "[TowerPreview][TowerPlacement]")
{
    WipeTowerPreviewInput input{PrintConfig{}, 2, 0.2, 20., {1, 2}};
    input.config.filament_diameter.values = {1.75, 1.75};
    input.config.prime_tower_width.value = 50.;
    input.config.filament_minimal_purge_on_wipe_tower.values = {20., 30.};
    input.config.filament_pre_flush_tower_time.values = {0., 20.};
    input.config.filament_pre_flush_tower_volume.values = {0., 600.};

    auto job = std::make_shared<LoadedTowerPlacement>();
    const auto nominal = input.estimate().footprint();
    WipeTowerPreviewInput reserved = input;
    REQUIRE(reserve_idle_purge_volume(reserved));
    BoostThreadWorker worker(nullptr, "tower_test");
    WipeTowerPreviewCache cache(worker);
    auto request = [&] { return cache.request(0, ObjectID(1), WipeTowerPreviewCache::Use::Placement, reserved); };
    REQUIRE_FALSE(request().ready);
    REQUIRE(worker.wait_for_idle(5000));
    job->preview = request().preview;
    REQUIRE(job->preview);
    const auto expanded = job->preview->footprint();
    const auto top = scaled(300.);
    const auto saved = WipeTowerPose{Point(scaled(100.), top - get_extents(nominal).max.y()), 0.};
    job->bed = Slic3r::Polygon({Point(0, 0), Point(top, 0), Point(top, top), Point(0, top)});
    auto at = [](Slic3r::Polygon shape, Point anchor) { shape.translate(anchor); return shape; };
    REQUIRE(diff(at(nominal, saved.anchor), job->bed).empty());
    REQUIRE_FALSE(diff(at(expanded, saved.anchor), job->bed).empty());

    LoadedTowerPlacement::schedule(worker, job, input, saved);
    REQUIRE(worker.wait_for_idle(5000));
    REQUIRE(job->ready);
    REQUIRE(job->pose);
    REQUIRE(job->pose->rotation_degrees == saved.rotation_degrees);
    REQUIRE(diff(at(expanded, job->pose->anchor), job->bed).empty());
}

TEST_CASE("A printer switch can relax model clearance but not exclusions", "[TowerPreview][TowerPlacement][19080]")
{
    BoostThreadWorker worker(nullptr, "tower_test");
    auto rect = [](double width, double height) {
        return Slic3r::Polygon({Point(0, 0), Point::new_scale(width, 0), Point::new_scale(width, height), Point::new_scale(0, height)});
    };
    auto preview = std::make_shared<WipeTowerPreview>();
    preview->estimated_hull = rect(10, 10);
    const WipeTowerPose saved{Point::new_scale(-5, 20), 0.};
    auto job = std::make_shared<LoadedTowerPlacement>();
    job->preview = preview;
    job->bed = rect(100, 100);
    job->obstacles = {job->bed, rect(25, 100)};

    SECTION("Loading preserves the original policy") {
        LoadedTowerPlacement::schedule(worker, job, std::nullopt, saved);
        REQUIRE(worker.wait_for_idle(5000));
        REQUIRE(job->ready);
        REQUIRE_FALSE(job->pose);
    }
    SECTION("A mixed project checks the saved in-bed position against models once") {
        preview->source = WipeTowerPreview::Source::MixedEstimate;
        const WipeTowerPose inside{Point::new_scale(20, 20), 0.};
        const int blocked = GENERATE(15, 25, 100);
        job->obstacles = {rect(blocked, 100)};
        LoadedTowerPlacement::schedule(worker, job, std::nullopt, inside);
        REQUIRE(worker.wait_for_idle(5000));
        REQUIRE(job->ready);
        if (blocked == 100) {
            CHECK_FALSE(job->pose);
        } else {
            REQUIRE(job->pose);
            if (blocked == 15) CHECK(job->pose->anchor == inside.anchor);
            auto placed = preview->footprint();
            placed.translate(job->pose->anchor);
            CHECK(diff(placed, job->bed).empty());
            CHECK(intersection(Polygons{placed}, job->obstacles).empty());
        }
    }
    SECTION("Switching only ignores the first obstacle") {
        job->model_obstacles = 1;
        LoadedTowerPlacement::schedule(worker, job, std::nullopt, saved);
        REQUIRE(worker.wait_for_idle(5000));
        REQUIRE(job->ready);
        REQUIRE(job->pose);
        REQUIRE(job->pose->rotation_degrees == saved.rotation_degrees);
        REQUIRE(job->pose->anchor.x() >= scaled(25.));
        auto placed = preview->footprint();
        placed.translate(job->pose->anchor);
        REQUIRE(diff(placed, job->bed).empty());
    }
}

TEST_CASE("Failed tower preview records the localizable error key", "[TowerPreview][18835]")
{
    BoostThreadWorker worker(nullptr, "tower_test");
    WipeTowerPreviewCache cache(worker);
    WipeTowerPreviewInput input{PrintConfig{}, 2, 0.2, 5., {1, 2}};
    input.config.prime_tower_rib_wall.value = false; // Keep the deliberately invalid width.
    input.config.prime_tower_width.value = 0.05;
    input.config.filament_diameter.values = {1.75, 1.75};
    input.config.nozzle_diameter.values = {0.4};

    auto pending = cache.request(0, ObjectID(1), WipeTowerPreviewCache::Use::Validation, input);
    REQUIRE_FALSE(pending.ready);
    REQUIRE(worker.wait_for_idle(5000));
    auto failed = cache.request(0, ObjectID(1), WipeTowerPreviewCache::Use::Validation, input);
    REQUIRE(failed.ready);
    REQUIRE(failed.error != nullptr);
    std::string message;
    try {
        std::rethrow_exception(failed.error);
    } catch (const std::exception& e) {
        message = e.what();
    }
    REQUIRE(message == "Failed to generate the wipe tower.");
}
