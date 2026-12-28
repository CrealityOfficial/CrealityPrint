#include <catch2/catch.hpp>

#include <algorithm>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>

#include "libslic3r/GCode.hpp"
#include "libslic3r/Flow.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/MultiDiameterModel.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/SupportMergePlan.hpp"
#include "libslic3r/support_new/SupportCommon.hpp"
#include "libslic3r/support_new/TreeSupport.hpp"

using namespace Slic3r;

namespace {
struct TreeOutput {
    // Interface extents and actual bead volume, keyed by printed Z.
    std::map<coord_t, BoundingBox> roofs;
    std::map<coord_t, double> roof_volumes;
    std::optional<MultiDiameter::ZSpan> bed_span;
    double bed_bead_height = 0.;
    bool expected_materials = true;
    bool different_base_heights_at_same_z = false;
    size_t base_paths = 0;
    size_t thick_paths = 0;
    double max_base_height = 0.;
};

ModelObject *add_cantilevers(Model &model)
{
    // The two arms end at the same X but their undersides differ by 6 mm.
    ModelObject *part = model.add_object();
    TriangleMesh mesh = make_cube(5., 8., 14.);
    auto add_box = [&](double x, double y, double z, double w, double h) {
        TriangleMesh box = make_cube(w, 8., h);
        box.translate(float(x), float(y), float(z));
        mesh.merge(box);
    };
    add_box(5., 0., 12., 15., 2.);
    add_box(0., 12., 0., 5., 20.);
    add_box(5., 12., 18., 15., 2.);
    part->add_volume(mesh);
    part->add_instance()->set_offset(Vec3d(60., 60., 0.));
    return part;
}

DynamicPrintConfig cantilever_config(bool adaptive)
{
    auto config = DynamicPrintConfig::full_print_config();
    config.set("wall_filament", 1);
    config.set("sparse_infill_filament", 1);
    config.set("solid_infill_filament", 1);
    config.set("enable_support", true);
    config.set_key_value("support_type", new ConfigOptionEnum<SupportType>(stTreeAuto));
    config.set_key_value("support_style", new ConfigOptionEnum<SupportMaterialStyle>(smsTreeSlim));
    config.set("support_interface_top_layers", 3);
    config.set("support_top_z_distance", 0.2);
    config.set("support_threshold_angle", 30);
    config.set("independent_support_layer_height", false);
    config.set("tree_support_branch_diameter", 2.);
    config.set("tree_support_branch_distance", 5.);
    config.set("tree_support_wall_count", 0);
    config.set("printer_model", "Creality K3");
    config.set("printer_variant", "0.4");
    config.set("multi_nozzle_diameter_mode", true);
    config.set("single_extruder_multi_material", false);
    config.set("support_filament_nozzle_mapping", true);
    config.set_key_value("nozzle_diameter", new ConfigOptionFloats{0.2, 0.4});
    config.set_key_value("min_layer_height", new ConfigOptionFloats{0.04, 0.08});
    config.set_key_value("max_layer_height", new ConfigOptionFloats{0.14, 0.32});
    config.set_key_value("filament_colour", new ConfigOptionStrings{"#000000", "#ffffff"});
    config.set_key_value("filament_diameter", new ConfigOptionFloats{1.75, 1.75});
    config.set_key_value("filament_type", new ConfigOptionStrings{"PLA", "PLA"});
    config.set_key_value("filament_map", new ConfigOptionInts{1, 2});
    config.set_key_value("filament_diameter_map", new ConfigOptionStrings{"0.2", "0.4"});
    config.set_key_value("filament_volume_map", new ConfigOptionInts{0, 0});
    for (const char *key : {"printer_extruder_id", "print_extruder_id"})
        config.set_key_value(key, new ConfigOptionInts{1, 2});
    for (const char *key : {"printer_nozzle_types", "print_nozzle_types", "filament_nozzle_types"})
        config.set_key_value(key, new ConfigOptionStrings{"Direct Drive Standard", "Direct Drive Standard"});
    config.set("silent_mode", false);
    for (const auto *keys : {&printer_options_with_variant_1, &printer_options_with_variant_2,
                             &print_options_with_variant, &filament_options_with_variant})
        for (const std::string &key : *keys)
            if (auto *rows = dynamic_cast<ConfigOptionVectorBase *>(config.option(key)))
                rows->resize(2);
    config.set("tree_support_adaptive_layer_height", adaptive);
    config.set("support_filament", 2);
    config.set("support_interface_filament", 1);
    config.set("initial_layer_print_height", 0.2);
    config.set("layer_height", 0.2);
    return config;
}

void set_tree_base_diameter(DynamicPrintConfig& config, double diameter)
{
    config.set_key_value("nozzle_diameter", new ConfigOptionFloats{0.2, diameter});
    config.set_key_value("filament_diameter_map", new ConfigOptionStrings{"0.2", diameter == 0.6 ? "0.6" : "0.8"});
}

TreeOutput generate_cantilevers(bool adaptive, double diameter = 0.4)
{
    using namespace Slic3r::MultiDiameter;
    Model model;
    auto *part = add_cantilevers(model);
    auto config = cantilever_config(adaptive);
    if (diameter != 0.4)
        set_tree_base_diameter(config, diameter);
    Print print;
    print.set_status_silent();
    print.auto_assign_extruders(part);
    print.apply(model, config);
    REQUIRE(print.uses_multi_diameter_execution());
    auto &object = *print.get_object(0);
    auto result = build_model_plan(object, {plan_schema_version, 1, print.id().id});
    if (auto error = std::get_if<PlanError>(&result))
        FAIL(error->message);
    auto support = build_support_merge_plan(object, std::get<ModelWallPlan>(result));
    if (auto error = std::get_if<PlanError>(&support))
        FAIL(error->message);
    const auto &tasks = std::get<SupportMergePlan>(support).tasks;
    TreeOutput output;
    std::map<coord_t, double> first_base_height;
    for (const SupportTask &task : tasks) {
        const auto z = coord_t(scale_(task.span.top_z));
        if (task.role == RegionRole::SupportInterface) {
            output.expected_materials &= task.nozzle.filament_id == 0;
            output.roofs[z].merge(get_extents(task.area));
            output.roof_volumes[z] += task.paths.total_volume();
        } else {
            output.expected_materials &= task.nozzle.filament_id == 1;
            if (task.bed_contact) {
                output.bed_span = task.span;
                output.bed_bead_height = task.actual_height;
            }
            if (task.kind != SupportTaskKind::Base)
                continue;
            const auto *native = object.get_layer_at_printz(task.span.top_z, EPSILON);
            REQUIRE(native != nullptr);
            const size_t count = task.paths.items_count();
            output.base_paths += count;
            if (task.actual_height > native->height + EPSILON)
                output.thick_paths += count;
            const auto [first, inserted] = first_base_height.emplace(z, task.actual_height);
            if (!inserted && std::abs(first->second - task.actual_height) > EPSILON)
                output.different_base_heights_at_same_z = true;
            output.max_base_height = std::max(output.max_base_height, task.actual_height);
        }
    }
    return output;
}
} // namespace

