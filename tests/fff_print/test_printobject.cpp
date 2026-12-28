#include <catch2/catch.hpp>

#include "libslic3r/libslic3r.h"
#include "libslic3r/Print.hpp"
#include "libslic3r/DoubleWallValidation.hpp"
#include "libslic3r/I18N.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/GCode/ToolOrdering.hpp"

#include "test_data.hpp"

using namespace Slic3r;
using namespace Slic3r::Test;

namespace {
DynamicPrintConfig wall_filament_test_config(const std::vector<std::string> &physical_colors)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    const unsigned int count = static_cast<unsigned int>(physical_colors.size());
    config.set_num_extruders(count);
    config.set_num_filaments(count);
    // Standalone tests do not populate every preset option-key list. Set both
    // physical nozzle and filament counts explicitly, including a complete map.
    config.option<ConfigOptionFloats>("nozzle_diameter")->values.assign(count, 0.4);
    config.option<ConfigOptionFloats>("filament_diameter")->values.assign(count, 1.75);
    config.option<ConfigOptionStrings>("filament_colour")->values = physical_colors;
    config.option<ConfigOptionStrings>("filament_type")->values.assign(count, "PLA");
    config.option<ConfigOptionBool>("support_filament_nozzle_mapping")->value = true;
    config.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode")->value = fmmManual;
    auto &map = config.option<ConfigOptionInts>("filament_map")->values;
    map.clear();
    for (unsigned int filament = 1; filament <= count; ++filament)
        map.push_back(static_cast<int>(filament));
    config.option<ConfigOptionInts>("filament_map_2")->values = build_filament_map_2(map);
    config.option<ConfigOptionInts>("filament_volume_map")->values.assign(count, 0);
    return config;
}
} // namespace

SCENARIO("PrintObject: object layer heights", "[PrintObject]") {
    GIVEN("20mm cube and default initial config, initial layer height of 2mm") {
        WHEN("generate_object_layers() is called for 2mm layer heights and nozzle diameter of 3mm") {
            Slic3r::Print print;
            Slic3r::Test::init_and_process_print({TestMesh::cube_20x20x20}, print, {
        		{ "first_layer_height", 2 },
				{ "layer_height", 		2 },
	            { "nozzle_diameter", 	3 }
	        });
            ConstLayerPtrsAdaptor layers = print.objects().front()->layers();
            THEN("The output vector has 10 entries") {
                REQUIRE(layers.size() == 10);
            }
            AND_THEN("Each layer is approximately 2mm above the previous Z") {
                coordf_t last = 0.0;
                for (size_t i = 0; i < layers.size(); ++ i) {
                    REQUIRE((layers[i]->print_z - last) == Approx(2.0));
                    last = layers[i]->print_z;
                }
            }
        }
        WHEN("generate_object_layers() is called for 10mm layer heights and nozzle diameter of 11mm") {
            Slic3r::Print print;
            Slic3r::Test::init_and_process_print({TestMesh::cube_20x20x20}, print, {
        		{ "first_layer_height", 2 },
				{ "layer_height", 		10 },
	            { "nozzle_diameter", 	11 }
	        });
            ConstLayerPtrsAdaptor layers = print.objects().front()->layers();
			THEN("The output vector has 3 entries") {
                REQUIRE(layers.size() == 3);
            }
            AND_THEN("Layer 0 is at 2mm") {
                REQUIRE(layers.front()->print_z == Approx(2.0));
            }
            AND_THEN("Layer 1 is at 12mm") {
                REQUIRE(layers[1]->print_z == Approx(12.0));
            }
        }
        WHEN("generate_object_layers() is called for 15mm layer heights and nozzle diameter of 16mm") {
            Slic3r::Print print;
            Slic3r::Test::init_and_process_print({TestMesh::cube_20x20x20}, print, {
        		{ "first_layer_height", 2 },
				{ "layer_height", 		15 },
	            { "nozzle_diameter", 	16 }
	        });
            ConstLayerPtrsAdaptor layers = print.objects().front()->layers();
			THEN("The output vector has 2 entries") {
                REQUIRE(layers.size() == 2);
            }
            AND_THEN("Layer 0 is at 2mm") {
                REQUIRE(layers[0]->print_z == Approx(2.0));
            }
            AND_THEN("Layer 1 is at 17mm") {
                REQUIRE(layers[1]->print_z == Approx(17.0));
            }
        }
#if 0
        WHEN("generate_object_layers() is called for 15mm layer heights and nozzle diameter of 5mm") {
            Slic3r::Print print;
            Slic3r::Test::init_and_process_print({TestMesh::cube_20x20x20}, print, {
        		{ "first_layer_height", 2 },
				{ "layer_height", 		15 },
	            { "nozzle_diameter", 	5 }
	        });
			const std::vector<Slic3r::Layer*> &layers = print.objects().front()->layers();
			THEN("The layer height is limited to 5mm.") {
                CHECK(layers.size() == 5);
                coordf_t last = 2.0;
                for (size_t i = 1; i < layers.size(); i++) {
                    REQUIRE((layers[i]->print_z - last) == Approx(5.0));
                    last = layers[i]->print_z;
                }
            }
        }
#endif
    }
}

TEST_CASE("PrintObject: role filament defaults and assignments", "[PrintObject][WallFilament]")
{
    DynamicPrintConfig config = wall_filament_test_config({"#ff0000", "#00ff00", "#0000ff"});
    CHECK(config.opt_int("wall_filament") == 0);
    CHECK(config.opt_int("sparse_infill_filament") == 0);
    CHECK(config.opt_int("solid_infill_filament") == 0);

    Model model;
    Print print;
    Test::init_print({TestMesh::cube_20x20x20}, print, model, config);
    ModelVolume *volume = model.objects.front()->volumes.front();
    volume->config.set_key_value("extruder", new ConfigOptionInt(3));

    int expected_wall = 3;
    int expected_fill = 3;
    SECTION("role filament 0 follows the model volume filament") {
    }
    SECTION("role filament 1 remains an explicit assignment") {
        config.set_key_value("wall_filament", new ConfigOptionInt(1));
        config.set_key_value("sparse_infill_filament", new ConfigOptionInt(1));
        config.set_key_value("solid_infill_filament", new ConfigOptionInt(1));
        expected_wall = expected_fill = 1;
    }
    SECTION("model volume filament overrides object fallback filament") {
        model.objects.front()->config.set_key_value("extruder", new ConfigOptionInt(3));
        volume->config.set_key_value("extruder", new ConfigOptionInt(1));
        expected_wall = expected_fill = 1;
    }
    SECTION("role filaments above 1 remain explicit assignments") {
        config.set_key_value("wall_filament", new ConfigOptionInt(2));
        config.set_key_value("sparse_infill_filament", new ConfigOptionInt(2));
        config.set_key_value("solid_infill_filament", new ConfigOptionInt(2));
        expected_wall = expected_fill = 2;
    }
    SECTION("all walls share an assignment independent of infill") {
        config.set_key_value("wall_filament", new ConfigOptionInt(2));
        expected_wall = 2;
    }

    print.apply(model, config);
    const PrintRegion &print_region = print.objects().front()->all_regions().front().get();
    const PrintRegionConfig &region = print_region.config();
    CHECK(region.wall_filament.value == expected_wall);
    CHECK(print_region.extruder(frExternalPerimeter) == expected_wall);
    CHECK(print_region.extruder(frPerimeter) == expected_wall);
    CHECK(region.sparse_infill_filament.value == expected_fill);
    CHECK(region.solid_infill_filament.value == expected_fill);
}

