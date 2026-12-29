#include <catch2/catch.hpp>
#include <boost/filesystem.hpp>

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/FDM/WipeTowerCreality.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Utils.hpp"

using namespace Slic3r;

namespace {
DynamicPrintConfig shared_tower_config()
{
    auto config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(1);
    config.set_num_filaments(2);
    const std::pair<const char*, const char*> settings[] = {
        {"printer_model", "SPARKX i8"}, {"multicolor_method", "1"},
        {"single_extruder_multi_material", "1"}, {"support_filament_nozzle_mapping", "0"},
        {"filament_map", "1,1"}, {"filament_map_2", "0,0"}, {"filament_type", "PLA;PLA"},
        {"filament_adhesiveness_category", "0,0"}, {"filament_diameter", "1.75,1.75"},
        {"enable_prime_tower", "1"}, {"prime_tower_width", "40"}, {"prime_tower_enable_framework", "0"},
        {"printable_area", "0x0,260x0,260x260,0x260"}, {"wipe_tower_x", "120"}, {"wipe_tower_y", "120"},
        {"flush_volumes_matrix", "0,45,45,0"}, {"filament_minimal_purge_on_wipe_tower", "15,15"},
        {"print_sequence", "by layer"}, {"initial_layer_print_height", "0.2"}, {"layer_height", "0.2"},
        {"timelapse_type", "-1"}, {"change_filament_gcode", "T[next_extruder]\nG92 E0\n"}
    };
    for (const auto& opt : settings)
        config.set_deserialize_strict(opt.first, opt.second);
    return config;
}
}

TEST_CASE("Nearby model layers consume disjoint ranges of one Creality tower layer", "[SharedWipeTower]")
{
    const bool skip_sparse = GENERATE(false, true);
    const bool finish_only = GENERATE(false, true);
    const int  object_count = GENERATE(2, 3);
    CAPTURE(skip_sparse, finish_only, object_count);
    auto config = shared_tower_config();
    config.set_deserialize_strict("wipe_tower_no_sparse_layers", skip_sparse ? "1" : "0");
    Model model;
    for (int i = 0; i < object_count; ++i) {
        auto* object = model.add_object();
        if (finish_only && i == 0) {
            // Delay the second color until after the shared layers, leaving just tower walls/fill.
            object->add_volume(make_cube(8., 8., 1.8))->config.set("extruder", 1);
            TriangleMesh top = make_cube(8., 8., 1.8);
            top.translate(0., 0., 1.8);
            object->add_volume(std::move(top))->config.set("extruder", 2);
        } else {
            object->add_volume(make_cube(8., 8., 3.6))->config.set("extruder", finish_only ? 1 : (i % 2 + 1));
        }
        object->add_instance()->set_offset(Vec3d(40. + 20. * i, 40., 0.));
        // After the common first layer, the third object drifts outside the tower tolerance first.
        object->config.set_key_value("layer_height", new ConfigOptionFloat(.2 + i * .00018));
        object->ensure_on_bed();
    }
    Print print;
    print.set_status_silent();
    print.apply(model, config);
    print.process();

    size_t physical_layers = 0;
    size_t shared_groups = 0;
    size_t shared_sources = 0;
    size_t next_change = 0;
    bool continuing = false;
    bool ordinary_after_group = false;
    for (const LayerTools& source : print.tool_ordering()) {
        if (!source.has_wipe_tower)
            continue;
        if (!continuing) {
            ++physical_layers;
            next_change = 0;
        }
        if (const auto& range = source.shared_wipe_tower_range) {
            ++shared_sources;
            CHECK(range->tower_layer_idx == physical_layers - 1);
            CHECK(range->change_begin == next_change);
            CHECK(range->change_end >= range->change_begin);
            next_change = range->change_end;
            continuing = !range->last_in_group;
            if (!continuing) {
                ++shared_groups;
                CHECK((next_change == 0) == finish_only);
            }
        } else {
            REQUIRE_FALSE(continuing);
            ordinary_after_group |= shared_groups > 0;
        }
    }
    REQUIRE_FALSE(continuing);
    REQUIRE(shared_groups == 5);
    // Two triples followed by three pairs, or five pairs for just two objects.
    REQUIRE(shared_sources == (object_count == 3 ? 12 : 10));
    REQUIRE(ordinary_after_group);
    REQUIRE(print.wipe_tower_data().tool_changes.size() == physical_layers);

    const auto path = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("shared-tower-%%%%-%%%%.gcode");
    ScopeGuard cleanup([&] {
        boost::system::error_code ec;
        boost::filesystem::remove(path, ec);
    });
    GCodeProcessorResult result;
    REQUIRE_NOTHROW(print.export_gcode(path.string(), &result));
    print.wait_for_gcode_write();
    REQUIRE_FALSE(result.moves.empty());
    CHECK(boost::filesystem::file_size(path) > 0);
}

TEST_CASE("Repeated targets on a shared tower keep their own purge volumes", "[SharedWipeTower]")
{
    PrintConfig config;
    config.apply(shared_tower_config(), true);
    PrintRegionConfig region;
    WipeTowerCreality tower(config, region, 0, Vec3d::Zero(), {{0.f, 45.f}, {45.f, 0.f}}, 0);
    tower.set_extruder(0, config);
    tower.set_extruder(1, config);
    tower.set_filament_categories(config.filament_adhesiveness_category.values);
    tower.plan_toolchange(.2f, .2f, 0, 0);
    tower.plan_toolchange(.4f, .2f, 0, 1, 45.f, 41.f);
    tower.plan_toolchange(.4f, .2f, 1, 0, 45.f, 42.f);
    tower.plan_toolchange(.40012f, .2f, 0, 1, 45.f, 43.f);
    REQUIRE(tower.planned_layer_count() == 2);
    REQUIRE(tower.current_layer_change_count() == 3);
    tower.mark_current_layer_shared();
    std::vector<std::vector<WipeTower::ToolChangeResult>> results;
    tower.generate(results);
    REQUIRE(results.size() == 2);
    REQUIRE(results[1].size() == 3);
    CHECK(results[1][0].purge_volume == Approx(41.));
    CHECK(results[1][1].purge_volume == Approx(42.));
    CHECK(results[1][2].purge_volume == Approx(43.));
}