TEST_CASE("K3 forces synchronized support layers only while the tower is active", "[MultiDiameter][PrimeTower]")
{
    const bool independent = GENERATE(false, true);
    const bool same_nozzle = GENERATE(false, true);
    Model model;
    auto *part = add_cantilevers(model);
    auto config = cantilever_config(false);
    config.set("independent_support_layer_height", independent);
    config.set("support_filament", same_nozzle ? 1 : 2);
    Print print;
    print.set_status_silent();
    print.auto_assign_extruders(part);

    for (bool requested_tower : {false, true, false}) {
        CAPTURE(independent, same_nozzle, requested_tower);
        config.set("enable_prime_tower", requested_tower);
        print.apply(model, config);
        const bool tower_active = requested_tower && !same_nozzle;
        const bool independent_active = independent && !tower_active;
        CHECK(print.config().enable_prime_tower.value == tower_active);
        CHECK(print.config().independent_support_layer_height.value == independent_active);
        CHECK(print.full_print_config().opt_bool("enable_prime_tower") == requested_tower);
        CHECK(print.full_print_config().opt_bool("independent_support_layer_height") == independent);

        std::string metadata;
        GCode::append_full_config(print, metadata);
        CHECK(metadata.find("; enable_prime_tower = " + std::to_string(tower_active) + "\n") != std::string::npos);
        CHECK(metadata.find("; independent_support_layer_height = " + std::to_string(independent_active) + "\n") != std::string::npos);
    }
}