TEST_CASE("PrintObject: missing filament IDs are reported before slicing", "[PrintObject][FilamentAssignment][19358]")
{
    DynamicPrintConfig config = wall_filament_test_config({"#00ff00"});
    Model model;
    Print print;
    Test::init_print({TestMesh::cube_20x20x20}, print, model, config);

    const int id = GENERATE(2, 4);
    SECTION("model assignment") {
        model.objects.front()->volumes.front()->config.set_key_value("extruder", new ConfigOptionInt(id));
    }
    SECTION("first-layer print sequence") {
        config.set_key_value("first_layer_print_sequence", new ConfigOptionInts({1, id}));
    }
    SECTION("other-layer print sequence") {
        config.set_key_value("other_layers_print_sequence_nums", new ConfigOptionInt(1));
        config.set_key_value("other_layers_print_sequence", new ConfigOptionInts({2, 10, 1, id}));
    }
    SECTION("unused global support assignment") {
        config.set_key_value("enable_support", new ConfigOptionBool(false));
        config.set_key_value("support_filament", new ConfigOptionInt(id));
    }
    SECTION("unused object wall assignment") {
        config.set_key_value("wall_loops", new ConfigOptionInt(0));
        config.set_key_value("brim_type", new ConfigOptionEnum<BrimType>(btNoBrim));
        model.objects.front()->config.set_key_value("wall_filament", new ConfigOptionInt(id));
    }

    // The complete untranslated template must reach the callback before the ID is inserted.
    ScopeGuard restore_translation([previous = I18N::translate_fn] { I18N::set_translate_callback(previous); });
    I18N::set_translate_callback([](const char* text) -> std::string {
        if (std::string(text) == "Filament %1% was not found. Please select another filament before slicing.")
            return "Missing filament [%1%]";
        return text;
    });
    REQUIRE_THROWS_WITH(print.apply(model, config), "Missing filament [" + std::to_string(id) + "]");
}

TEST_CASE("PrintObject: local wall assignments apply to every wall", "[PrintObject][WallFilament]")
{
    const int scope = GENERATE(0, 1, 2, 3); // Object, part, modifier, height range.
    const bool incremental = GENERATE(false, true);
    CAPTURE(scope, incremental);
    DynamicPrintConfig config = wall_filament_test_config({"#ff0000", "#00ff00", "#0000ff"});
    config.set_key_value("wall_filament", new ConfigOptionInt(1));
    config.set_key_value("sparse_infill_filament", new ConfigOptionInt(1));
    config.set_key_value("solid_infill_filament", new ConfigOptionInt(1));

    TriangleMesh mesh = Test::mesh(TestMesh::cube_20x20x20);
    mesh.scale(Vec3f(1.f, 1.f, 0.06f));
    Model model;
    Print print;
    Test::init_print({mesh}, print, model, config);
    ModelObject *object = model.objects.front();
    ModelVolume *part = object->volumes.front();
    ModelVolume *modifier = scope == 2 ? object->add_volume(*part, ModelVolumeType::PARAMETER_MODIFIER) : nullptr;
    if (modifier != nullptr) {
        // add_volume(ModelVolume) preserves IDs for model copies. This new
        // modifier must be distinct for incremental region lookup by ID.
        modifier->set_new_unique_id();
        modifier->config.erase("extruder");
        REQUIRE(modifier->id() != part->id());
    }
    const auto assign_wall = [&](int filament) {
        const auto assign = [filament](auto &target) {
            target.set_key_value("wall_filament", new ConfigOptionInt(filament));
        };
        switch (scope) {
        case 0: assign(object->config); break;
        case 1: assign(part->config); break;
        case 2: assign(modifier->config); break;
        case 3: {
            auto &range = object->layer_config_ranges[{0., 1.2}];
            range.set_key_value("layer_height", new ConfigOptionFloat(config.opt_float("layer_height")));
            assign(range);
            break;
        }
        }
    };
    const auto check_wall = [&](int filament) {
        std::vector<int> region_wall_filaments;
        bool found = false;
        for (const auto &region_ref : print.objects().front()->all_regions()) {
            const PrintRegion &region = region_ref.get();
            region_wall_filaments.push_back(region.config().wall_filament.value);
            if (region.config().wall_filament.value != filament)
                continue;
            found = true;
            CHECK(region.extruder(frExternalPerimeter) == filament);
            CHECK(region.extruder(frPerimeter) == filament);
            CHECK(region.config().sparse_infill_filament.value == 1);
            CHECK(region.config().solid_infill_filament.value == 1);
        }
        const int applied_modifier_filament = modifier == nullptr ? 0 :
            print.objects().front()->model_object()->volumes.back()->config.opt_int("wall_filament");
        CAPTURE(filament, region_wall_filaments, applied_modifier_filament);
        REQUIRE(found);
    };

    assign_wall(incremental ? 1 : 2);
    print.apply(model, config);
    check_wall(incremental ? 1 : 2);
    if (incremental) {
        // Exercise changing the initial same-as-parent modifier after its
        // first toolpaths have been generated.
        print.process();
        assign_wall(2);
        print.apply(model, config);
        check_wall(2);
    }
    print.apply(model, config);
    check_wall(2);
}