TEST_CASE("Support coverage follows occupied regions across task partitions", "[MultiDiameter][SupportCoverage]")
{
    using namespace Slic3r::MultiDiameter;
    Model model;
    auto *part = add_cantilevers(model);
    Print print;
    print.set_status_silent();
    print.auto_assign_extruders(part);
    auto config = cantilever_config(false);
    config.set_key_value("support_type", new ConfigOptionEnum<SupportType>(stNormalAuto));
    config.set_key_value("support_style", new ConfigOptionEnum<SupportMaterialStyle>(smsDefault));
    print.apply(model, config);
    const auto &object = *print.get_object(0);

    auto task = [](ExPolygon island, double low = 0., double high = 0.2) {
        SupportTask support;
        support.span = {low, high, high - low};
        support.area.emplace_back(std::move(island));
        return support;
    };
    auto rectangle = [](coord_t left, coord_t right) {
        return ExPolygon{{left, 0}, {right, 0}, {right, 100}, {left, 100}};
    };
    std::vector<SupportTask> native, final;
    native.push_back(task(rectangle(0, 100)));

    SECTION("Touching XY partitions and consecutive Z spans cover the same volume") {
        final.push_back(task(rectangle(0, 40), 0., 0.1));
        final.push_back(task(rectangle(40, 100), 0., 0.1));
        final.push_back(task(rectangle(0, 100), 0.1, 0.2));
        CHECK_FALSE(validate_support_coverage(object, native, final));
        CHECK_FALSE(validate_support_coverage(object, final, native));
    }
    SECTION("An extra or missing island is rejected only in the affected Z span") {
        final.push_back(task(rectangle(0, 100)));
        final.push_back(task(rectangle(180, 200), 0.1, 0.2));
        for (bool reverse : {false, true}) {
            CAPTURE(reverse);
            const auto error = reverse ? validate_support_coverage(object, final, native) :
                                         validate_support_coverage(object, native, final);
            REQUIRE(error);
            CHECK(error->code == PlanErrorCode::ObjectGeometryConflict);
            REQUIRE(error->print_z);
            CHECK(*error->print_z == Approx(0.2));
        }
    }
    SECTION("The clipped island at the dragon support junction has no source geometry") {
        // Reduced from AngryBabyDragon at Z = 15.2-15.3 mm; coordinates are integer grid units.
        // The union of the repartitioned tasks fills the small central hole. The surviving
        // difference (3,0), (-1,6), (-4,0), (0,-6) is strictly inside the actual opening.
        const Polygon frame{{-300001, -300001}, {300001, -300001}, {300001, 300001}, {-300001, 300001}};
        native.clear();
        native.push_back(task(ExPolygon(frame, Polygon{{-6, 0}, {-1, 11}, {6, 0}, {0, -11}})));
        final.push_back(task(ExPolygon{{10020, -20028}, {1644, -2928}, {-8548, 15161}, {-46837, 69471}}));
        final.push_back(task(ExPolygon{{22374, 45926}, {-8548, 15161}, {-6, 0}}));
        final.push_back(task(ExPolygon{{1665, 3429}, {-1, 11}, {2206, -3977}}));
        final.push_back(task(ExPolygon{{5, 0}, {0, -11}, {1639, -2919}}));
        final.push_back(task(ExPolygon(frame, Polygon{{-1600, 1600}, {1600, 1600}, {1600, -1600}, {-1600, -1600}})));
        CHECK_FALSE(validate_support_coverage(object, native, final));
        CHECK_FALSE(validate_support_coverage(object, final, native));
    }
    SECTION("Individually narrow touching strips form real support") {
        final.push_back(task(rectangle(0, 100)));
        for (coord_t x = 200; x < 220; x += 2)
            final.push_back(task(rectangle(x, x + 2)));
        CHECK(validate_support_coverage(object, native, final));
        CHECK(validate_support_coverage(object, final, native));
    }
}

TEST_CASE("Ordinary support shares thin model layers only with an eligible default body material",
          "[MultiDiameter][SupportMaterial]")
{
    using namespace Slic3r::MultiDiameter;
    // A fine pillar carries one end of the coarse shelf. A second fine pillar
    // prints beside the overhang, including at the height of its contact.
    Model model;
    ModelObject *part = model.add_object();
    auto leg = make_cube(4., 8., 4.);
    auto pillar = make_cube(3., 3., 6.);
    pillar.translate(25.f, 0.f, 0.f);
    leg.merge(pillar);
    part->add_volume(std::move(leg))->config.set("extruder", 1);
    auto shelf = make_cube(16., 8., 1.6);
    shelf.translate(0.f, 0.f, 4.f);
    part->add_volume(std::move(shelf))->config.set("extruder", 2);
    part->add_instance()->set_offset(Vec3d(60., 60., 0.));

    struct Case {
        bool tower;
        int base, interface;
        bool reserve_interface;
        unsigned expected_base, expected_interface;
        const char *fine_material_flag = nullptr;
    };
    const Case settings = GENERATE(
        Case{true,  0, 0, false, 1, 1}, // Default body and interface.
        Case{false, 0, 0, false, 2, 1}, // Native body selection without a tower.
        Case{true,  2, 0, false, 2, 1}, // Explicit body.
        Case{true,  0, 2, false, 1, 2}, // Explicit coarse interface.
        Case{true,  0, 1, true,  2, 1}, // Fine interface is reserved for contact.
        Case{true,  0, 1, false, 2, 1, "filament_soluble"},
        Case{true,  0, 1, false, 2, 1, "filament_is_support"}
    );
    CAPTURE(settings.tower, settings.base, settings.interface, settings.reserve_interface);
    auto config = cantilever_config(false);
    config.set("wall_filament", 0);
    config.set("sparse_infill_filament", 0);
    config.set("solid_infill_filament", 0);
    config.set_key_value("support_type", new ConfigOptionEnum<SupportType>(stNormalAuto));
    config.set_key_value("support_style", new ConfigOptionEnum<SupportMaterialStyle>(smsDefault));
    config.set("initial_layer_print_height", 0.1);
    config.set("enable_prime_tower", settings.tower);
    config.set("support_filament", settings.base);
    config.set("support_interface_filament", settings.interface);
    config.set("support_interface_not_for_body", settings.reserve_interface);
    if (settings.fine_material_flag)
        config.set_key_value(settings.fine_material_flag, new ConfigOptionBools{true, false});
    config.set_key_value("nozzle_diameter", new ConfigOptionFloats{0.2, 0.8});
    config.set_key_value("filament_diameter_map", new ConfigOptionStrings{"0.2", "0.8"});
    config.set_key_value("min_layer_height", new ConfigOptionFloats{0.04, 0.16});
    config.set_key_value("max_layer_height", new ConfigOptionFloats{0.16, 0.56});

    Print print;
    print.set_status_silent();
    print.apply(model, config);
    REQUIRE(print.config().enable_prime_tower.value == settings.tower);
    auto &object = *print.get_object(0);
    auto walls = build_model_plan(object, {plan_schema_version, 1, print.id().id});
    if (auto error = std::get_if<PlanError>(&walls))
        FAIL(error->message);
    auto support = build_support_merge_plan(object, std::get<ModelWallPlan>(walls));
    if (auto error = std::get_if<PlanError>(&support))
        FAIL(error->message);

    std::map<SupportTaskKind, std::set<unsigned>> materials;
    for (const auto &task : std::get<SupportMergePlan>(support).tasks) {
        materials[task.kind].insert(task.nozzle.filament_id + 1);
        if (task.role == RegionRole::SupportBase) {
            const float diameter = settings.expected_base == 1 ? 0.2f : 0.8f;
            // Automatic support width equals the selected nozzle diameter in this profile.
            const Flow expected(diameter, float(task.actual_height), diameter);
            CAPTURE(task.id, task.actual_height);
            CHECK(task.paths.min_mm3_per_mm() == Approx(expected.mm3_per_mm()));
        }
    }
    CHECK(materials[SupportTaskKind::Base] == std::set<unsigned>{settings.expected_base});
    CHECK(materials[SupportTaskKind::Transition] == std::set<unsigned>{settings.expected_base});
    CHECK(materials[SupportTaskKind::Interface] == std::set<unsigned>{settings.expected_interface});
    CHECK(materials[SupportTaskKind::TopContact] == std::set<unsigned>{settings.expected_interface});
}