TEST_CASE("PrintObject: ordinary inner and outer walls use the wall filament", "[PrintObject][WallFilament]")
{
    const auto generator = GENERATE(PerimeterGeneratorType::Classic, PerimeterGeneratorType::Arachne);
    DynamicPrintConfig config = wall_filament_test_config({"#ff0000", "#00ff00"});
    config.set_key_value("wall_loops", new ConfigOptionInt(3));
    config.set_key_value("wall_generator", new ConfigOptionEnum<PerimeterGeneratorType>(generator));
    config.set_key_value("wall_filament", new ConfigOptionInt(2));

    TriangleMesh mesh = Test::mesh(TestMesh::cube_20x20x20);
    mesh.scale(Vec3f(1.f, 1.f, 0.06f));
    Model model;
    Print print;
    Test::init_print({mesh}, print, model, config);
    model.objects.front()->config.set_key_value("extruder", new ConfigOptionInt(1));
    print.apply(model, config);
    print.process();

    ToolOrdering ordering(print, unsigned(-1));
    bool found_outer = false;
    bool found_inner = false;
    for (const Layer *layer : print.objects().front()->layers()) {
        const LayerTools &layer_tools = ordering.tools_for_layer(layer->print_z);
        for (const LayerRegion *layer_region : layer->regions()) {
            for (const ExtrusionEntity *entity : layer_region->perimeters.entities) {
                const auto *walls = dynamic_cast<const ExtrusionEntityCollection *>(entity);
                REQUIRE(walls != nullptr);
                CHECK(layer_tools.extruder(*walls, layer_region->region()) == 1);
                found_inner |= std::any_of(walls->entities.begin(), walls->entities.end(),
                    [](const ExtrusionEntity *wall) { return is_inner_wall_extrusion(*wall); });
                found_outer |= std::any_of(walls->entities.begin(), walls->entities.end(),
                    [](const ExtrusionEntity *wall) { return !is_inner_wall_extrusion(*wall); });
            }
        }
    }
    CHECK(found_inner);
    CHECK(found_outer);
}

TEST_CASE("PrintObject: mixed filament selects each inner wall filament", "[PrintObject][MixedFilament]")
{
    DynamicPrintConfig config = wall_filament_test_config({"#ff0000", "#00ff00"});
    config.set_key_value("wall_loops", new ConfigOptionInt(3));
    config.set_key_value("wall_filament", new ConfigOptionInt(3));

    const std::vector<std::string> colors = {"#ff0000", "#00ff00"};
    MixedFilamentManager mixed;
    mixed.add_custom_filament(1, 2, 50, colors);
    mixed.mixed_filaments().back().inner_wall_filaments = {2, 1};
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(mixed.serialize_custom_entries()));

    Model model;
    Print print;
    Test::init_print({TestMesh::cube_20x20x20}, print, model, config);
    // Match the GUI's initial object material so Default infill roles resolve.
    model.objects.front()->config.set_key_value("extruder", new ConfigOptionInt(1));
    print.apply(model, config);
    print.process();

    const PrintRegionConfig &region = print.objects().front()->all_regions().front().get().config();
    REQUIRE(region.wall_filament.value == 3);
    REQUIRE(print.objects().front()->all_regions().front().get().extruder(frPerimeter) == 3);

    ToolOrdering ordering(print, unsigned(-1));
    bool found_outer = false;
    bool found_first_inner = false;
    bool found_second_inner = false;
    for (const Layer *layer : print.objects().front()->layers()) {
        const LayerTools &layer_tools = ordering.tools_for_layer(layer->print_z);
        for (const LayerRegion *layer_region : layer->regions()) {
            for (const ExtrusionEntity *entity : layer_region->perimeters.entities) {
                const auto *walls = dynamic_cast<const ExtrusionEntityCollection *>(entity);
                REQUIRE(walls != nullptr);
                const bool has_inner = std::any_of(walls->entities.begin(), walls->entities.end(),
                    [](const ExtrusionEntity *wall) { return is_inner_wall_extrusion(*wall); });
                const bool has_outer = std::any_of(walls->entities.begin(), walls->entities.end(),
                    [](const ExtrusionEntity *wall) { return !is_inner_wall_extrusion(*wall); });
                CHECK_FALSE((has_inner && has_outer));
                if (has_inner) {
                    REQUIRE(walls->inset_idx > 0);
                    if (walls->inset_idx == 1) {
                        found_first_inner = true;
                        CHECK(layer_tools.extruder(*walls, layer_region->region()) == 1);
                    } else if (walls->inset_idx == 2) {
                        found_second_inner = true;
                        CHECK(layer_tools.extruder(*walls, layer_region->region()) == 0);
                    }
                }
                found_outer |= has_outer;
            }
        }
    }
    CHECK(found_first_inner);
    CHECK(found_second_inner);
    CHECK(found_outer);
}

TEST_CASE("PrintObject: single component virtual filament resolves body and inner walls", "[PrintObject][MixedFilament]")
{
    DynamicPrintConfig config = wall_filament_test_config({"#ff0000", "#00ff00"});
    config.set_key_value("wall_loops", new ConfigOptionInt(3));
    config.set_key_value("wall_filament", new ConfigOptionInt(3));
    config.set_key_value("enable_mixed_color_sublayer", new ConfigOptionBool(true));

    const std::vector<std::string> colors = {"#ff0000", "#00ff00"};
    MixedFilamentManager mixed;
    mixed.add_custom_filament(1, 1, 0, colors);
    mixed.mixed_filaments().back().inner_wall_filaments = {2, 1};
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(mixed.serialize_custom_entries()));

    Model model;
    Print print;
    Test::init_print({TestMesh::cube_20x20x20}, print, model, config);
    // Match the GUI's initial object material so Default infill roles resolve.
    model.objects.front()->config.set_key_value("extruder", new ConfigOptionInt(1));
    print.apply(model, config);
    print.process();

    ToolOrdering ordering(print, unsigned(-1));
    bool found_outer = false;
    bool found_first_inner = false;
    bool found_second_inner = false;
    for (const Layer *layer : print.objects().front()->layers()) {
        const LayerTools &layer_tools = ordering.tools_for_layer(layer->print_z);
        for (const LayerRegion *layer_region : layer->regions()) {
            for (const ExtrusionEntity *entity : layer_region->perimeters.entities) {
                const auto *walls = dynamic_cast<const ExtrusionEntityCollection *>(entity);
                REQUIRE(walls != nullptr);
                const bool has_inner = std::any_of(walls->entities.begin(), walls->entities.end(),
                    [](const ExtrusionEntity *wall) { return is_inner_wall_extrusion(*wall); });
                const bool has_outer = std::any_of(walls->entities.begin(), walls->entities.end(),
                    [](const ExtrusionEntity *wall) { return !is_inner_wall_extrusion(*wall); });
                CHECK_FALSE((has_inner && has_outer));
                if (has_inner) {
                    REQUIRE(walls->inset_idx > 0);
                    if (walls->inset_idx == 1) {
                        found_first_inner = true;
                        CHECK(layer_tools.extruder(*walls, layer_region->region()) == 1);
                    } else if (walls->inset_idx == 2) {
                        found_second_inner = true;
                        CHECK(layer_tools.extruder(*walls, layer_region->region()) == 0);
                    }
                } else if (has_outer) {
                    found_outer = true;
                    CHECK(layer_tools.extruder(*walls, layer_region->region()) == 0);
                }
            }
        }
    }
    CHECK(found_first_inner);
    CHECK(found_second_inner);
    CHECK(found_outer);
}