TEST_CASE("Branch folds stop at forks, tip contacts and gaps in the node chain", "[MultiDiameter][TreeBranch]")
{
    SupportNode tip(Point(0, 0), 0, 10, 2, true, nullptr, 1., 0.1);
    SupportNode upper(Point(0, 0), 3, 9, -1, true, &tip, 0.9, 0.1);
    SupportNode lower(Point(0, 0), 4, 8, -2, true, &upper, 0.8, 0.1);
    SupportNode foot(Point(0, 0), 5, 7, -3, true, &lower, 0.7, 0.1);
    REQUIRE(upper.continues_branch_above(lower));
    CHECK_FALSE(tip.is_foldable_base());
    CHECK_FALSE(foot.is_foldable_base());

    SECTION("A second parent feeds the fork from its own height") { lower.parents.push_back(&tip); }
    SECTION("Close neighbors are about to share a trunk") { upper.merged_neighbours.push_back(&tip); }
    SECTION("A short branch is one cell away from the gap") { upper.distance_to_top = 1; }
    SECTION("A roof or its transition is still required") { upper.support_roof_layers_below = 0; }
    SECTION("A negative cell represents only the top gap") { upper.distance_to_top = -1; }
    SECTION("The branch terminates on the model instead of the bed") { lower.to_buildplate = false; }
    SECTION("These two adjacent geometric nodes belong to different chains") { lower.parent = &tip; }
    SECTION("A pruned cell leaves a vertical discontinuity") { lower.print_z -= 0.1; }
    SECTION("A polygon island supplies hybrid infill") { upper.type = ePolygon; }
    SECTION("The upper cell was discarded") { upper.valid = false; }
    CHECK_FALSE(upper.continues_branch_above(lower));
}

TEST_CASE("Tree trunks can fold below two independent support roofs", "[MultiDiameter][TreeBranch]")
{
    const auto fine = generate_cantilevers(false);
    const auto folded = generate_cantilevers(true);
    CHECK(fine.expected_materials);
    CHECK(folded.expected_materials);
    REQUIRE(fine.base_paths > 0);
    REQUIRE(fine.roofs.size() >= 6);
    for (double underside : {12., 18.}) {
        const auto top = fine.roofs.lower_bound(coord_t(scale_(underside)));
        REQUIRE(top != fine.roofs.begin());
        const double actual_gap = underside - unscale_(std::prev(top)->first);
        CHECK(actual_gap > 0.);
        CHECK(actual_gap < 1.);
    }
    REQUIRE(fine.thick_paths == 0);
    REQUIRE(folded.thick_paths > 0);
    CHECK(folded.different_base_heights_at_same_z);
    CHECK(folded.base_paths < fine.base_paths);
    CHECK(folded.max_base_height <= 0.32 + EPSILON);
    REQUIRE(folded.roofs.size() == fine.roofs.size());
    for (const auto &[z, footprint] : fine.roofs) {
        CAPTURE(z);
        REQUIRE(folded.roofs.count(z) == 1);
        CHECK(folded.roofs.at(z).min == footprint.min);
        CHECK(folded.roofs.at(z).max == footprint.max);
        CHECK(folded.roof_volumes.at(z) == Approx(fine.roof_volumes.at(z)));
    }
}

TEST_CASE("K3 tree bed folds stop at contacts and keep the nozzle-specific first layer",
          "[MultiDiameter][TreeBranch]")
{
    Model model;
    auto *part = add_cantilevers(model);
    Print print;
    print.set_status_silent();
    print.auto_assign_extruders(part);
    auto config = cantilever_config(true);
    set_tree_base_diameter(config, 0.6);
    print.apply(model, config);
    TreeSupportAreas tree;
    for (int i = 1; i <= 4; ++i) {
        auto &layer = tree.layers.emplace_back();
        layer.print_z = i * 0.1;
        layer.height = 0.1;
        layer.base_areas.emplace_back(Polygon::new_scale({{0., 0.}, {8., 0.}, {8., 8.}, {0., 8.}}));
        layer.areas.emplace_back(0, TreeSupportAreaType::Base, 2.);
    }

    size_t expected = 2;
    SECTION("The 0.6 mm base uses three fine layers") {}
    SECTION("An interface starting at 0.2 mm leaves two base layers") {
        tree.layers[2].roof_1st_layer = tree.layers[2].base_areas;
        expected = 1;
    }
    SECTION("A roof gap above a single thin layer stays open") {
        tree.layers[1].roof_gap_areas = tree.layers[1].base_areas;
        expected = 0;
    }
    SECTION("The new bed top must leave the configured gap under the model") {
        auto *object = print.get_object(0);
        auto *overhang = object->add_layer(0, 0.1, 0.5, 0.45);
        overhang->lslices = tree.layers.front().base_areas;
        expected = 1;
    }
    SECTION("A wider branch cannot lose its bearing") {
        tree.layers[1].base_areas.front().translate(scale_(1.), 0);
        expected = 0;
    }

    tree.fold_thin_bed_base(*print.get_object(0), 0.6, 0.2);
    for (size_t i = 0; i < tree.layers.size(); ++i) {
        const auto &layer = tree.layers[i];
        CHECK(layer.carries_bed_base == (expected > 0 && i == expected));
        CHECK(layer.areas.empty() == (i < expected));
        CHECK(layer.base_areas.empty() == (i < expected));
        CHECK(layer.print_z == Approx((i + 1) * 0.1));
    }
}

TEST_CASE("A coarse tree base can start on a 0.1 mm grid with a pinned fine interface",
          "[MultiDiameter][TreeBranch]")
{
    const double diameter = GENERATE(0.6, 0.8);
    const TreeOutput tree = generate_cantilevers(true, diameter);
    REQUIRE(tree.bed_span);
    CHECK(tree.expected_materials);
    CHECK(tree.bed_span->bottom_z == 0.);
    CHECK(tree.bed_bead_height == Approx(tree.bed_span->top_z));
    CHECK(tree.bed_bead_height <= 0.7 * diameter + EPSILON);
    CHECK_FALSE(MultiDiameter::validate_z_span(*tree.bed_span));
}

TEST_CASE("Thin support speed respects the actual nozzle and tighter speed limits",
          "[MultiDiameter][TreeBranch]")
{
    using MultiDiameter::limit_thin_support_speed;
    CHECK(limit_thin_support_speed(150., 150., 0.10, 0.6) == Approx(50.));
    CHECK(limit_thin_support_speed(150., 150., 0.10, 0.8) == Approx(37.5));
    CHECK(limit_thin_support_speed(80., 80., 0.10, 0.2) == 80.);
    CHECK(limit_thin_support_speed(150., 150., 0.12, 0.6) == 150.);
    CHECK(limit_thin_support_speed(20., 150., 0.10, 0.6) == 20.);
    CHECK(limit_thin_support_speed(8., 20., 0.05, 0.8) == 8.);
    CHECK(limit_thin_support_speed(90., 0., 0.10, 0.6) == Approx(30.));
}

TEST_CASE("A mixed-nozzle tree preserves a zero bed span for its float extrusion height",
          "[MultiDiameter][TreeBranch]")
{
    const TreeOutput tree = generate_cantilevers(false);
    REQUIRE(tree.bed_span);
    CHECK(tree.bed_bead_height == double(0.1f));
    CHECK(tree.bed_span->top_z == Approx(0.1));
    CHECK(tree.bed_span->bottom_z == 0.);
    CHECK_FALSE(MultiDiameter::validate_z_span(*tree.bed_span));
}

TEST_CASE("Folding clips only the connected supported part of a tree wall seam anchor",
          "[MultiDiameter][TreeBranch]")
{
    Model model;
    auto *part = add_cantilevers(model);
    Print print;
    print.set_status_silent();
    print.auto_assign_extruders(part);
    print.apply(model, cantilever_config(true));
    REQUIRE(print.objects().size() == 1);
    SupportParameters parameters(*print.get_object(0));
    parameters.tree_branch_diameter_double_wall_area_scaled = std::numeric_limits<double>::max();
    const Polygons section{Polygon::new_scale({{0., 0.}, {8., 0.}, {8., 8.}, {0., 8.}})};
    const Flow flow(0.42f, 0.2f, 0.4f);
    const auto generate = [&](const ExPolygons *bearing) {
        ExtrusionEntityCollection entities;
        tree_supports_generate_paths(entities.entities, section, flow, parameters, bearing, flow.scaled_spacing());
        auto lines = entities.as_polylines();
        REQUIRE(lines.size() == 1);
        return lines.front().points;
    };
    const Points native = generate(nullptr);
    const ExPolygons empty;
    const Points wall = generate(&empty);
    REQUIRE(native.size() > wall.size());
    REQUIRE(std::equal(wall.rbegin(), wall.rend(), native.rbegin()));
    // The anchor is printed first. Material under its free end alone cannot
    // connect it to the wall and must not create a second, disconnected start.
    const auto patch = [](const Point &p) {
        auto square = Polygon::new_scale({{-.08, -.08}, {.08, -.08}, {.08, .08}, {-.08, .08}});
        square.translate(p);
        return ExPolygon(std::move(square));
    };
    ExPolygons bearing{patch(native.front())};
    CHECK(generate(&bearing) == wall);
    bearing.emplace_back(patch(wall.front()));
    const Points clipped = generate(&bearing);
    REQUIRE(clipped.size() > wall.size());
    CHECK(std::equal(wall.rbegin(), wall.rend(), clipped.rbegin()));
    CHECK(bearing.back().contains(clipped.front()));
    CHECK_FALSE(bearing.front().contains(clipped.front()));
}