TEST_CASE("PrintObject: dual-wall painting takes priority over wall and infill assignments", "[PrintObject][InnerWall][MixedFilament]")
{
    const int scope = GENERATE(0, 1, 2, 3, 4);
    const bool incremental = GENERATE(false, true);
    CAPTURE(scope, incremental); // Global, object, part, height range, modifier.

    const std::vector<std::string> colors = {"#ff0000", "#00ff00", "#0000ff"};
    DynamicPrintConfig config = wall_filament_test_config(colors);
    config.set_key_value("wall_loops", new ConfigOptionInt(3));
    config.set_key_value("enable_mixed_color_sublayer", new ConfigOptionBool(true));
    config.set_key_value("wall_filament", new ConfigOptionInt(1));

    // F4 has a pure outer wall, a physical first inner wall, and a hidden
    // mixed second inner wall. Keeping F4 in the painted region is essential:
    // replacing it with F2 or F5 would lose the per-wall recipe.
    MixedFilamentManager mixed;
    mixed.add_custom_filament(1, 1, 0, colors);
    mixed.add_custom_filament(1, 2, 50, colors);
    mixed.mixed_filaments()[0].inner_wall_filaments = {2, 5};
    mixed.mixed_filaments()[1].internal = true;
    mixed.mixed_filaments()[1].inner_wall_owner_stable_id = mixed.mixed_filaments()[0].stable_id;
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(mixed.serialize_custom_entries()));

    Model model;
    Print print;
    Test::init_print({TestMesh::cube_20x20x20}, print, model, config);
    ModelObject *object = model.objects.front();
    ModelVolume *volume = object->volumes.front();
    object->config.set_key_value("extruder", new ConfigOptionInt(1));

    ModelVolume *modifier = scope == 4 ? object->add_volume(*volume, ModelVolumeType::PARAMETER_MODIFIER) : nullptr;
    if (modifier != nullptr) {
        modifier->set_new_unique_id();
        modifier->config.erase("extruder");
        REQUIRE(modifier->id() != volume->id());
    }
    auto assign_roles = [&](int filament) {
        auto assign = [filament](auto &target) {
            target.set_key_value("wall_filament", new ConfigOptionInt(filament));
            target.set_key_value("sparse_infill_filament", new ConfigOptionInt(filament));
            target.set_key_value("solid_infill_filament", new ConfigOptionInt(filament));
        };
        switch (scope) {
        case 0: assign(config); break;
        case 1: assign(object->config); break;
        case 2: assign(volume->config); break;
        case 3: assign(object->layer_config_ranges[{0., 20.}]); break;
        case 4: assign(modifier->config); break;
        }
    };
    // Create the same height-range layout before both applies, so changing its
    // role values also exercises updating an existing painted region.
    assign_roles(incremental ? 0 : 3);
    TriangleSelector selector(volume->mesh());
    for (size_t i = 0; i < volume->mesh().its.indices.size(); ++i)
        selector.set_facet(static_cast<int>(i), EnforcerBlockerType::Extruder4);
    REQUIRE(volume->mmu_segmentation_facets.set(selector));

    auto check_painted_regions = [&]() {
        size_t painted_regions = 0;
        const auto &manager = print.mixed_filament_manager();
        for (const auto &region_ref : print.objects().front()->all_regions()) {
            const PrintRegionConfig &region = region_ref.get().config();
            if (region.wall_filament.value != 4)
                continue;
            ++painted_regions;
            CHECK(region_ref.get().extruder(frPerimeter) == 4);
            CHECK(region.sparse_infill_filament.value == 4);
            CHECK(region.solid_infill_filament.value == 4);
            CHECK(manager.resolve_inner_wall_filament(region.wall_filament.value, colors.size(), 0) == 2);
            CHECK(manager.resolve_inner_wall_filament(region.wall_filament.value, colors.size(), 1) == 5);
            // Fill follows the deepest explicit inner wall, including its
            // virtual mixed ID, rather than the outer-wall component.
            CHECK(manager.resolve_infill_filament(region.sparse_infill_filament.value, colors.size()) == 5);
            CHECK(manager.resolve_infill_filament(region.solid_infill_filament.value, colors.size()) == 5);
        }
        REQUIRE(painted_regions > 0);
    };

    print.apply(model, config);
    check_painted_regions();
    if (incremental) {
        assign_roles(3);
        print.apply(model, config);
        check_painted_regions();
    }
    // Reapplying unchanged inputs must preserve the same painted recipe.
    print.apply(model, config);
    check_painted_regions();
}

TEST_CASE("PrintObject: ordinary painting preserves role filament inheritance", "[PrintObject][InnerWall][MixedFilament]")
{
    const int painted_filament = GENERATE(2, 4);
    const int role_assignment = GENERATE(0, 1, 3);
    const bool incremental = GENERATE(false, true);
    CAPTURE(painted_filament, role_assignment, incremental);

    const std::vector<std::string> colors = {"#ff0000", "#00ff00", "#0000ff"};
    DynamicPrintConfig config = wall_filament_test_config(colors);
    config.set_key_value("wall_filament", new ConfigOptionInt(1));
    MixedFilamentManager mixed;
    mixed.add_custom_filament(1, 2, 50, colors); // F4 has no inner-wall overrides.
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(mixed.serialize_custom_entries()));

    Model model;
    Print print;
    Test::init_print({TestMesh::cube_20x20x20}, print, model, config);
    ModelObject *object = model.objects.front();
    ModelVolume *volume = object->volumes.front();
    object->config.set_key_value("extruder", new ConfigOptionInt(1));
    TriangleSelector selector(volume->mesh());
    for (size_t i = 0; i < volume->mesh().its.indices.size(); ++i)
        selector.set_facet(static_cast<int>(i), static_cast<EnforcerBlockerType>(painted_filament));
    REQUIRE(volume->mmu_segmentation_facets.set(selector));

    auto assign_roles = [&](int filament) {
        config.set_key_value("sparse_infill_filament", new ConfigOptionInt(filament));
        config.set_key_value("solid_infill_filament", new ConfigOptionInt(filament));
    };
    auto check_painted_regions = [&](int assignment) {
        size_t painted_regions = 0;
        for (const auto &region_ref : print.objects().front()->all_regions()) {
            const PrintRegionConfig &region = region_ref.get().config();
            if (region.wall_filament.value != painted_filament)
                continue;
            ++painted_regions;
            CHECK(region_ref.get().extruder(frExternalPerimeter) == painted_filament);
            CHECK(region_ref.get().extruder(frPerimeter) == painted_filament);
            // Preserve ordinary painting's existing fill inheritance: fill
            // matching the parent's outer wall follows the paint; an
            // independently assigned fill remains on its explicit filament.
            const int expected_fill = assignment == 3 ? 3 : painted_filament;
            CHECK(region.sparse_infill_filament.value == expected_fill);
            CHECK(region.solid_infill_filament.value == expected_fill);
        }
        REQUIRE(painted_regions > 0);
    };

    assign_roles(incremental ? 0 : role_assignment);
    print.apply(model, config);
    check_painted_regions(incremental ? 0 : role_assignment);
    if (incremental) {
        assign_roles(role_assignment);
        print.apply(model, config);
        check_painted_regions(role_assignment);
    }
}

TEST_CASE("PrintObject: unused double wall recipes enforce the global wall count", "[PrintObject][MixedFilament][DoubleWallValidation]")
{
    const int wall_loops = GENERATE(0, 1, 2, 4);
    const std::vector<std::string> colors = {"#ff0000", "#00ff00"};
    DynamicPrintConfig config = wall_filament_test_config(colors);
    config.set_key_value("wall_generator", new ConfigOptionEnum<PerimeterGeneratorType>(PerimeterGeneratorType::Classic));
    // The default Marlin relative-E template requires a reset at each layer.
    config.set_key_value("layer_change_gcode", new ConfigOptionString("G92 E0"));
    config.set_key_value("wall_loops", new ConfigOptionInt(wall_loops));
    config.set_key_value("wall_filament", new ConfigOptionInt(1));
    // Standalone full defaults leave infill roles at 0; real objects select a
    // physical material. Give Flow validation a complete role-to-nozzle route.
    config.set_key_value("sparse_infill_filament", new ConfigOptionInt(1));
    config.set_key_value("solid_infill_filament", new ConfigOptionInt(1));
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors);
    manager.mixed_filaments().front().inner_wall_filaments = {2};
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(manager.serialize_custom_entries()));

    Model model;
    Print print;
    Test::init_print({TestMesh::cube_20x20x20}, print, model, config);
    REQUIRE(print.objects().size() == 1);
    for (const auto& region : print.objects().front()->all_regions())
        REQUIRE(region.get().config().wall_filament.value == 1);

    const auto error = print.validate();
    CAPTURE(wall_loops, error.string);
    if (wall_loops < 2) {
        CHECK(error.string == kDoubleWallWallLoopsValidationMessage);
        CHECK(error.opt_key == "wall_loops");
        CHECK(error.type == STRING_EXCEPT_PROCESS_PARAMETER_MUTEX);
        CHECK(error.object == nullptr);
    } else {
        CHECK(error.string.empty());
    }
}

TEST_CASE("PrintObject: double wall generator validation follows project and object edits", "[PrintObject][MixedFilament][DoubleWallValidation][DoubleWallWallGeneratorValidation]")
{
    const std::vector<std::string> colors = {"#ff0000", "#00ff00"};
    DynamicPrintConfig config = wall_filament_test_config(colors);
    config.set_key_value("layer_change_gcode", new ConfigOptionString("G92 E0"));
    config.set_key_value("wall_loops", new ConfigOptionInt(2));
    config.set_key_value("wall_generator", new ConfigOptionEnum<PerimeterGeneratorType>(PerimeterGeneratorType::Arachne));
    config.set_key_value("wall_filament", new ConfigOptionInt(1));
    config.set_key_value("sparse_infill_filament", new ConfigOptionInt(1));
    config.set_key_value("solid_infill_filament", new ConfigOptionInt(1));
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 2, 50, colors); // Ordinary public mixture, F3.
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(manager.serialize_custom_entries()));

    Model model;
    Print print;
    Test::init_print({TestMesh::cube_20x20x20, TestMesh::cube_20x20x20}, print, model, config);
    REQUIRE(print.objects().size() == 2);
    auto check_valid = [&] {
        const auto result = print.validate();
        INFO(result.string);
        REQUIRE(result.string.empty());
    };
    auto check_generator_error = [&](const ModelObject* expected_object) {
        const auto result = print.validate();
        INFO(result.string);
        CHECK(result.string == kDoubleWallWallGeneratorValidationMessage);
        CHECK(result.opt_key == "wall_generator");
        CHECK(result.type == STRING_EXCEPT_PROCESS_PARAMETER_MUTEX);
        CHECK(result.object == expected_object);
    };
    auto set_global_generator = [&](PerimeterGeneratorType generator) {
        config.set_key_value("wall_generator", new ConfigOptionEnum<PerimeterGeneratorType>(generator));
        print.apply(model, config);
    };
    auto set_object_generator = [&](size_t index, PerimeterGeneratorType generator) {
        model.objects[index]->config.set_key_value("wall_generator", new ConfigOptionEnum<PerimeterGeneratorType>(generator));
        print.apply(model, config);
    };

    // Ordinary mixtures permit Arachne. Adding a public double-wall recipe
    // changes validation even though every model still uses physical F1.
    check_valid();
    manager.add_custom_filament(1, 1, 0, colors); // Unassigned double-wall owner, F4.
    manager.mixed_filaments().back().inner_wall_filaments = {2};
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(manager.serialize_custom_entries()));
    print.apply(model, config);
    for (const PrintObject* object : print.objects())
        for (const auto& region : object->all_regions())
            REQUIRE(region.get().config().wall_filament.value == 1);
    check_generator_error(nullptr);
    set_global_generator(PerimeterGeneratorType::Classic);
    check_valid();

    SECTION("the global choice is enforced even when every object overrides it") {
        set_object_generator(0, PerimeterGeneratorType::Classic);
        set_object_generator(1, PerimeterGeneratorType::Classic);
        set_global_generator(PerimeterGeneratorType::Arachne);
        check_generator_error(nullptr);

        // Keep the pre-existing wall-count error first when both settings
        // are invalid, then expose the generator error after repairing it.
        config.set_key_value("wall_loops", new ConfigOptionInt(1));
        print.apply(model, config);
        const auto wall_count_error = print.validate();
        CHECK(wall_count_error.string == kDoubleWallWallLoopsValidationMessage);
        CHECK(wall_count_error.opt_key == "wall_loops");
        CHECK(wall_count_error.type == STRING_EXCEPT_PROCESS_PARAMETER_MUTEX);
        CHECK(wall_count_error.object == nullptr);
        config.set_key_value("wall_loops", new ConfigOptionInt(2));
        print.apply(model, config);
        check_generator_error(nullptr);
        set_global_generator(PerimeterGeneratorType::Classic);
        check_valid();
        set_global_generator(PerimeterGeneratorType::Arachne);
        check_generator_error(nullptr);
    }
    SECTION("object overrides report the affected model and recover independently") {
        set_object_generator(1, PerimeterGeneratorType::Arachne);
        check_generator_error(print.objects()[1]->model_object());
        set_object_generator(0, PerimeterGeneratorType::Arachne);
        check_generator_error(print.objects()[0]->model_object());
        set_object_generator(0, PerimeterGeneratorType::Classic);
        check_generator_error(print.objects()[1]->model_object());
        set_object_generator(1, PerimeterGeneratorType::Classic);
        check_valid();
        set_object_generator(1, PerimeterGeneratorType::Arachne);
        check_generator_error(print.objects()[1]->model_object());
    }

    // Removing the unused double-wall owner reloads the definitions and
    // releases either kind of Arachne restriction on the existing Print.
    manager.mixed_filaments().back().deleted = true;
    manager.mixed_filaments().back().enabled = false;
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(manager.serialize_custom_entries()));
    print.apply(model, config);
    check_valid();
}

TEST_CASE("PrintObject: local wall-count overrides only block double wall regions", "[PrintObject][InnerWall][MixedFilament][DoubleWallValidation]")
{
    const int scope = GENERATE(0, 1, 2, 3); // Object, part, height range, painted part.
    const bool use_double_wall = GENERATE(false, true);
    const std::vector<std::string> colors = {"#ff0000", "#00ff00"};
    DynamicPrintConfig config = wall_filament_test_config(colors);
    config.set_key_value("wall_generator", new ConfigOptionEnum<PerimeterGeneratorType>(PerimeterGeneratorType::Classic));
    // The default Marlin relative-E template requires a reset at each layer.
    config.set_key_value("layer_change_gcode", new ConfigOptionString("G92 E0"));
    config.set_key_value("wall_loops", new ConfigOptionInt(2));
    config.set_key_value("wall_filament", new ConfigOptionInt(1));
    // Standalone full defaults leave infill roles at 0; real objects select a
    // physical material. Give Flow validation a complete role-to-nozzle route.
    config.set_key_value("sparse_infill_filament", new ConfigOptionInt(1));
    config.set_key_value("solid_infill_filament", new ConfigOptionInt(1));
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors); // F3.
    manager.mixed_filaments().front().inner_wall_filaments = {2};
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(manager.serialize_custom_entries()));

    Model model;
    Print print;
    Test::init_print({TestMesh::cube_20x20x20}, print, model, config);
    ModelObject* object = model.objects.front();
    ModelVolume* volume = object->volumes.front();
    const int selected_filament = use_double_wall ? 3 : 1;
    auto set_local_config = [&](int loops) {
        auto set_values = [&](auto& target) {
            target.set_key_value("wall_loops", new ConfigOptionInt(loops));
            target.set_key_value("wall_filament", new ConfigOptionInt(selected_filament));
        };
        switch (scope) {
        case 0: set_values(object->config); break;
        case 1: set_values(volume->config); break;
        case 2: {
            auto& range = object->layer_config_ranges[{0., 20.}];
            // Layer ranges also define a layer-height schedule, even when this
            // test only changes wall settings within the range.
            range.set_key_value("layer_height", new ConfigOptionFloat(config.opt_float("layer_height")));
            set_values(range);
            break;
        }
        case 3:
            volume->config.set_key_value("wall_loops", new ConfigOptionInt(loops));
            break;
        }
    };
    if (scope == 3) {
        TriangleSelector selector(volume->mesh());
        for (size_t i = 0; i < volume->mesh().its.indices.size(); ++i)
            selector.set_facet(static_cast<int>(i), static_cast<EnforcerBlockerType>(selected_filament));
        REQUIRE(volume->mmu_segmentation_facets.set(selector));
    }

    set_local_config(1);
    print.apply(model, config);
    const auto error = print.validate();
    CAPTURE(scope, use_double_wall, error.string);
    if (use_double_wall) {
        CHECK(error.string == kDoubleWallWallLoopsValidationMessage);
        CHECK(error.opt_key == "wall_loops");
        CHECK(error.type == STRING_EXCEPT_PROCESS_PARAMETER_MUTEX);
        CHECK(error.object == print.objects().front()->model_object());
    } else {
        CHECK(error.string.empty());
    }

    // Raising the same override clears the error on the existing Print,
    // including its previously materialized painted regions.
    set_local_config(2);
    print.apply(model, config);
    const auto repaired = print.validate();
    CAPTURE(repaired.string);
    CHECK(repaired.string.empty());
}

TEST_CASE("PrintObject: double wall paint validation stays within its source part", "[PrintObject][InnerWall][MixedFilament][DoubleWallValidation]")
{
    const std::vector<std::string> colors = {"#ff0000", "#00ff00"};
    DynamicPrintConfig config = wall_filament_test_config(colors);
    config.set_key_value("wall_generator", new ConfigOptionEnum<PerimeterGeneratorType>(PerimeterGeneratorType::Classic));
    // The default Marlin relative-E template requires a reset at each layer.
    config.set_key_value("layer_change_gcode", new ConfigOptionString("G92 E0"));
    config.set_key_value("wall_loops", new ConfigOptionInt(2));
    config.set_key_value("wall_filament", new ConfigOptionInt(1));
    config.set_key_value("sparse_infill_filament", new ConfigOptionInt(1));
    config.set_key_value("solid_infill_filament", new ConfigOptionInt(1));
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors); // F3.
    manager.mixed_filaments().front().inner_wall_filaments = {2};
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(manager.serialize_custom_entries()));

    Model model;
    Print print;
    Test::init_print({TestMesh::cube_20x20x20}, print, model, config);
    ModelObject* object = model.objects.front();
    ModelVolume* painted = object->volumes.front();
    ModelVolume* ordinary = object->add_volume(Test::mesh(TestMesh::cube_20x20x20));
    ordinary->set_offset(Vec3d(40., 0., 0.));
    ordinary->config.set_key_value("wall_loops", new ConfigOptionInt(1));
    auto paint_double_wall = [](ModelVolume* volume) {
        TriangleSelector selector(volume->mesh());
        for (size_t i = 0; i < volume->mesh().its.indices.size(); ++i)
            selector.set_facet(static_cast<int>(i), EnforcerBlockerType::Extruder3);
        REQUIRE(volume->mmu_segmentation_facets.set(selector));
    };
    paint_double_wall(painted);
    print.apply(model, config);

    // PrintApply creates this unused candidate even though the second part
    // has no double-wall paint. It must not become a validation error.
    bool has_unused_candidate = false;
    for (const auto& range : print.objects().front()->shared_regions()->layer_ranges) {
        for (const auto& region : range.painted_regions) {
            const auto& parent = range.volume_regions.at(size_t(region.parent));
            if (parent.model_volume->id() == ordinary->id() && region.extruder_id == 3 &&
                region.region->config().wall_loops.value == 1)
                has_unused_candidate = true;
        }
    }
    REQUIRE(has_unused_candidate);
    const auto valid = print.validate();
    INFO(valid.string);
    CHECK(valid.string.empty());

    SECTION("actual double wall paint on the one-wall part is rejected") {
        paint_double_wall(ordinary);
    }
    SECTION("an explicit double wall role is still rejected without paint") {
        ordinary->config.set_key_value("wall_filament", new ConfigOptionInt(3));
    }
    SECTION("a modifier follows its painted model-part parent") {
        ModelVolume* modifier = object->add_volume(Test::mesh(TestMesh::cube_20x20x20),
                                                   ModelVolumeType::PARAMETER_MODIFIER);
        modifier->config.set_key_value("wall_loops", new ConfigOptionInt(1));
    }
    print.apply(model, config);
    const auto invalid = print.validate();
    INFO(invalid.string);
    CHECK(invalid.string == kDoubleWallWallLoopsValidationMessage);
    CHECK(invalid.opt_key == "wall_loops");
    CHECK(invalid.type == STRING_EXCEPT_PROCESS_PARAMETER_MUTEX);
}

TEST_CASE("PrintObject: filament mapping refreshes physical-nozzle slicing parameters", "[PrintObject][FilamentMap]")
{
    DynamicPrintConfig config = wall_filament_test_config({"#ff0000", "#00ff00"});
    config.option<ConfigOptionFloats>("nozzle_diameter")->values  = {0.2, 0.4};
    config.option<ConfigOptionFloats>("min_layer_height")->values = {0.04, 0.08};
    config.option<ConfigOptionFloats>("max_layer_height")->values = {0.14, 0.32};
    config.option<ConfigOptionInts>("filament_map")->values       = {1, 2};

    Model model;
    Print print;
    Test::init_print({TestMesh::cube_20x20x20, TestMesh::cube_20x20x20}, print, model, config);
    model.objects[0]->volumes.front()->config.set_key_value("extruder", new ConfigOptionInt(1));
    model.objects[1]->volumes.front()->config.set_key_value("extruder", new ConfigOptionInt(2));
    print.apply(model, config);

    const SlicingParameters first_before  = print.objects()[0]->slicing_parameters();
    const SlicingParameters second_before = print.objects()[1]->slicing_parameters();
    REQUIRE(first_before.min_layer_height == Approx(0.04));
    REQUIRE(first_before.max_layer_height == Approx(0.20));
    REQUIRE(second_before.min_layer_height == Approx(0.08));
    REQUIRE(second_before.max_layer_height == Approx(0.32));
    REQUIRE_FALSE(equal_layering(first_before, second_before));

    // Reassign both logical filaments to the same 0.4 mm physical nozzle. The
    // cached SlicingParameters must be rebuilt from the new physical mapping.
    config.option<ConfigOptionInts>("filament_map")->values = {2, 2};
    config.option<ConfigOptionInts>("filament_map_2")->values = {1, 1};
    print.apply(model, config);

    const SlicingParameters first_after  = print.objects()[0]->slicing_parameters();
    const SlicingParameters second_after = print.objects()[1]->slicing_parameters();
    REQUIRE(first_after.min_layer_height == Approx(0.08));
    REQUIRE(first_after.max_layer_height == Approx(0.32));
    REQUIRE(equal_layering(first_after, second_after));
}

TEST_CASE("PrintObject: painted double wall recipe colors every inner wall", "[PrintObject][InnerWall][MixedFilament][DoubleWallAllInnerWalls]")
{
    const int wall_loops = GENERATE(2, 3, 4);
    const auto generator = GENERATE(PerimeterGeneratorType::Classic, PerimeterGeneratorType::Arachne);
    const int base_wall = GENERATE(1, 3);
    const bool sublayers = GENERATE(false, true);
    CAPTURE(wall_loops, int(generator), base_wall, sublayers);

    const std::vector<std::string> colors = {"#ff0000", "#00ff00", "#0000ff"};
    DynamicPrintConfig config = wall_filament_test_config(colors);
    config.set_key_value("wall_loops", new ConfigOptionInt(wall_loops));
    config.set_key_value("wall_generator", new ConfigOptionEnum<PerimeterGeneratorType>(generator));
    config.set_key_value("wall_filament", new ConfigOptionInt(base_wall));
    config.set_key_value("sparse_infill_filament", new ConfigOptionInt(1));
    config.set_key_value("solid_infill_filament", new ConfigOptionInt(1));
    config.set_key_value("enable_mixed_color_sublayer", new ConfigOptionBool(sublayers));
    config.set_key_value("layer_change_gcode", new ConfigOptionString("G92 E0"));

    // F4 owns a pure F1 outer wall and one shared F5 inner-wall recipe.
    // Neither inner component is F1, so falling back to the outer is observable.
    MixedFilamentManager mixed;
    mixed.add_custom_filament(1, 1, 0, colors);
    mixed.add_custom_filament(2, 3, 50, colors);
    mixed.mixed_filaments()[0].inner_wall_filaments = {5};
    mixed.mixed_filaments()[1].internal = true;
    mixed.mixed_filaments()[1].inner_wall_owner_stable_id = mixed.mixed_filaments()[0].stable_id;
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(mixed.serialize_custom_entries()));

    // Six normal layers suffice to exercise both complete-layer alternation
    // and the first-layer exception followed by mixed sublayer groups.
    TriangleMesh mesh = Test::mesh(TestMesh::cube_20x20x20);
    mesh.scale(Vec3f(1.f, 1.f, 0.06f));
    Model model;
    Print print;
    Test::init_print({mesh}, print, model, config);
    ModelObject* object = model.objects.front();
    object->config.set_key_value("extruder", new ConfigOptionInt(1));
    ModelVolume* volume = object->volumes.front();
    TriangleSelector selector(volume->mesh());
    for (size_t facet = 0; facet < volume->mesh().its.indices.size(); ++facet)
        selector.set_facet(static_cast<int>(facet), EnforcerBlockerType::Extruder4);
    REQUIRE(volume->mmu_segmentation_facets.set(selector));
    print.apply(model, config);
    REQUIRE(print.objects().size() == 1);
    print.process();
    const PrintObject* print_object = print.objects().front();
    REQUIRE(print_object->layers().size() >= 3);

    ToolOrdering ordering(print, unsigned(-1));
    bool saw_sublayer_group = false;
    bool saw_inner_component_a = false;
    bool saw_inner_component_b = false;
    for (const Layer* layer : print_object->layers()) {
        CAPTURE(layer->id(), layer->print_z);
        const LayerTools& tools = ordering.tools_for_layer(layer->print_z);
        const unsigned int expected_inner = tools.resolve_mixed_slot(4); // F5, zero based.
        if (sublayers && tools.layer_index > 0) {
            REQUIRE(expected_inner == 4);
            const auto* group = tools.mixed_group_by_slot(4);
            REQUIRE(group != nullptr);
            CHECK(group->components_0based == std::vector<unsigned int>{1, 2});
            saw_sublayer_group = true;
        } else {
            REQUIRE((expected_inner == 1 || expected_inner == 2));
            saw_inner_component_a |= expected_inner == 1;
            saw_inner_component_b |= expected_inner == 2;
        }

        std::vector<size_t> generated_walls(size_t(wall_loops), 0);
        for (const LayerRegion* layer_region : layer->regions()) {
            for (const ExtrusionEntity* entity : layer_region->perimeters.entities) {
                const auto* walls = dynamic_cast<const ExtrusionEntityCollection*>(entity);
                REQUIRE(walls != nullptr);
                REQUIRE_FALSE(walls->entities.empty());
                const auto& region = layer_region->region();
                // A physical base wall must not replace the painted F4 recipe.
                CHECK(region.config().wall_filament.value == 4);
                CHECK(region.extruder(frPerimeter) == 4);
                REQUIRE(walls->inset_idx >= 0);
                REQUIRE(walls->inset_idx < wall_loops);
                const bool inner = walls->inset_idx > 0;
                CHECK(tools.extruder(*walls, region) == (inner ? expected_inner : 0u));
                for (const ExtrusionEntity* wall : walls->entities) {
                    REQUIRE(wall != nullptr);
                    CHECK(wall->inset_idx == walls->inset_idx);
                    CHECK(is_inner_wall_extrusion(*wall) == inner);
                    CHECK(wall->total_volume() > 0.);
                    ++generated_walls[size_t(walls->inset_idx)];
                }
            }
        }
        // Check every requested inset on every layer; no absent inner circle
        // can make the color assertions pass vacuously.
        for (int inset = 0; inset < wall_loops; ++inset) {
            CAPTURE(inset);
            CHECK(generated_walls[size_t(inset)] > 0);
        }
    }
    if (sublayers)
        CHECK(saw_sublayer_group);
    else {
        CHECK(saw_inner_component_a);
        CHECK(saw_inner_component_b);
    }
}

TEST_CASE("PrintObject: missing double wall inner references block slicing", "[PrintObject][MixedFilament][DoubleWallInnerReferences]")
{
    const bool painted = GENERATE(false, true);
    // Direct physical inner, deleted mixed inner, deleted component of a mixed
    // inner, and an imported nested double-wall recipe.
    const int failure = GENERATE(0, 1, 2, 3);
    CAPTURE(painted, failure);

    std::vector<std::string> colors = {"#ff0000", "#00ff00", "#0000ff"};
    MixedFilamentManager manager;
    manager.add_custom_filament(1, 1, 0, colors); // F4 owns the double-wall recipe.
    if (failure == 0) {
        manager.mixed_filaments().front().inner_wall_filaments = {2};
    } else {
        manager.add_custom_filament(2, 3, 50, colors); // F5 is an ordinary inner mix.
        manager.add_custom_filament(1, 3, 50, colors); // F6 must never replace a deleted F5.
        manager.mixed_filaments().front().inner_wall_filaments = {5};
    }

    auto make_config = [&]() {
        DynamicPrintConfig config = wall_filament_test_config(colors);
        config.set_key_value("wall_generator", new ConfigOptionEnum<PerimeterGeneratorType>(PerimeterGeneratorType::Classic));
        config.set_key_value("layer_change_gcode", new ConfigOptionString("G92 E0"));
        config.set_key_value("wall_loops", new ConfigOptionInt(3));
        config.set_key_value("wall_filament", new ConfigOptionInt(1));
        config.set_key_value("sparse_infill_filament", new ConfigOptionInt(1));
        config.set_key_value("solid_infill_filament", new ConfigOptionInt(1));
        config.set_key_value("mixed_filament_definitions", new ConfigOptionString(manager.serialize_custom_entries()));
        return config;
    };

    Model model;
    Print print;
    DynamicPrintConfig config = make_config();
    Test::init_print({TestMesh::cube_20x20x20}, print, model, config);
    ModelObject* object = model.objects.front();
    ModelVolume* volume = object->volumes.front();
    auto assign_owner = [&](unsigned int filament_id) {
        if (painted) {
            TriangleSelector selector(volume->mesh());
            for (size_t facet = 0; facet < volume->mesh().its.indices.size(); ++facet)
                selector.set_facet(static_cast<int>(facet), static_cast<EnforcerBlockerType>(filament_id));
            volume->mmu_segmentation_facets.set(selector);
        } else {
            object->config.set_key_value("wall_filament", new ConfigOptionInt(int(filament_id)));
        }
    };
    assign_owner(4);
    print.apply(model, config);
    const auto valid = print.validate();
    INFO(valid.string);
    REQUIRE(valid.string.empty());

    if (failure == 0 || failure == 2) {
        // Physical deletion shifts every virtual ID while preserving the
        // affected owner's slot; reassign its new ID just as the GUI remap does.
        manager.remove_physical_filament(2, unsigned(colors.size()));
        colors.erase(colors.begin() + 1);
        assign_owner(3);
    } else if (failure == 1) {
        manager.mixed_filaments()[1].deleted = true;
        manager.mixed_filaments()[1].enabled = false;
        manager.remap_inner_wall_filaments({1, 2, 3, 4, 0, 5});
    } else {
        manager.mixed_filaments()[1].inner_wall_filaments = {1};
    }

    // This also exercises persistence: Print reloads the serialized definitions
    // rather than sharing the manager whose dependency was just removed.
    config = make_config();
    // Exercise both the untranslated fallback and the GUI translation callback.
    ScopeGuard restore_translation([previous = I18N::translate_fn] { I18N::set_translate_callback(previous); });
    if (painted)
        I18N::set_translate_callback([](const char* text) { return std::string("translated: ") + text; });
    const std::string expected = I18N::translate(
        "The mixed filament references a filament that no longer exists. Please reselect the original filament. Slicing will be available once the configuration is complete.");
    if (failure == 0 || failure == 1) {
        // The runtime-ID gate rejects unavailable owners before region creation.
        REQUIRE_THROWS_WITH(print.apply(model, config), expected);
        return;
    }
    print.apply(model, config);
    const auto invalid = print.validate();
    INFO(invalid.string);
    CHECK(invalid.string == expected);
}
