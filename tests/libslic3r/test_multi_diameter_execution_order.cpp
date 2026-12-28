#include <catch2/catch.hpp>

#include <algorithm>
#include <array>
#include <limits>
#include <map>
#include <boost/filesystem.hpp>

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/AdhesionPlan.hpp"
#include "libslic3r/AdaptiveLayerMerge.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/Fill/Lightning/Generator.hpp"
#include "libslic3r/GCode.hpp"
#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/GCode/PrintExecutionInput.hpp"
#include "libslic3r/GCode/PrintExecutionTower.hpp"
#include "libslic3r/GCode/ToolOrderUtils.hpp"
#include "libslic3r/GCode/PrintExecutionConflict.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/MultiDiameterModel.hpp"
#include "libslic3r/MultiDiameterFillSurfaceCache.hpp"
#include "libslic3r/SupportMergePlan.hpp"
#include "libslic3r/SlicesToTriangleMesh.hpp"
#include "libslic3r/Slicing.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/SurfaceCollection.hpp"

using namespace Slic3r::MultiDiameter;

namespace {

struct OrderFixture {
    PreparedExecutionInput input;
    std::shared_ptr<AdhesionPlan> adhesion = std::make_shared<AdhesionPlan>();

    OrderFixture() { input.adhesion_plan = adhesion; }

    PlanId add(RegionRole role, size_t object, unsigned filament, double z = 0.1, size_t instance = 0)
    {
        ExecutionEvent event;
        event.id = input.plan.events.size() + 1;
        event.kind = ExecutionEventKind::Extrusion;
        event.print_z = z;
        ExecutionDeposition &dep = event.deposition.emplace();
        dep.role = role;
        dep.nozzle = {filament, 0, 0.2, {0.04, 0.15}};
        dep.span = {z - 0.1, z, 0.1};
        dep.actual_height = 0.1;
        dep.path = {GeometryKind::ExtrusionPath, input.paths.size(), input.plan.stamp};
        ExecutionPathBinding &binding = input.paths.emplace_back();
        if (role == RegionRole::Adhesion) {
            event.layer = ExecutionLayerRef{ExecutionLayerKind::Adhesion, object, adhesion->tasks.size(), instance};
            AdhesionTask &task = adhesion->tasks.emplace_back();
            task.id = event.id;
            task.nozzle = dep.nozzle;
            task.span = dep.span;
            task.source_object_id = object;
            task.instance_index = instance;
            binding.adhesion_source = AdhesionPathRef{task.id, 0};
        } else if (role == RegionRole::Tower) {
            binding.tower_source = TowerPathRef{event.id, 0};
        } else if (role == RegionRole::SupportBase) {
            event.layer = ExecutionLayerRef{ExecutionLayerKind::Support, object, 0, instance};
            binding.support_source = SupportPathRef{event.id, 0};
        } else {
            event.layer = ExecutionLayerRef{ExecutionLayerKind::Model, object, 0, instance};
            dep.region = RegionRef{object, filament};
            binding.model_source = ModelPathRef{
                role == RegionRole::Wall ? ModelPathKind::WallPerimeter : ModelPathKind::Fill, event.id, 0};
        }
        input.plan.events.push_back(event);
        return event.id;
    }

    std::vector<PlanId> ids() const
    {
        std::vector<PlanId> result;
        for (const ExecutionEvent &event : input.plan.events)
            result.push_back(event.id);
        return result;
    }
};

} // namespace

TEST_CASE("K3 pauses follow printable layers, independent of merged spans and auxiliary heights",
          "[MultiDiameter][ExecutionOrder][Pause]")
{
    using namespace Slic3r;
    OrderFixture f;
    f.add(RegionRole::Wall, 1, 0, 9.6);
    f.add(RegionRole::Tower, 0, 0, 9.625);
    f.add(RegionRole::Adhesion, 1, 0, 9.65);
    f.add(RegionRole::Wall, 1, 0, 9.8);
    f.add(RegionRole::SparseInfill, 2, 1, 10.);
    f.input.plan.events.back().deposition->span = {9.6, 10., 0.4};
    f.add(RegionRole::SupportBase, 2, 0, 10.25);
    f.add(RegionRole::Tower, 0, 0, 10.5);

    auto &source = f.input.source_custom_gcodes.gcodes;
    for (double z : {9.8, 9.625, 9.65, 9.79, 10.125, 0.1, 10.26, 10.25 + EPSILON / 2.})
        source.push_back({z, CustomGCode::PausePrint, 1, "", ""});
    std::vector<ResolvedPause> pauses;
    REQUIRE_FALSE(resolve_execution_pauses(f.input, pauses));
    REQUIRE(pauses.size() == 7);
    // Same-layer events are stable, even for unsorted source controls.
    const std::vector<size_t> indices{1, 2, 5, 0, 3, 4, 7};
    const std::vector<double> heights{9.6, 9.6, 9.6, 9.8, 9.8, 10.25, 10.25};
    for (size_t i = 0; i < pauses.size(); ++i) {
        CHECK(pauses[i].source_index == indices[i]);
        CHECK(pauses[i].print_z == heights[i]);
    }
    CHECK(source[1].print_z == 9.625);
    source.front().print_z = std::numeric_limits<double>::quiet_NaN();
    CHECK(resolve_execution_pauses(f.input, pauses));
    source.front() = {9.8, CustomGCode::ToolChange, 1, "", ""};
    CHECK(resolve_execution_pauses(f.input, pauses));
}

TEST_CASE("Startup priming uses the first ordinary material in final deposition order",
          "[MultiDiameter][ExecutionOrder][StartupPrime]")
{
    OrderFixture f;
    Slic3r::PrintConfig config;
    config.filament_diameter.values = {1.75, 1.75, 1.75};
    config.filament_is_support.values = {true, false, false};
    f.input.plan.events.emplace_back(); // Travel before the first extrusion.

    SECTION("An adhesion or tower visit can precede the first model")
    {
        const auto first = GENERATE(RegionRole::Adhesion, RegionRole::Tower);
        f.input.initial_filament = 2;
        f.add(first, 10, 2);
        f.add(RegionRole::Wall, 10, 1);
        CHECK(f.input.startup_prime_filament(config) == 2);
    }
    SECTION("Skip dedicated support material on a shared nozzle, even for a wall")
    {
        f.input.initial_filament = 0;
        f.add(RegionRole::SupportBase, 10, 0);
        f.add(RegionRole::Wall, 10, 0);
        // All fixture materials map to physical nozzle 0. Ordinary filament
        // used for a support path may prime it before the next model visit.
        f.add(RegionRole::SupportBase, 10, 2);
        f.add(RegionRole::Wall, 10, 1);
        CHECK(f.input.startup_prime_filament(config) == 2);
    }
    SECTION("Only dedicated support materials or no extrusion falls back to the initial filament")
    {
        f.input.initial_filament = 1;
        CHECK(f.input.startup_prime_filament(config) == 1);
        config.filament_is_support.values = {true}; // Broadcast to every configured material.
        f.add(RegionRole::SupportBase, 10, 1);
        f.add(RegionRole::Wall, 10, 2);
        CHECK(f.input.startup_prime_filament(config) == 1);
    }
    SECTION("An unavailable material row cannot select an unconfigured tool")
    {
        f.input.initial_filament = 2;
        f.add(RegionRole::Wall, 10, invalid_tool);
        f.add(RegionRole::Wall, 10, 1);
        CHECK(f.input.startup_prime_filament(config) == 1);
        config.filament_is_support.values.clear();
        CHECK(f.input.startup_prime_filament(config) == 2);
    }
}

TEST_CASE("Equal-Z scheduling shares filament between ready instances within each phase",
          "[MultiDiameter][ExecutionOrder]")
{
    OrderFixture f;
    // Two copies of one object, plus a third object. Their wall and fill paths have native dependencies.
    const PlanId a_wall = f.add(RegionRole::Wall, 10, 1);
    const PlanId a_detail = f.add(RegionRole::Wall, 10, 2);
    const PlanId a_fill = f.add(RegionRole::SolidInfill, 10, 0);
    const PlanId b_wall = f.add(RegionRole::Wall, 10, 1, 0.1, 1);
    const PlanId b_fill = f.add(RegionRole::SolidInfill, 10, 0, 0.1, 1);
    f.add(RegionRole::Wall, 20, 1);
    const PlanId a_brim1 = f.add(RegionRole::Adhesion, 10, 0);
    const PlanId a_brim2 = f.add(RegionRole::Adhesion, 10, 1);
    const PlanId b_brim1 = f.add(RegionRole::Adhesion, 10, 0, 0.1, 1);
    const PlanId b_brim2 = f.add(RegionRole::Adhesion, 10, 1, 0.1, 1);

    order_execution_depositions(f.input, {}, {});
    const auto &events = f.input.plan.events;
    REQUIRE(events.size() == 10);
    std::vector<unsigned> materials;
    std::map<PlanId, size_t> position;
    for (size_t i = 0; i < events.size(); ++i) {
        const ExecutionEvent &event = events[i];
        REQUIRE(position.emplace(event.id, i).second);
        REQUIRE(event.deposition);
        materials.push_back(event.deposition->nozzle.filament_id);
        CHECK(event.deposition->path.index == event.id - 1);
        CHECK((event.deposition->role == RegionRole::Adhesion) == (i < 4));
    }
    // Three transitions, including the unchanged filament across the brim/model boundary.
    CHECK((materials == std::vector<unsigned>{0, 0, 1, 1, 1, 1, 1, 2, 0, 0}));
    CHECK(position.at(a_brim1) < position.at(a_brim2));
    CHECK(position.at(b_brim1) < position.at(b_brim2));
    CHECK(position.at(a_wall) < position.at(a_detail));
    CHECK(position.at(a_detail) < position.at(a_fill));
    CHECK(position.at(b_wall) < position.at(b_fill));
}

TEST_CASE("Equal-Z scheduling includes neighboring materials without crossing height or support boundaries",
          "[MultiDiameter][ExecutionOrder]")
{
    OrderFixture f;

    SECTION("The next layer can continue the already loaded material") {
        const PlanId upper_a = f.add(RegionRole::Wall, 10, 0, 0.2);
        const PlanId upper_b = f.add(RegionRole::Wall, 10, 1, 0.2, 1);
        const PlanId lower_b = f.add(RegionRole::Wall, 10, 1, 0.1);
        order_execution_depositions(f.input, {}, {});
        CHECK((f.ids() == std::vector<PlanId>{lower_b, upper_b, upper_a}));
        CHECK(f.input.plan.events.front().print_z == Approx(0.1));
        CHECK(f.input.plan.events.back().deposition->span.top_z == Approx(0.2));
    }
    SECTION("Support keeps native order when reordering only moves a switch to the next phase") {
        // Enter support with B, visit A then B; the following model also uses B.
        // Moving B to the front of support would save one entry switch but add one at its exit.
        const PlanId upper_b = f.add(RegionRole::Wall, 10, 1, 0.2);
        const PlanId lower_b = f.add(RegionRole::Wall, 10, 1, 0.1);
        const PlanId support_a = f.add(RegionRole::SupportBase, 30, 0, 0.2);
        const PlanId support_b = f.add(RegionRole::SupportBase, 40, 1, 0.2);
        order_execution_depositions(f.input, {}, {});
        CHECK((f.ids() == std::vector<PlanId>{lower_b, support_a, support_b, upper_b}));
    }
    SECTION("An available material cannot move its brim ahead of another material's skirt") {
        const PlanId model = f.add(RegionRole::Wall, 10, 0, 0.2);
        const PlanId support = f.add(RegionRole::SupportBase, 20, 1, 0.2);
        const PlanId brim = f.add(RegionRole::Adhesion, 10, 0, 0.2);
        const PlanId skirt = f.add(RegionRole::Adhesion, 30, 1, 0.2);
        f.adhesion->tasks.back().kind = AdhesionTaskKind::Skirt;
        const PlanId lower = f.add(RegionRole::Wall, 10, 0, 0.1);
        order_execution_depositions(f.input, {}, {});
        CHECK((f.ids() == std::vector<PlanId>{lower, skirt, brim, support, model}));
    }
}

TEST_CASE("K3 fixes one per-layer nozzle sequence before tower planning", "[MultiDiameter][ExecutionOrder]")
{
    using namespace Slic3r;
    OrderFixture f;
    PrintConfig cfg;
    cfg.nozzle_diameter.values = {0.2, 0.4};
    cfg.filament_diameter.values = {1.75, 1.75, 1.75, 1.75};
    // Nozzle 1 starts loaded with filament 2. Its cheapest sequence is 2 -> 3 -> 1.
    cfg.flush_volumes_matrix.values.assign(32, 90.);
    cfg.flush_volumes_matrix.values[16 + 2 * 4 + 3] = 2.;
    cfg.flush_volumes_matrix.values[16 + 3 * 4 + 1] = 3.;
    const auto add = [&](size_t obj, unsigned filament, double z) {
        auto id = f.add(RegionRole::Wall, obj, filament, z);
        f.input.plan.events.back().deposition->nozzle.physical_nozzle_id = filament == 0 ? 0 : 1;
        return id;
    };
    const auto initial = add(20, 2, 0.1);
    const auto zero = add(10, 0, 0.2);
    const auto one = add(11, 1, 0.2);
    const auto three = add(13, 3, 0.2);
    const auto two = add(12, 2, 0.2);
    const auto next_two = add(12, 2, 0.3);
    const auto next_zero = add(10, 0, 0.3);
    DynamicPrintConfig profile;
    SECTION("A large group chooses each next filament by directed cost from the resident") {
        constexpr unsigned count = 21;
        std::vector<unsigned> materials, expected;
        std::vector<std::vector<float>> matrix(count, std::vector<float>(count, 100.f));
        unsigned current = 19;
        for (unsigned i = 0; i < count; ++i) {
            materials.push_back(i);
            expected.push_back(current);
            matrix[current][current] = 0.f;
            const unsigned next = (current + 8) % count;
            matrix[current][next] = 1.f;
            current = next;
        }
        CHECK(minimum_flush_nozzle_order(matrix, materials, 19) == expected);
    }
    SECTION("Use the previous nozzle first and its own directed matrix") {
        order_execution_by_nozzle(f.input, cfg, profile, {});
        CHECK((f.ids() == std::vector<PlanId>{initial, two, three, one, zero, next_zero, next_two}));
    }
    SECTION("An authored range is applied before automatic ordering resumes") {
        cfg.other_layers_print_sequence.values = {2, 2, 2, 1, 4, 3};
        cfg.other_layers_print_sequence_nums.value = 1;
        profile.set_key_value("other_layers_sequence_choice", new ConfigOptionEnum<LayerSeq>(flsCutomize));
        order_execution_by_nozzle(f.input, cfg, profile, {});
        CHECK((f.ids() == std::vector<PlanId>{initial, one, zero, three, two, next_two, next_zero}));
    }
    SECTION("Unproven geometry keeps each instance's path dependencies") {
        for (auto &event : f.input.plan.events) event.layer->object_id = 10;
        const auto original = f.ids();
        order_execution_by_nozzle(f.input, cfg, profile, {});
        CHECK(f.ids() == original);
    }
}


TEST_CASE("Automatic nozzle order completes ready walls before returning to sparse fill",
          "[MultiDiameter][ExecutionOrder][19324]")
{
    using namespace Slic3r;
    const bool geometry = GENERATE(false, true);
    OrderFixture f;
    PrintConfig config;
    config.nozzle_diameter.values = {0.4, 0.8};
    config.filament_diameter.values = {1.75, 1.75};
    DynamicPrintConfig profile;
    auto &owner = f.input.objects.emplace_back();
    owner.source_object_id = 10;
    const auto add = [&](unsigned material, size_t instance, double z) {
        const auto id = f.add(material ? RegionRole::SparseInfill : RegionRole::Wall, 10, material, z, instance);
        auto &dep = *f.input.plan.events.back().deposition;
        dep.nozzle.physical_nozzle_id = material;
        dep.region = RegionRef{10, 0};
        if (geometry) {
            auto path = std::make_shared<ExtrusionPath>(erExternalPerimeter, 0.04, 0.4f, 0.1f);
            path->polyline.points = {Point::new_scale(1., 1.), Point::new_scale(4., 1.)};
            f.input.paths.back().entity = path;
        }
        return id;
    };
    const auto initial = add(1, 0, 0.2);
    std::vector<PlanId> grouped{initial}, fills;
    for (size_t i = 0; i < 4; ++i) {
        owner.instances.push_back({101 + i, Point::new_scale(10. * i, 0.)});
        grouped.push_back(add(0, i, 0.4));
        fills.push_back(add(1, i, 0.4));
    }
    grouped.insert(grouped.end(), fills.begin(), fills.end());
    const auto alternating = f.ids();
    SECTION("Ready work stays together even when the previous layer ended on the fill nozzle") {
        order_execution_by_nozzle(f.input, config, profile, {});
        CHECK(f.ids() == grouped);
    }
    SECTION("An explicit fill-first priority still runs as soon as each dependent fill becomes ready") {
        profile.set_key_value("other_layers_sequence_choice", new ConfigOptionEnum<LayerSeq>(flsCutomize));
        config.other_layers_print_sequence_nums.value = 1;
        config.other_layers_print_sequence.values = {2, 2, 2, 1};
        order_execution_by_nozzle(f.input, config, profile, {});
        CHECK(f.ids() == alternating);
    }
}

TEST_CASE("Automatic tower order joins independent model runs without crossing a predecessor",
          "[MultiDiameter][ExecutionOrder][TowerSourceOrder]")
{
    using namespace Slic3r;
    OrderFixture f;
    PrintConfig config;
    config.enable_prime_tower.value = true;
    config.nozzle_diameter.values = {0.2, 0.4, 0.6};
    config.filament_diameter.values = {1.75, 1.75, 1.75};
    DynamicPrintConfig profile;
    auto &owner = f.input.objects.emplace_back();
    owner.source_object_id = 10;
    owner.instances = {{101, Point::new_scale(0., 0.)}};
    const auto add = [&](unsigned filament, double y, double z = 42.) {
        const auto id = f.add(RegionRole::Wall, 10, filament, z);
        f.input.plan.events.back().deposition->nozzle.physical_nozzle_id = filament;
        auto path = std::make_shared<ExtrusionPath>(erExternalPerimeter, 0.04, 0.4f, 0.1f);
        path->polyline.points = {Point::new_scale(1., y), Point::new_scale(6., y)};
        f.input.paths.back().entity = path;
        return id;
    };
    const auto prior = add(2, 1., 41.9);
    const auto a = add(0, 1.);
    const auto b = add(1, 4.);
    const auto last_a = add(0, 4.39);
    const auto native = f.ids();
    TowerSourceOrder changes;
    auto &events = f.input.plan.events;
    SECTION("Delay the first A when only the second A touches B") {
        order_execution_by_nozzle(f.input, config, profile, {}, &changes);
        CHECK(changes.model_joined == 1);
        CHECK(changes.saved_changes == 1);
        CHECK((f.ids() == std::vector<PlanId>{prior, b, a, last_a}));
    }
    SECTION("Advance a free last A when B follows a touching first A") {
        events[0].deposition->nozzle = events[2].deposition->nozzle;
        std::swap(f.input.paths[1].entity, f.input.paths[3].entity);
        const auto c = add(2, 8.);
        order_execution_by_nozzle(f.input, config, profile, {}, &changes);
        CHECK(changes.model_joined == 1);
        CHECK(changes.saved_changes == 1);
        CHECK((f.ids() == std::vector<PlanId>{prior, a, last_a, b, c}));
    }
    SECTION("Two independent region pairs can surround a single visit") {
        // A1 precedes B and C precedes A2. Neither A can pass both tools.
        events.front().deposition->nozzle = events[1].deposition->nozzle;
        const auto c = add(2, 8.);
        std::swap(events[3], events[4]);
        f.input.paths[2].entity = f.input.paths[1].entity;
        f.input.paths[4].entity = f.input.paths[3].entity;
        SECTION("C A1 A2 B keeps both predecessors and the internal A order") {
            order_execution_by_nozzle(f.input, config, profile, {}, &changes);
            CHECK(changes.model_joined == 1);
            CHECK(changes.saved_changes == 0);
            CHECK((f.ids() == std::vector<PlanId>{prior, c, a, last_a, b}));
        }
        SECTION("B and C cannot trade places on a shared nozzle") {
            events[3].deposition->nozzle.physical_nozzle_id = 1;
            const auto before = f.ids();
            order_execution_by_nozzle(f.input, config, profile, {}, &changes);
            CHECK_FALSE(changes.changed());
            CHECK(f.ids() == before);
        }
    }
    SECTION("A tie with the previous layer still avoids a second visit on this layer") {
        events[0].deposition->nozzle = events[1].deposition->nozzle;
        order_execution_by_nozzle(f.input, config, profile, {}, &changes);
        CHECK(changes.model_joined == 1);
        CHECK(changes.saved_changes == 0);
        CHECK((f.ids() == std::vector<PlanId>{prior, b, a, last_a}));
    }
    SECTION("Recheck remaining runs after each join") {
        config.nozzle_diameter.values.push_back(0.8);
        config.filament_diameter.values.push_back(1.75);
        events[0].deposition->nozzle.filament_id = 3;
        events[0].deposition->nozzle.physical_nozzle_id = 3;
        const auto c = add(2, 8.);
        const auto third_a = add(0, 8.39);
        order_execution_by_nozzle(f.input, config, profile, {}, &changes);
        CHECK(changes.model_joined == 2);
        CHECK(changes.saved_changes == 2);
        CHECK((f.ids() == std::vector<PlanId>{prior, b, c, a, last_a, third_a}));
    }
    SECTION("Keep protected boundaries") {
        SECTION("Both sides touch B") { f.input.paths[1].entity = f.input.paths[3].entity; }
        SECTION("B shares the same nozzle") { events[2].deposition->nozzle.physical_nozzle_id = 0; }
        SECTION("Bed contact") { events[1].deposition->bed_contact = true; }
        SECTION("Pause") { events[2].pause_index = 0; }
        SECTION("Frozen transaction") { events[2].transaction_id = 1; }
        SECTION("Tower disabled") { config.enable_prime_tower.value = false; }
        SECTION("Authored order") {
            profile.set_key_value("other_layers_sequence_choice", new ConfigOptionEnum<LayerSeq>(flsCutomize));
            config.other_layers_print_sequence_nums.value = 1;
            config.other_layers_print_sequence.values = {2, 2, 1, 2, 3};
        }
        SECTION("Gray safe") {
            profile.set_key_value("other_layers_sequence_choice", new ConfigOptionEnum<LayerSeq>(flsGraySafe));
        }
        order_execution_by_nozzle(f.input, config, profile, {}, &changes);
        CHECK_FALSE(changes.changed());
        CHECK(f.ids() == native);
    }
    SECTION("Retry retains the nozzle-only order") {
        order_execution_by_nozzle(f.input, config, profile, {});
        CHECK(f.ids() == native);
    }
}

TEST_CASE("Automatic tower order joins support and model on one material visit",
          "[MultiDiameter][ExecutionOrder][SupportModelOrder]")
{
    using namespace Slic3r;
    OrderFixture f;
    DynamicPrintConfig profile;
    auto &owner = f.input.objects.emplace_back();
    owner.source_object_id = 10;
    owner.instances = {{101, Point::new_scale(0., 0.)}};
    auto plan = std::make_shared<SupportMergePlan>();
    owner.support_plan = plan;
    plan->tasks.emplace_back().id = 1;
    const auto path = [&](RegionRole role, unsigned filament, double y, double z = 42.) {
        const auto id = f.add(role, 10, filament, z);
        const bool support = role == RegionRole::SupportBase;
        auto &d = *f.input.plan.events.back().deposition;
        d.nozzle.physical_nozzle_id = filament;
        auto entity = std::make_shared<ExtrusionPath>(support ? erSupportMaterial : erExternalPerimeter, 0.04, 0.4f, 0.1f);
        entity->polyline.points = {Point::new_scale(1., y), Point::new_scale(6., y)};
        f.input.paths.back().entity = entity;
        if (support) f.input.paths.back().support_source = SupportPathRef{1, 0};
        return id;
    };
    const auto add_model = [&](unsigned filament, double y, double z = 42.) { return path(RegionRole::Wall, filament, y, z); };
    const auto group = [&] {
        TowerSourceOrder result;
        group_support_with_model(f.input, profile, result, {});
        return result;
    };
    const auto prior = add_model(1, 1., 41.9);
    const auto support = path(RegionRole::SupportBase, 3, 1.);
    const auto red = add_model(0, 4.);
    SECTION("Prefer the support material first when the model is independent and both orders save one switch") {
        const auto white = add_model(3, 8.);
        const auto fill = path(RegionRole::SolidInfill, 3, 8.2);
        const auto black = add_model(1, 12.);
        const auto result = group();
        CHECK(result.model_advanced == 1);
        CHECK(result.saved_changes == 1);
        CHECK((f.ids() == std::vector<PlanId>{prior, support, white, fill, red, black}));
        CHECK_FALSE(group().changed());
    }
    SECTION("With equal switch counts, keep an independent sequence of model tools together") {
        const auto black = add_model(1, 6.);
        const auto white = add_model(3, 8.);
        const auto blue = add_model(2, 12.);
        SECTION("Deferring one support avoids advancing a model across two other materials") {
            const auto result = group();
            CHECK(result.support_deferred == 1);
            CHECK(result.saved_changes == 1);
            CHECK((f.ids() == std::vector<PlanId>{prior, red, black, support, white, blue}));
            CHECK(valid_deferred_support(f.input, 3, {}));
        }
        SECTION("An actual support dependency takes priority over the tie breaker") {
            auto base = std::make_shared<ExtrusionPath>(erSupportMaterial, 0.04, 0.4f, 0.1f);
            base->polyline.points = {Point::new_scale(1., 3.), Point::new_scale(1., 5.)};
            f.input.paths[1].entity = base;
            const auto result = group();
            CHECK(result.model_advanced == 1);
            CHECK(result.saved_changes == 1);
            CHECK((f.ids() == std::vector<PlanId>{prior, support, white, red, black, blue}));
        }
    }
    SECTION("Touching red and white walls keep their order while independent support moves") {
        const auto white = add_model(3, 4.39);
        const auto black = add_model(1, 10.);
        const auto blue = add_model(2, 14.);
        const auto result = group();
        CHECK(result.support_deferred == 1);
        CHECK(result.saved_changes == 1);
        CHECK((f.ids() == std::vector<PlanId>{prior, red, support, white, black, blue}));
        CHECK(valid_deferred_support(f.input, 2, {}));
        CHECK_FALSE(valid_deferred_support(f.input, 1, {}));
        CHECK_FALSE(valid_deferred_support(f.input, f.input.plan.events.size(), {}));
        f.input.paths[1].entity = f.input.paths[2].entity;
        CHECK_FALSE(valid_deferred_support(f.input, 2, {}));
    }
    SECTION("Preserve the previous exit and next entry when deferral saves two switches") {
        f.input.plan.events.front().deposition->nozzle = f.input.plan.events.back().deposition->nozzle;
        const auto white = add_model(3, 8.);
        const auto next = add_model(3, 7., 42.1);
        const auto result = group();
        CHECK(result.support_deferred == 1);
        CHECK(result.saved_changes == 2);
        CHECK((f.ids() == std::vector<PlanId>{prior, red, support, white, next}));
    }
    const auto make_interface = [&] {
        auto &interface_event = f.input.plan.events[2];
        interface_event.layer->kind = ExecutionLayerKind::Support;
        interface_event.deposition->role = RegionRole::SupportInterface;
        interface_event.deposition->region.reset();
        auto &binding = f.input.paths[2];
        binding.model_source.reset();
        binding.support_source = SupportPathRef{2, 0};
        auto interface_path = std::make_shared<ExtrusionPath>(erSupportMaterialInterface, 0.04, 0.4f, 0.1f);
        interface_path->polyline.points = {Point::new_scale(1., 4.), Point::new_scale(6., 4.)};
        binding.entity = interface_path;
        plan->tasks.emplace_back().id = 2;
        plan->tasks.back().kind = SupportTaskKind::Interface;
        plan->tasks.back().role = RegionRole::SupportInterface;
        return interface_path;
    };
    SECTION("A support and its model can meet between two intact materials") {
        // A support touches C model, and B support touches A model.
        // The two supports are disjoint, as are the two model runs.
        make_interface();
        const auto black = add_model(1, 1.2);
        const auto white = add_model(3, 4.2);
        const auto result = group();
        CHECK(result.saved_changes == 1);
        CHECK((f.ids() == std::vector<PlanId>{prior, red, support, white, black}));
    }
    SECTION("Preserve both native orders when neither end of a return can cross the middle") {
        // A support touches B support, and C model touches A model. A can
        // still finish in one visit if the two phases may interleave.
        auto other = make_interface();
        other->polyline.points.front() = Point::new_scale(1., 1.);
        const auto black = add_model(1, 8.);
        const auto white = add_model(3, 8.2);
        const auto fill = path(RegionRole::SolidInfill, 3, 8.4);
        SECTION("Joining the two A runs preserves both dependency edges") {
            const auto result = group();
            CHECK(result.saved_changes == 2);
            CHECK((f.ids() == std::vector<PlanId>{prior, black, support, white, fill, red}));
            CHECK(valid_deferred_support(f.input, 2, {}));
            CHECK(valid_deferred_support(f.input, 5, {}));
            CHECK_FALSE(group().changed());
        }
        SECTION("Keep all crossing and boundary constraints") {
            auto &events = f.input.plan.events;
            SECTION("The last support touches an earlier model") {
                other->polyline.points.back() = Point::new_scale(6., 8.);
            }
            SECTION("The first support carries a folded floor") {
                plan->tasks.front().sources.push_back({3, SupportTaskKind::BottomContact, invalid_index});
            }
            SECTION("The deferred interface shares the incoming model nozzle") {
                events[2].deposition->nozzle.physical_nozzle_id = 1;
            }
            SECTION("The entry and exit would both cost a switch") {
                events.front().deposition->nozzle = events[1].deposition->nozzle;
                add_model(3, 14., 42.1);
            }
            const auto native = f.ids();
            CHECK_FALSE(group().changed());
            CHECK(f.ids() == native);
        }
    }
    SECTION("An interface can cross an independent model unless it carries a folded floor") {
        make_interface();
        const auto white = add_model(3, 8.);
        const auto paired = add_model(0, 8.2);
        SECTION("Preserve support order and join both materials") {
            CHECK(group().support_deferred == 1);
            CHECK((f.ids() == std::vector<PlanId>{prior, support, white, red, paired}));
            CHECK(valid_deferred_support(f.input, 3, {}));
        }
        SECTION("Prefer two uninterrupted pairs when both choices save two changes") {
            const auto next = add_model(3, 12., 42.1);
            const auto result = group();
            CHECK(result.support_deferred == 1);
            CHECK(result.saved_changes == 2);
            CHECK((f.ids() == std::vector<PlanId>{prior, support, white, red, paired, next}));
        }
        SECTION("A contact may stay with its own model past a disjoint instance") {
            owner.instances.push_back({102, Point::new_scale(16., 0.)});
            auto &events = f.input.plan.events;
            events[2].layer->instance_index = events[4].layer->instance_index = 1;
            plan->tasks.back().sources.push_back({2, SupportTaskKind::BottomContact, 0});
            CHECK(group().support_deferred == 1);
            CHECK((f.ids() == std::vector<PlanId>{prior, support, white, red, paired}));
            REQUIRE(valid_deferred_support(f.input, 3, {}));
            SECTION("Retain contact precedence within the same instance") {
                events[2].layer->instance_index = 1;
            }
            SECTION("Apply the instance offset before proving separation") {
                owner.instances.back().shift = Point::new_scale(0., 4.);
            }
            CHECK_FALSE(valid_deferred_support(f.input, 3, {}));
        }
        SECTION("No movement of folded contacts") {
            plan->tasks.back().sources.push_back({2, SupportTaskKind::BottomContact, 0});
            CHECK_FALSE(group().changed());
        }
    }
    SECTION("An already paired second tool can follow an independent first support and model") {
        auto interface_path = make_interface();
        const auto red_model = add_model(0, 8.);
        const auto white = add_model(3, 12.);
        SECTION("Preserve both support roles and finish each material in one visit") {
            const auto result = group();
            CHECK(result.model_advanced == 1);
            CHECK(result.saved_changes == 1);
            CHECK((f.ids() == std::vector<PlanId>{prior, support, white, red, red_model}));
            CHECK(valid_deferred_support(f.input, 3, {}));
        }
        SECTION("Only the independent base moves when the model cannot advance") {
            std::vector<PlanId> expected{prior, red, red_model, support, white};
            SECTION("Touching interface") { f.input.paths.back().entity = f.input.paths[2].entity; }
            SECTION("Touching model") { f.input.paths.back().entity = f.input.paths[3].entity; }
            SECTION("Contact inside interface") { plan->tasks.back().contact_layer = 0; }
            SECTION("Keep the model with the next layer") { expected.push_back(add_model(3, 12., 42.1)); }
            const auto result = group();
            CHECK(result.model_advanced == 0);
            CHECK(result.support_deferred == 1);
            CHECK(result.saved_changes == 1);
            CHECK(f.ids() == expected);
            CHECK(valid_deferred_support(f.input, 3, {}));
        }
        SECTION("A switch at the boundary can avoid a return on this layer without adding changes") {
            f.input.paths.back().entity = f.input.paths[3].entity;
            f.input.plan.events[0].deposition->nozzle = f.input.plan.events[1].deposition->nozzle;
            const auto result = group();
            CHECK(result.changed());
            CHECK(result.saved_changes == 0);
            CHECK((f.ids() == std::vector<PlanId>{prior, red, red_model, support, white}));
            CHECK(valid_deferred_support(f.input, 3, {}));
        }
        SECTION("Retain both pairs' precedence when neither side can move") {
            f.input.paths.back().entity = f.input.paths[3].entity;
            SECTION("Touching support") { interface_path->polyline.points.front() = Point::new_scale(1., 1.); }
            SECTION("Folded contact") { plan->tasks.front().sources.push_back({1, SupportTaskKind::BottomContact, 0}); }
            SECTION("Shared nozzle") { f.input.plan.events[2].deposition->nozzle.physical_nozzle_id = 3; }
            const auto native = f.ids();
            CHECK_FALSE(group().changed());
            CHECK(f.ids() == native);
        }
    }
    SECTION("A free base can follow an intact support pair and a second model touching its own model") {
        make_interface();
        const auto paired = add_model(0, 6.);
        const auto blue = add_model(2, 8.);
        const auto white = add_model(3, 8.2);
        const auto result = group();
        CHECK(result.support_deferred == 1);
        CHECK(result.saved_changes == 1);
        CHECK((f.ids() == std::vector<PlanId>{prior, red, paired, blue, support, white}));
        CHECK(valid_deferred_support(f.input, 4, {}));
    }
    SECTION("Deferring one support can expose another independent pair") {
        make_interface();
        const auto blue = add_model(2, 12.);
        const auto white = add_model(3, 8.);
        const auto fill = path(RegionRole::SolidInfill, 3, 8.1);
        const auto paired = add_model(0, 8.2);
        SECTION("Group both tools while preserving each model run") {
            const auto result = group();
            CHECK(result.support_deferred == 1);
            CHECK(result.model_advanced == 1);
            CHECK(result.saved_changes == 2);
            CHECK((f.ids() == std::vector<PlanId>{prior, support, white, fill, blue, red, paired}));
            CHECK(valid_deferred_support(f.input, 5, {}));
        }
        SECTION("Preserve dependencies in the newly exposed model run") {
            auto &events = f.input.plan.events;
            SECTION("Touching walls") { f.input.paths[3].entity = f.input.paths[4].entity; }
            SECTION("Same region") { events[3].deposition->region = events[4].deposition->region; }
            const auto result = group();
            CHECK(result.support_deferred == 2);
            CHECK(result.model_advanced == 0);
            CHECK(result.saved_changes == 2);
            CHECK((f.ids() == std::vector<PlanId>{prior, blue, support, white, fill, red, paired}));
            CHECK(valid_deferred_support(f.input, 2, {}));
            CHECK(valid_deferred_support(f.input, 5, {}));
        }
        SECTION("A shared physical nozzle prevents the first support from following the other tool") {
            f.input.plan.events[3].deposition->nozzle.physical_nozzle_id = 3;
            const auto result = group();
            CHECK(result.support_deferred == 1);
            CHECK(result.model_advanced == 0);
            CHECK(result.saved_changes == 1);
            CHECK((f.ids() == std::vector<PlanId>{prior, support, blue, white, fill, red, paired}));
            CHECK(valid_deferred_support(f.input, 5, {}));
        }
    }
    SECTION("Only an independent ordinary base may cross an intervening support interface") {
        auto interface_path = make_interface();
        const auto transition = path(RegionRole::SupportBase, 3, 4.3);
        plan->tasks.emplace_back().id = 3;
        plan->tasks.back().kind = SupportTaskKind::Transition;
        f.input.paths.back().support_source = SupportPathRef{3, 0};
        auto transition_path = std::make_shared<ExtrusionPath>(erSupportTransition, 0.04, 0.4f, 0.1f);
        transition_path->polyline.points = {Point::new_scale(1., 4.3), Point::new_scale(6., 4.3)};
        f.input.paths.back().entity = transition_path;
        const auto black = add_model(0, 8.);
        SECTION("The interface still precedes its transition") {
            f.input.plan.events.back().deposition->nozzle = f.input.plan.events.front().deposition->nozzle;
            CHECK(group().support_deferred == 1);
            CHECK((f.ids() == std::vector<PlanId>{prior, red, support, transition, black}));
        }
        SECTION("An interface touching the base retains both neighbors") {
            f.input.plan.events.back().deposition->nozzle = f.input.plan.events.front().deposition->nozzle;
            interface_path->polyline.points.front() = Point::new_scale(1., 1.);
            CHECK_FALSE(group().changed());
        }
        SECTION("Joining the preceding interface with its model can leave support last") {
            CHECK(group().support_deferred == 2);
            CHECK((f.ids() == std::vector<PlanId>{prior, red, black, support, transition}));
            CHECK(valid_deferred_support(f.input, 3, {}));
            f.input.plan.events[1].deposition->nozzle = f.input.plan.events.front().deposition->nozzle;
            CHECK_FALSE(valid_deferred_support(f.input, 3, {}));
        }
        SECTION("The trailing support run may pass an independent model without crossing the interface") {
            const auto white = add_model(3, 8.2);
            const auto result = group();
            CHECK(result.support_deferred == 2);
            CHECK(result.saved_changes == 3);
            CHECK((f.ids() == std::vector<PlanId>{prior, red, black, support, transition, white}));
            CHECK(valid_deferred_support(f.input, 3, {}));
            transition_path->polyline.points.front() = Point::new_scale(2., 8.);
            CHECK_FALSE(valid_deferred_support(f.input, 3, {}));
        }
        SECTION("A touching base stays first; the transition remains after its interface") {
            interface_path->polyline.points.front() = Point::new_scale(1., 1.);
            const auto white = add_model(3, 8.2);
            CHECK(group().support_deferred == 1);
            CHECK((f.ids() == std::vector<PlanId>{prior, support, red, black, transition, white}));
            CHECK(valid_deferred_support(f.input, 4, {}));
        }
    }
    SECTION("A support contact cannot cross the red model") {
        add_model(3, 4.39);
        auto touching = std::make_shared<ExtrusionPath>(erSupportMaterial, 0.04, 0.4f, 0.1f);
        touching->polyline.points = {Point::new_scale(3., 1.), Point::new_scale(3., 7.)};
        f.input.paths[1].entity = touching;
        const auto native = f.ids();
        CHECK_FALSE(group().changed());
        CHECK(f.ids() == native);
    }
    SECTION("Check actual instance positions before moving a support across another model") {
        add_model(3, 4.39);
        owner.instances.push_back({102, Point::new_scale(0., 3.)});
        f.input.plan.events[1].layer->instance_index = 1;
        CHECK_FALSE(group().changed());
    }
    SECTION("A support-only first layer keeps the first ordinary prime material on the next layer") {
        profile.set_key_value("filament_is_support", new ConfigOptionBools{false, true, false, false});
        add_model(3, 4.39);
        const auto native = f.ids();
        CHECK_FALSE(group().changed());
        CHECK(f.ids() == native);
    }
    SECTION("A base with a folded contact is not an ordinary support block") {
        add_model(3, 4.39);
        plan->tasks.front().sources.push_back({1, SupportTaskKind::BottomContact, 0});
        CHECK_FALSE(group().changed());
    }
    SECTION("A shared nozzle cannot exchange its loaded material to join the visit") {
        add_model(3, 8.);
        f.input.plan.events[2].deposition->nozzle.physical_nozzle_id = 3;
        CHECK_FALSE(group().changed());
    }
    SECTION("An explicit layer priority is never overridden") {
        add_model(3, 8.);
        profile.set_key_value("other_layers_sequence_choice", new ConfigOptionEnum<LayerSeq>(flsCutomize));
        CHECK_FALSE(group().changed());
    }
    SECTION("Gray-safe ordering takes priority over a shorter visit") {
        add_model(3, 8.);
        profile.set_key_value("other_layers_sequence_choice", new ConfigOptionEnum<LayerSeq>(flsGraySafe));
        CHECK_FALSE(group().changed());
    }
    SECTION("Unknown geometry, first layer and a pause are hard boundaries") {
        add_model(3, 8.);
        SECTION("Missing model path") { f.input.paths[2].entity.reset(); }
        SECTION("First layer") { f.input.plan.events.erase(f.input.plan.events.begin()); }
        SECTION("Authored pause") {
            ExecutionEvent pause;
            pause.kind = ExecutionEventKind::Pause;
            pause.print_z = 42.;
            pause.pause_index = 0;
            f.input.plan.events.insert(f.input.plan.events.begin() + 2, pause);
        }
        CHECK_FALSE(group().changed());
    }
}

TEST_CASE("Automatic material visits follow the model without reversing touching walls",
          "[MultiDiameter][ExecutionOrder][SupportModelOrder][MaterialLayerOrder]")
{
    using namespace Slic3r;
    OrderFixture f;
    auto &owner = f.input.objects.emplace_back();
    owner.source_object_id = 10;
    owner.instances = {{101, Point::new_scale(0., 0.)}};
    auto plan = std::make_shared<SupportMergePlan>();
    owner.support_plan = plan;
    DynamicPrintConfig profile;
    const auto add = [&](unsigned tool, double y, ExtrusionRole role = erExternalPerimeter, double z = 6.) {
        const bool wall = role == erExternalPerimeter, interface = role == erSupportMaterialInterface;
        const auto id = f.add(wall ? RegionRole::Wall : RegionRole::SupportBase, 10, tool, z);
        auto &d = *f.input.plan.events.back().deposition;
        auto &path = f.input.paths.back();
        d.nozzle.physical_nozzle_id = tool;
        auto line = std::make_shared<ExtrusionPath>(role, 0.04, 0.4f, 0.1f);
        line->polyline.points = {Point::new_scale(1., y), Point::new_scale(6., y)};
        path.entity = line;
        if (!wall) {
            if (interface) d.role = RegionRole::SupportInterface;
            auto &task = plan->tasks.emplace_back();
            task.id = plan->tasks.size();
            task.kind = interface ? SupportTaskKind::Interface :
                role == erSupportTransition ? SupportTaskKind::Transition : SupportTaskKind::Base;
            task.role = d.role;
            task.span = d.span;
            task.nozzle = d.nozzle;
            // Separate owned polygons; the printed lines can still touch at their edges.
            task.area.emplace_back(Polygon{Point::new_scale(0., y - .15), Point::new_scale(7., y - .15),
                                          Point::new_scale(7., y + .15), Point::new_scale(0., y + .15)});
            task.sources.push_back({task.id, task.kind, invalid_index});
            path.support_source = SupportPathRef{task.id, 0};
        }
        return id;
    };
    const auto group = [&] {
        TowerSourceOrder result;
        group_support_with_model(f.input, profile, result, {});
        return result;
    };
    const auto prev = add(1, 1., erExternalPerimeter, 5.9);
    SECTION("A body and its transition may follow the other tool's interface and model") {
        const auto edge = add(5, 2., erSupportTransition);
        const auto base = add(5, 4., erSupportMaterial);
        const auto face = add(1, 2.3, erSupportMaterialInterface);
        auto &interface_task = plan->tasks.back();
        interface_task.kind = SupportTaskKind::BottomContact;
        interface_task.sources.push_back({4, SupportTaskKind::BottomContact, 1});
        const auto wall = add(1, 7.);
        const auto neighbor = add(5, 7.3);
        const auto native = f.ids();
        SECTION("Keep the folded contact first and the body paths in their original order") {
            auto result = group();
            CHECK(result.saved_changes == 2);
            CHECK((f.ids() == std::vector<PlanId>{prev, face, wall, edge, base, neighbor}));
            CHECK(valid_deferred_support(f.input, 3, {}));
            CHECK_FALSE(group().changed());
        }
        SECTION("Do not infer partition ownership from material or color alone") {
            SECTION("Tree branch envelopes") { plan->native_tree_paths = true; }
            SECTION("Missing area") { plan->tasks.front().area.clear(); }
            SECTION("Different slab") { plan->tasks.front().span.bottom_z -= .05; }
            SECTION("Contact on the moving tool") { plan->tasks[1].sources.push_back({5, SupportTaskKind::TopContact, 0}); }
            SECTION("A crossed model touches the moving support") { f.input.paths[2].entity = f.input.paths[4].entity; }
            SECTION("The centerlines cross") {
                auto crossed = std::make_shared<ExtrusionPath>(erSupportTransition, .04, .4f, .1f);
                crossed->polyline.points = {Point::new_scale(2., 2.), Point::new_scale(2., 3.)};
                f.input.paths[1].entity = crossed;
            }
            SECTION("A shared physical nozzle") {
                f.input.plan.events[3].deposition->nozzle.physical_nozzle_id = 5;
                f.input.plan.events[4].deposition->nozzle.physical_nozzle_id = 5;
            }
            SECTION("Explicit order") {
                profile.set_key_value("other_layers_sequence_choice", new ConfigOptionEnum<LayerSeq>(flsCutomize));
            }
            CHECK_FALSE(group().changed());
            CHECK(f.ids() == native);
        }
    }
    SECTION("Tree branch spacing comes from both actual extrusion profiles") {
        plan->native_tree_paths = true;
        const auto body = add(3, 2., erSupportMaterial);
        const auto face = add(1, 2.39, erSupportMaterialInterface);
        const auto wall = add(1, 7.);
        const auto other = add(3, 7.3);
        SECTION("Adjacent beads at their native spacing can be grouped") {
            CHECK(group().changed());
            CHECK((f.ids() == std::vector<PlanId>{prev, face, wall, body, other}));
            CHECK(valid_deferred_support(f.input, 3, {}));
        }
        SECTION("Overlapping centerline envelopes retain the original order") {
            auto close = std::make_shared<ExtrusionPath>(erSupportMaterialInterface, .04, .4f, .1f);
            close->polyline.points = {Point::new_scale(1., 2.37), Point::new_scale(6., 2.37)};
            f.input.paths[2].entity = close;
            CHECK_FALSE(group().changed());
        }
        SECTION("An unverified line height retains the full bead width") {
            f.input.plan.events[2].deposition->actual_height = .08;
            CHECK_FALSE(group().changed());
        }
    }
    SECTION("All folded references must be on the proper side of this layer") {
        auto model = std::make_shared<ModelWallPlan>();
        model->grid.print_z = {5.9, 6., 6.1};
        owner.model_plan = model;
        const auto body = add(3, 2., erSupportMaterial);
        auto &refs = plan->tasks.front().sources;
        refs.push_back({2, SupportTaskKind::BottomContact, 0});
        refs.push_back({3, SupportTaskKind::TopContact, 2});
        const auto wall = add(1, 7.);
        const auto other = add(3, 7.3);
        SECTION("The earlier floor is finished and the roof prints later") {
            CHECK(group().changed());
            CHECK((f.ids() == std::vector<PlanId>{prev, wall, body, other}));
            CHECK(valid_deferred_support(f.input, 2, {}));
            refs.back().contact_layer = 1;
            CHECK_FALSE(valid_deferred_support(f.input, 2, {}));
        }
        SECTION("Do not move a contact without complete clearance evidence") {
            SECTION("Floor on this layer") { refs[1].contact_layer = 1; }
            SECTION("Roof on this layer") { refs[2].contact_layer = 1; }
            SECTION("Invalid grid index") { refs[1].contact_layer = 3; }
            SECTION("Missing reference") { refs[2].contact_layer = invalid_index; }
            SECTION("Inconsistent contact") { plan->tasks.front().contact_layer = 1; }
            SECTION("Invalid grid height") { model->grid.print_z[0] = std::numeric_limits<double>::quiet_NaN(); }
            SECTION("Tree contacts are not tied to the model grid") { plan->native_tree_paths = true; }
            SECTION("The path intersects a model") { f.input.paths[1].entity = f.input.paths[2].entity; }
            CHECK_FALSE(group().changed());
        }
    }
    SECTION("Recheck the entire deferred group after joining supports from different instances") {
        owner.instances.push_back({102, Point::new_scale(20., 0.)});
        add(3, 1., erSupportMaterial);
        add(1, 3., erSupportMaterialInterface);
        add(3, 4., erSupportTransition);
        plan->tasks.back().sources.push_back({4, SupportTaskKind::BottomContact, invalid_index});
        auto &events = f.input.plan.events;
        events.back().layer->instance_index = 1;
        add(1, 7.);
        add(3, 7.3);
        const auto result = group();
        REQUIRE(result.changed());
        for (size_t i = 2; i < events.size(); ++i)
            if (events[i - 1].layer->kind == ExecutionLayerKind::Model &&
                events[i].layer->kind == ExecutionLayerKind::Support)
                REQUIRE(valid_deferred_support(f.input, i, {}));
    }
    SECTION("All independent tools finish in one visit even if some only have support") {
        auto &events = f.input.plan.events;
        const auto changes = [&] {
            size_t count = 0;
            for (size_t i = 1; i < events.size(); ++i)
                count += events[i - 1].deposition->nozzle.filament_id != events[i].deposition->nozzle.filament_id;
            return count;
        };
        std::array<unsigned, 4> tools{2, 3, 4, 5};
        do {
            for (size_t models = 1; models <= tools.size(); ++models)
                for (unsigned outgoing = 1; outgoing <= 5; ++outgoing) {
                    CAPTURE(tools, models, outgoing);
                    events.resize(1);
                    f.input.paths.resize(1);
                    plan->tasks.clear();
                    for (unsigned tool = 2; tool <= 5; ++tool) add(tool, tool, erSupportMaterial);
                    for (size_t i = 0; i < models; ++i) add(tools[i], 10. + i);
                    add(outgoing, 20., erExternalPerimeter, 6.1);
                    const auto native = f.ids();
                    const size_t before = changes();
                    const auto result = group();
                    auto ids = f.ids();
                    std::sort(ids.begin(), ids.end());
                    REQUIRE(ids == native);
                    REQUIRE(before == changes() + result.saved_changes);
                    size_t visits = 1;
                    for (size_t i = 2; i + 1 < events.size(); ++i) {
                        visits += events[i - 1].deposition->nozzle.filament_id != events[i].deposition->nozzle.filament_id;
                        if (events[i - 1].layer->kind == ExecutionLayerKind::Model &&
                            events[i].layer->kind == ExecutionLayerKind::Support)
                            REQUIRE(valid_deferred_support(f.input, i, {}));
                    }
                    REQUIRE(visits == tools.size());
                }
        } while (std::next_permutation(tools.begin(), tools.end()));
    }
    SECTION("A whole layer can require several independently deferred support visits") {
        const auto first = add(3, 1., erSupportMaterial);
        const auto second = add(0, 3., erSupportMaterial);
        const auto third = add(1, 5., erSupportMaterialInterface);
        const auto a = add(1, 8.);
        const auto b = add(0, 8.1);
        const auto c = add(3, 8.2);
        const auto result = group();
        CHECK(result.saved_changes == 3);
        CHECK((f.ids() == std::vector<PlanId>{prev, third, a, second, b, first, c}));
        CHECK(valid_deferred_support(f.input, 3, {}));
        CHECK(valid_deferred_support(f.input, 5, {}));
        // The last delayed tool still needs clearance from the first model.
        f.input.paths[1].entity = f.input.paths[4].entity;
        CHECK_FALSE(valid_deferred_support(f.input, 5, {}));
    }
}

TEST_CASE("Custom first and later layer sequences independently preserve their native execution order",
          "[MultiDiameter][ExecutionOrder]")
{
    using namespace Slic3r;
    OrderFixture f;
    for (double z : {0.1, 0.2})
        for (size_t object : {10, 20}) {
            f.add(RegionRole::Wall, object, 0, z);
            f.add(RegionRole::Wall, object, 1, z);
        }
    DynamicPrintConfig config;
    bool preserve_first = false;
    bool preserve_later = false;
    SECTION("Explicit custom first layer") {
        config.set_key_value("first_layer_sequence_choice", new ConfigOptionEnum<LayerSeq>(flsCutomize));
        config.set_key_value("first_layer_print_sequence", new ConfigOptionInts{1, 2});
        preserve_first = true;
    }
    SECTION("Explicit custom later layers") {
        config.set_key_value("other_layers_sequence_choice", new ConfigOptionEnum<LayerSeq>(flsCutomize));
        config.set_key_value("other_layers_print_sequence", new ConfigOptionInts{2, 4, 1, 2});
        config.set_key_value("other_layers_print_sequence_nums", new ConfigOptionInt(1));
        preserve_later = true;
    }
    SECTION("Legacy first layer has only a list of materials") {
        config.set_key_value("first_layer_print_sequence", new ConfigOptionInts{1, 2});
        preserve_first = true;
    }
    SECTION("Legacy later layers have a list of materials and ranges") {
        config.set_key_value("other_layers_print_sequence", new ConfigOptionInts{2, 4, 1, 2});
        config.set_key_value("other_layers_print_sequence_nums", new ConfigOptionInt(1));
        preserve_later = true;
    }
    SECTION("Explicit auto overrides a saved first-layer material list") {
        config.set_key_value("first_layer_sequence_choice", new ConfigOptionEnum<LayerSeq>(flsAuto));
        config.set_key_value("first_layer_print_sequence", new ConfigOptionInts{1, 2});
    }
    order_execution_depositions(f.input, config, {});
    std::vector<unsigned> first, later;
    for (const auto &event : f.input.plan.events)
        (event.print_z < 0.15 ? first : later).push_back(event.deposition->nozzle.filament_id);
    const std::vector<unsigned> native{0, 1, 0, 1};
    const std::vector<unsigned> grouped{0, 0, 1, 1};
    CHECK(first == (preserve_first ? native : grouped));
    CHECK(later == (preserve_later ? native : grouped));
}

TEST_CASE("Tower order candidates preserve immutable events while combining independent object visits",
          "[MultiDiameter][ExecutionOrder][FinalOrder]")
{
    using namespace Slic3r;
    const auto strategy = GENERATE(ExecutionOrderCandidate::PreferFewerVisits, ExecutionOrderCandidate::PreferLoadedNozzle);
    OrderFixture f;
    const PlanId start = f.add(RegionRole::Wall, 9, 0);
    // Simplified watch groups. Instance 0 has B,C,A; another instance has B,F,E.
    const PlanId b1 = f.add(RegionRole::Wall, 10, 1, .2);
    const PlanId b2 = f.add(RegionRole::Wall, 10, 1, .2, 1);
    const PlanId c1 = f.add(RegionRole::Wall, 10, 2, .2);
    const PlanId a1 = f.add(RegionRole::SolidInfill, 10, 0, .2);
    const PlanId e3 = f.add(RegionRole::Wall, 20, 3, .2);
    const PlanId f4 = f.add(RegionRole::Wall, 30, 4, .2);
    const PlanId f2 = f.add(RegionRole::Wall, 10, 4, .2, 1);
    const PlanId e2 = f.add(RegionRole::SolidInfill, 10, 3, .2, 1);
    const auto runs = [](const PreparedExecutionInput &input) {
        std::vector<unsigned> materials;
        for (const auto &e : input.plan.events) {
            const auto filament = e.deposition->nozzle.filament_id;
            if (materials.empty() || materials.back() != filament) materials.push_back(filament);
        }
        return materials;
    };
    order_execution_depositions(f.input, {}, {});
    CHECK((runs(f.input) == std::vector<unsigned>{0, 1, 2, 0, 3, 4, 3}));
    const auto before = f.ids();

    SECTION("Both candidate heuristics can save a visit on the frozen original order") {
        REQUIRE(reorder_execution_source_candidate(f.input, {}, strategy, {}));
        CHECK((runs(f.input) == std::vector<unsigned>{0, 1, 2, 0, 4, 3}));
        const auto ids = f.ids();
        CHECK(start == ids.front());
        CHECK(std::is_permutation(before.begin(), before.end(), ids.begin(), ids.end()));
        const auto pos = [&](PlanId id) { return std::find(ids.begin(), ids.end(), id) - ids.begin(); };
        CHECK(pos(b1) < pos(c1));
        CHECK(pos(c1) < pos(a1));
        CHECK(pos(b2) < pos(f2));
        CHECK(pos(f2) < pos(e2));
        CHECK(pos(f4) < pos(e3));
        for (const auto &event : f.input.plan.events) {
            REQUIRE(event.deposition);
            CHECK(event.deposition->path.index == event.id - 1);
            CHECK(event.print_z == Approx(event.id == start ? 0.1 : 0.2));
        }
        CHECK_FALSE(reorder_execution_source_candidate(f.input, {}, strategy, {}));
        CHECK(ids == f.ids());
    }
    SECTION("GraySafe and custom later layers prohibit this candidate") {
        const auto mode = GENERATE(flsGraySafe, flsCutomize);
        DynamicPrintConfig cfg;
        cfg.set_key_value("other_layers_sequence_choice", new ConfigOptionEnum<LayerSeq>(mode));
        CHECK_FALSE(reorder_execution_source_candidate(f.input, cfg, strategy, {}));
        CHECK(f.ids() == before);
    }
    SECTION("GraySafe and custom first layer alone still permit the upper group") {
        const auto mode = GENERATE(flsGraySafe, flsCutomize);
        DynamicPrintConfig cfg;
        cfg.set_key_value("first_layer_sequence_choice", new ConfigOptionEnum<LayerSeq>(mode));
        CHECK(reorder_execution_source_candidate(f.input, cfg, strategy, {}));
        CHECK(f.ids().front() == start);
    }
    SECTION("A same-height pause splits independent frontiers") {
        ExecutionEvent pause;
        pause.id = 90;
        pause.kind = ExecutionEventKind::Pause;
        pause.print_z = .2;
        f.input.plan.events.insert(f.input.plan.events.end() - 3, pause);
        const auto original = f.ids();
        reorder_execution_source_candidate(f.input, {}, strategy, {});
        const auto ids = f.ids();
        const auto split = std::find(ids.begin(), ids.end(), pause.id);
        const auto oldsplit = std::find(original.begin(), original.end(), pause.id);
        REQUIRE(split - ids.begin() == oldsplit - original.begin());
        CHECK(std::is_permutation(ids.begin(), split, original.begin(), oldsplit));
        CHECK(std::is_permutation(split + 1, ids.end(), oldsplit + 1, original.end()));
    }
    SECTION("Cancellation propagates before speculative reordering") {
        REQUIRE_THROWS_AS(reorder_execution_source_candidate(f.input, {}, strategy, [] { throw std::runtime_error("cancel"); }),
                          std::runtime_error);
        CHECK(f.ids() == before);
    }
}

TEST_CASE("Source candidates keep first material, custom first layer, source phases and per-instance chains",
          "[MultiDiameter][ExecutionOrder][FinalOrder]")
{
    using namespace Slic3r;
    const auto strategy = GENERATE(ExecutionOrderCandidate::PreferFewerVisits, ExecutionOrderCandidate::PreferLoadedNozzle);
    SECTION("One instance cannot trade wall or infill order for fewer material switches") {
        OrderFixture f;
        for (unsigned filament : {1u, 2u, 1u}) f.add(RegionRole::Wall, 10, filament);
        f.add(RegionRole::SolidInfill, 10, 2);
        const auto original = f.ids();
        CHECK_FALSE(reorder_execution_source_candidate(f.input, {}, strategy, {}));
        CHECK(f.ids() == original);
    }
    SECTION("A first-layer list from a legacy project locks that exact phase") {
        OrderFixture f;
        for (unsigned i = 0; i < 4; ++i) f.add(RegionRole::Wall, 10 + i, i % 2);
        DynamicPrintConfig cfg;
        cfg.set_key_value("first_layer_print_sequence", new ConfigOptionInts{1, 2});
        const auto original = f.ids();
        CHECK_FALSE(reorder_execution_source_candidate(f.input, cfg, strategy, {}));
        CHECK(f.ids() == original);
    }
    SECTION("First-layer GraySafe keeps its source order even without a material list") {
        OrderFixture f;
        for (unsigned i = 0; i < 4; ++i) f.add(RegionRole::Wall, 10 + i, i % 2);
        const auto original = f.ids();
        DynamicPrintConfig cfg;
        cfg.set_key_value("first_layer_sequence_choice", new ConfigOptionEnum<LayerSeq>(flsGraySafe));
        CHECK_FALSE(reorder_execution_source_candidate(f.input, cfg, strategy, {}));
        CHECK(f.ids() == original);
    }
    SECTION("Explicit auto overrides a material list saved in an older project") {
        OrderFixture f;
        for (unsigned i = 0; i < 4; ++i) f.add(RegionRole::Wall, 10 + i, i % 2);
        DynamicPrintConfig cfg;
        cfg.set_key_value("first_layer_sequence_choice", new ConfigOptionEnum<LayerSeq>(flsAuto));
        cfg.set_key_value("first_layer_print_sequence", new ConfigOptionInts{1, 2});
        CHECK(reorder_execution_source_candidate(f.input, cfg, strategy, {}));
    }
    SECTION("Changing the first physical material would change device startup conditioning") {
        OrderFixture f;
        const PlanId first = f.add(RegionRole::Wall, 10, 2);
        f.add(RegionRole::Wall, 11, 1);
        f.add(RegionRole::Wall, 12, 2);
        REQUIRE(reorder_execution_source_candidate(f.input, {}, strategy, {}));
        CHECK(f.ids().front() == first);
    }
    SECTION("Skirt, brim, support and model remain hard phase boundaries") {
        OrderFixture f;
        const PlanId skirt = f.add(RegionRole::Adhesion, 10, 2);
        f.adhesion->tasks.back().kind = AdhesionTaskKind::Skirt;
        const PlanId brim = f.add(RegionRole::Adhesion, 12, 1);
        const PlanId support = f.add(RegionRole::SupportBase, 13, 0);
        std::vector<PlanId> model;
        for (unsigned i = 0; i < 4; ++i) model.push_back(f.add(RegionRole::Wall, 20 + i, i % 2));
        reorder_execution_source_candidate(f.input, {}, strategy, {});
        const auto ids = f.ids();
        CHECK(ids[0] == skirt);
        CHECK(ids[1] == brim);
        CHECK(ids[2] == support);
        CHECK(std::is_permutation(ids.begin() + 3, ids.end(), model.begin(), model.end()));
    }
    SECTION("A large phase stays within the finite search bound") {
        OrderFixture f;
        for (unsigned i = 0; i < 20; ++i) f.add(RegionRole::Wall, i + 1, i % 2);
        const auto original = f.ids();
        CHECK_FALSE(reorder_execution_source_candidate(f.input, {}, strategy, {}));
        CHECK(f.ids() == original);
    }
}

TEST_CASE("Region material order preserves native dependencies at the same actual height",
          "[MultiDiameter][ExecutionOrder][RegionOrder]")
{
    using namespace Slic3r;
    const auto strategy = GENERATE(ExecutionOrderCandidate::GroupRegionMaterials, ExecutionOrderCandidate::GroupRegionResidents);
    OrderFixture f;
    auto &owner = f.input.objects.emplace_back();
    owner.source_object_id = 10;
    owner.instances = {{101, Point::new_scale(2., 3.)}};
    const auto path = [&](unsigned material, size_t region, double y, RegionRole role = RegionRole::Wall, double z = 0.2) {
        const auto id = f.add(role, 10, material, z);
        auto &d = *f.input.plan.events.back().deposition;
        d.region = RegionRef{10, region};
        d.nozzle.physical_nozzle_id = material;
        auto entity = std::make_shared<ExtrusionPath>(role == RegionRole::Bridge ? erBridgeInfill : erExternalPerimeter,
                                                       0.04, 0.4f, 0.1f);
        entity->polyline.points = {Point::new_scale(1., y), Point::new_scale(4., y)};
        f.input.paths.back().entity = entity;
        return id;
    };
    ExecutionOrderSearchStats stats;
    DynamicPrintConfig config;
    SECTION("Separate regions in the same instance can finish a material together") {
        const auto wall = path(3, 7, 2.);
        const auto crown = path(1, 0, 12.);
        const auto fill = path(3, 7, 2.2, RegionRole::SolidInfill);
        REQUIRE(reorder_execution_source_candidate(f.input, config, strategy, {}, stats));
        CHECK((f.ids() == std::vector<PlanId>{wall, fill, crown}));
        CHECK(stats.reordered_groups == 1);
        CHECK(stats.nodes > 0);
    }
    SECTION("The edges of two deposited beads touch even though their centrelines do not") {
        path(3, 7, 1.);
        path(1, 0, 8.);
        path(3, 5, 8.39, RegionRole::Bridge);
        f.input.plan.events.back().deposition->span.bottom_z = 0.15;
        f.input.plan.events.back().deposition->actual_height = 0.05;
        const auto native = f.ids();
        CHECK_FALSE(reorder_execution_source_candidate(f.input, config, strategy, {}, stats));
        CHECK(f.ids() == native);
    }
    SECTION("A crossing inside long segments keeps a bridge behind its anchor") {
        path(3, 7, 1.);
        path(1, 0, 8.);
        path(3, 5, 9., RegionRole::Bridge);
        auto bridge = std::make_shared<ExtrusionPath>(erBridgeInfill, 0.04, 0.4f, 0.1f);
        bridge->polyline.points = {Point::new_scale(2.5, 5.), Point::new_scale(2.5, 11.)};
        f.input.paths.back().entity = bridge;
        const auto native = f.ids();
        CHECK_FALSE(reorder_execution_source_candidate(f.input, config, strategy, {}, stats));
        CHECK(f.ids() == native);
    }
    SECTION("A pause separates regions at the same height") {
        path(3, 7, 2.);
        path(1, 0, 12.);
        ExecutionEvent pause;
        pause.kind = ExecutionEventKind::Pause;
        pause.id = 3;
        pause.print_z = 0.2;
        pause.pause_index = 0;
        f.input.plan.events.push_back(pause);
        path(3, 5, 22.);
        const auto native = f.ids();
        CHECK_FALSE(reorder_execution_source_candidate(f.input, config, strategy, {}, stats));
        CHECK(f.ids() == native);
    }
    SECTION("User-defined later layer order is retained") {
        path(1, 0, 12., RegionRole::Wall, 0.1);
        path(3, 7, 2.);
        path(1, 0, 12.);
        path(3, 5, 22.);
        config.set_key_value("other_layers_sequence_choice", new ConfigOptionEnum<LayerSeq>(flsCutomize));
        const auto native = f.ids();
        CHECK_FALSE(reorder_execution_source_candidate(f.input, config, strategy, {}, stats));
        CHECK(f.ids() == native);
    }
    SECTION("Missing geometry keeps the whole window in native order") {
        path(3, 7, 2.);
        path(1, 0, 12.);
        path(3, 5, 22.);
        f.input.paths[1].entity.reset();
        const auto native = f.ids();
        CHECK_FALSE(reorder_execution_source_candidate(f.input, config, strategy, {}, stats));
        CHECK(f.ids() == native);
        CHECK(stats.geometry_fallbacks == 1);
    }
    SECTION("A bounded phase falls back to its original source order") {
        for (unsigned i = 0; i < 70; ++i) path(i % 2, i, 2. * i);
        const auto native = f.ids();
        CHECK_FALSE(reorder_execution_source_candidate(f.input, config, strategy, {}, stats));
        CHECK(f.ids() == native);
        CHECK(stats.budget_fallbacks == 1);
    }
    SECTION("Cancellation stops before the first window is changed") {
        path(3, 7, 2.);
        path(1, 0, 12.);
        path(3, 5, 22.);
        const auto native = f.ids();
        REQUIRE_THROWS_AS(reorder_execution_source_candidate(f.input, config, strategy,
                          [] { throw std::runtime_error("cancel"); }, stats), std::runtime_error);
        CHECK(f.ids() == native);
    }
}

TEST_CASE("Final order must save real material without making the tower or execution more expensive",
          "[MultiDiameter][ExecutionOrder][FinalOrder]")
{
    ExecutionOrderCost baseline;
    baseline.transactions = 6;
    baseline.tower_visits = 4;
    baseline.initializations = 2;
    baseline.physical_switches = 3;
    baseline.resident_replacements = 2;
    baseline.tower_depth_mm = 30.;
    baseline.tower_mm3 = 180.;
    baseline.purge_mm3 = 120.;
    baseline.credit_mm3 = 80.;
    baseline.device_mm3 = 300.;
    baseline.travel_mm = 125.;
    baseline.tower_seconds = 40.;
    baseline.motion_seconds = 81.;
    ExecutionOrderCost candidate = baseline;
    CHECK_FALSE(improves_execution_order_cost(baseline, baseline));

    SECTION("A real saving with the same number of source material visits can win") {
        candidate.device_mm3 -= 15.;
        CHECK(improves_execution_order_cost(candidate, baseline));
    }
    SECTION("Sub-resolution volume differences do not win") {
        candidate.tower_mm3 -= 0.005;
        CHECK_FALSE(improves_execution_order_cost(candidate, baseline));
    }
    SECTION("Fewer transactions and shorter travel cannot win a material tie") {
        --candidate.transactions;
        candidate.motion_seconds -= 10.;
        candidate.travel_mm -= 50.;
        CHECK_FALSE(improves_execution_order_cost(candidate, baseline));
    }
    SECTION("Tower credit must not be deducted again from the net device amount") {
        candidate.device_mm3 += 1.;
        candidate.credit_mm3 += 15.;
        --candidate.transactions;
        CHECK_FALSE(improves_execution_order_cost(candidate, baseline));
    }
    SECTION("Combined material savings cannot hide a deeper tower") {
        candidate.tower_mm3 -= 30.;
        candidate.tower_depth_mm += 2.;
        CHECK_FALSE(improves_execution_order_cost(candidate, baseline));
    }
    SECTION("Extra device flush cannot be hidden in reduced tower usage") {
        candidate.device_mm3 += 5.;
        candidate.tower_mm3 -= 30.;
        CHECK_FALSE(improves_execution_order_cost(candidate, baseline));
    }
    SECTION("Saving device purge cannot hide an increase in tower material") {
        candidate.device_mm3 -= 30.;
        candidate.tower_mm3 += 5.;
        CHECK_FALSE(improves_execution_order_cost(candidate, baseline));
    }
    SECTION("Losing a physical-nozzle initialization is not an optimization") {
        --candidate.initializations;
        candidate.device_mm3 -= 90.;
        CHECK_FALSE(improves_execution_order_cost(candidate, baseline));
    }
    SECTION("Cost includes both extra tower visits and longer nominal execution") {
        candidate.tower_mm3 -= 30.;
        ++candidate.transactions;
        CHECK_FALSE(improves_execution_order_cost(candidate, baseline));
        candidate.transactions = baseline.transactions;
        candidate.motion_seconds += 10.;
        CHECK_FALSE(improves_execution_order_cost(candidate, baseline));
    }
}

TEST_CASE("Mixed-diameter tower conditioning resolves material targets independently of device flushing",
          "[MultiDiameter][ExecutionOrder][FinalOrder]")
{
    using namespace Slic3r;
    PrintConfig config;
    config.filament_diameter.values = {1.75, 1.75, 1.75};
    config.nozzle_diameter.values = {0.2, 0.4};
    config.filament_minimal_purge_on_wipe_tower.values = {15., 45., 31.};
    config.prime_volume.value = 20.;
    config.flush_multiplier.value = 1.;
    config.flush_volumes_matrix.values.assign(18, 0.);
    config.flush_volumes_matrix.values[9 + 1 * 3 + 2] = 260.;
    config.flush_volumes_matrix.values[9 + 2 * 3 + 1] = 180.;

    SECTION("One table and a global multiplier still use the target nozzle resident") {
        config.flush_multiplier.value = 1.25;
        config.flush_volumes_matrix.values.assign(9, 0.);
        config.flush_volumes_matrix.values[1 * 3 + 2] = 208.;
        config.flush_volumes_matrix.values[2 * 3 + 1] = 144.;
    }
    SECTION("Legacy nozzle-specific blocks keep their original volumes") {}

    CHECK(execution_tower_conditioning_volume(config, 0, 0) == 20.);
    CHECK(execution_tower_conditioning_volume(config, 0, 1) == 20.);
    CHECK(execution_tower_conditioning_volume(config, 1, 1) == 45.);
    CHECK(execution_tower_conditioning_volume(config, 2, 1) == 31.);

    TowerPlanningInput tower;
    tower.anchors = {{1, 0.1, 0}, {2, 0.2, 1}};
    PhysicalNozzleStateRecorder residents(2);
    const auto visit = [&](int filament, int previous, int nozzle, double purge, bool startup = false) {
        const auto topology = residents.evaluate(filament, previous, nozzle);
        REQUIRE(topology);
        const auto result = execution_flush_budget(config, *topology, ExecutionTowerFlushPolicy(tower), purge, startup);
        REQUIRE(std::holds_alternative<ExecutionFlushBudget>(result));
        REQUIRE(residents.commit(*topology));
        return std::get<ExecutionFlushBudget>(result);
    };
    const auto startup = visit(0, 0, 0, 0., true);
    CHECK(startup.requested_tower_volume == 0.);
    CHECK(startup.device_flush_volume == Approx(270. * PI * 1.75 * 1.75 / 4.));

    const auto initialize = visit(1, 0, 1, 45.);
    CHECK(initialize.requested_tower_volume == 45.);
    CHECK(initialize.device_flush_volume == Approx(startup.device_flush_volume));
    CHECK(initialize.tower_flush_credit == 0.);

    const auto resume = visit(0, 1, 0, 20.);
    CHECK(resume.requested_tower_volume == 20.);
    CHECK(resume.device_flush_volume == 0.);
    CHECK(resume.tower_flush_credit == 0.);

    config.purge_in_prime_tower.value = false;
    visit(1, 0, 1, 45.);
    const auto replace = visit(2, 1, 1, 31.);
    CHECK(replace.minimum_tower_volume == 31.);
    CHECK(replace.requested_tower_volume == 31.);
    CHECK(replace.required_flush_volume == 260.);
    CHECK(replace.device_flush_volume == 229.);
    CHECK(replace.tower_flush_credit == 31.);

    config.purge_in_prime_tower.value = true;
    const auto reverse = visit(1, 1, 1, 180.);
    CHECK(reverse.requested_tower_volume == 180.);
    CHECK(reverse.required_flush_volume == 180.);
    CHECK(reverse.device_flush_volume == 0.);
    CHECK(reverse.tower_flush_credit == 180.);

    // #19119: a wall-only filament needs no extra purge and earns no flush credit.
    config.purge_in_prime_tower.value = false;
    tower.wall_filament = 2;
    const auto wall = visit(2, 1, 1, 0.);
    CHECK(wall.requested_tower_volume == 0.);
    CHECK(wall.device_flush_volume == 260.);
}

TEST_CASE("Tower bridge qualification belongs to the exact material row and actual nozzle diameter",
          "[MultiDiameter][TowerStructure][TowerBridgeProfile]")
{
    using namespace Slic3r;
    DynamicPrintConfig profile;
    CHECK(k3_wipe_tower_bridge_span(profile, 0, 0.2) == 0.);
    profile.set_key_value("filament_wipe_tower_bridge_span_02", new ConfigOptionFloats({2., 4.}));
    profile.set_key_value("filament_wipe_tower_bridge_span_04", new ConfigOptionFloats({6., 0.}));
    profile.set_key_value("filament_wipe_tower_bridge_span_06", new ConfigOptionFloats({-1., 7.}));
    profile.set_key_value("filament_wipe_tower_bridge_span_08",
        new ConfigOptionFloats({std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()}));
    CHECK(k3_wipe_tower_bridge_span(profile, 0, 0.2) == 2.);
    CHECK(k3_wipe_tower_bridge_span(profile, 1, 0.2) == 4.);
    CHECK(k3_wipe_tower_bridge_span(profile, 2, 0.2) == 0.);
    CHECK(k3_wipe_tower_bridge_span(profile, 0, 0.4) == 6.);
    CHECK(k3_wipe_tower_bridge_span(profile, 1, 0.4) == 0.);
    CHECK(k3_wipe_tower_bridge_span(profile, 0, 0.6) == 0.);
    CHECK(k3_wipe_tower_bridge_span(profile, 1, 0.6) == 7.);
    CHECK(k3_wipe_tower_bridge_span(profile, 0, 0.8) == 0.);
    CHECK(k3_wipe_tower_bridge_span(profile, 1, 0.8) == 0.);
    CHECK(k3_wipe_tower_bridge_span(profile, 0, 0.5) == 0.);
}

TEST_CASE("Order cost replays finalized physical-nozzle transactions and placed tower motion",
          "[MultiDiameter][ExecutionOrder][FinalOrder]")
{
    using namespace Slic3r;
    PrintConfig config;
    config.filament_diameter.values = {1.75, 1.75, 1.75};
    config.nozzle_diameter.values = {0.2, 0.4};
    config.filament_minimal_purge_on_wipe_tower.values = {0., 0., 0.};
    config.prime_volume.value = 0.;
    config.flush_multiplier.value = 1.;
    config.flush_volumes_matrix.values.assign(18, 0.);
    config.flush_volumes_matrix.values[9 + 1 * 3 + 2] = 95.; // Physical nozzle 1, resident 1 to incoming 2.
    config.travel_speed.values = {100., 200.};
    config.machine_tool_change_time.value = 4.;
    config.machine_load_filament_time.value = 2.;
    config.machine_unload_filament_time.value = 3.;

    PreparedExecutionInput input;
    input.tower_input = std::make_shared<TowerPlanningInput>();
    auto tower = std::make_shared<MultiDiameterTowerPlan>();
    tower->slots.emplace_back().maximum = Vec2d(40., 7.);
    input.tower_plan = tower;
    input.initial_residents = {-1, -1};
    PhysicalNozzleStateRecorder residents(2);
    const auto transaction = [&](PlanId id, int filament, int from, int to, double deposited, double purge) {
        auto topology = residents.evaluate(filament, from, to);
        REQUIRE(topology);
        REQUIRE(residents.commit(*topology));
        const auto resolved = execution_flush_budget(config, *topology, ExecutionTowerFlushPolicy(*input.tower_input), purge, input.transactions.empty());
        REQUIRE(std::holds_alternative<ExecutionFlushBudget>(resolved));
        const auto &flush = std::get<ExecutionFlushBudget>(resolved);
        input.plan.transactions.push_back({id, *topology});
        auto &budget = input.transactions.emplace_back();
        budget.id = id;
        budget.finalized_budget = true;
        budget.required_flush_volume = flush.required_flush_volume;
        budget.device_flush_volume = flush.device_flush_volume;
        budget.tower_flush_volume = deposited;
        budget.tower_purge_volume = purge;
        budget.tower_flush_credit = flush.tower_flush_credit;
    };
    transaction(11, 0, 0, 0, 20., 10.);
    transaction(12, 1, 0, 1, 0., 0.);
    transaction(13, 2, 1, 1, 10., 5.);

    const auto path = [&](PlanId tx, unsigned material, unsigned nozzle, Vec2d a, Vec2d b, bool on_tower) {
        auto &event = input.plan.events.emplace_back();
        event.id = input.plan.events.size();
        event.kind = ExecutionEventKind::Extrusion;
        event.transaction_id = tx;
        event.print_z = 0.1;
        auto &dep = event.deposition.emplace();
        dep.role = on_tower ? RegionRole::Tower : RegionRole::Wall;
        dep.nozzle = {material, nozzle, 0.4, {0.05, 0.3}};
        dep.span = {0., 0.1, 0.1};
        dep.actual_height = 0.1;
        dep.path = {GeometryKind::ExtrusionPath, input.paths.size(), input.plan.stamp};
        auto &binding = input.paths.emplace_back();
        binding.speed_mm_s = 10.;
        binding.path = ExtrusionPath(on_tower ? erWipeTower : erPerimeter, .1, .4f, .1f);
        binding.path.polyline.points = {Point::new_scale(a), Point::new_scale(b)};
        if (on_tower) binding.tower_source = TowerPathRef{event.id, 0};
    };
    // The first transaction deposits tower, model, then tower again.
    path(11, 0, 0, {0., 0.}, {0., 10.}, true);
    path(11, 0, 0, {3., 14.}, {13., 14.}, false);
    path(11, 0, 0, {13., 20.}, {23., 20.}, true);
    path(12, 1, 1, {23., 20.}, {23., 30.}, false);
    path(13, 2, 1, {23., 32.}, {23., 42.}, true);

    // The first source path is object-local. The second instance's shift
    // and this plate's origin put it at (3,14)..(13,14) in tower coordinates.
    auto placed = std::make_shared<ExtrusionPath>(input.paths[1].path);
    placed->polyline.points = {Point::new_scale(-77., 14.), Point::new_scale(-67., 14.)};
    input.paths[1].entity = placed;
    auto &owner = input.objects.emplace_back();
    owner.source_object_id = 42;
    owner.instances = {{1, Point::new_scale(0., 0.)}, {2, Point::new_scale(100., 0.)}};
    input.source_plate_origin = Vec3d(20., 0., 0.);
    input.plan.events[1].layer = ExecutionLayerRef{ExecutionLayerKind::Model, 42, 0, 1};

    SECTION("Three tower paths over two material transactions") {
        const auto cost = execution_order_cost(config, input);
        REQUIRE(cost);
        CHECK(cost->transactions == 3);
        CHECK(cost->tower_visits == 2);
        CHECK(cost->initializations == 2);
        CHECK(cost->physical_switches == 1);
        CHECK(cost->resident_replacements == 1);
        CHECK(cost->tower_depth_mm == Approx(7.));
        CHECK(cost->tower_mm3 == Approx(30.));
        // Each physical nozzle loads three 90 mm segments on first use.
        // For 1->2 the remaining 90 mm3 is raised to the 100 mm3 device minimum.
        const double first_load = 3. * 90. * PI * 1.75 * 1.75 / 4.;
        CHECK(input.transactions[0].device_flush_volume == Approx(first_load));
        CHECK(input.transactions[1].device_flush_volume == Approx(first_load));
        CHECK(input.transactions[2].device_flush_volume == Approx(100.));
        CHECK(cost->device_mm3 == Approx(2. * first_load + 100.));
        CHECK(cost->purge_mm3 == Approx(15.));
        CHECK(cost->credit_mm3 == Approx(5.));
        CHECK(cost->travel_mm == Approx(13.));
        CHECK(cost->tower_seconds == Approx(3.));
        CHECK(cost->motion_seconds == Approx(16.12));
    }
    SECTION("Unfrozen budget cannot participate") {
        input.transactions[1].finalized_budget = false;
        CHECK_FALSE(execution_order_cost(config, input));
    }
    SECTION("A foreign transaction ID invalidates the cost") {
        ++input.transactions[1].id;
        CHECK_FALSE(execution_order_cost(config, input));
    }
    SECTION("A missing tower path cannot be given zero travel or motion time") {
        input.paths[0].path.polyline.points.clear();
        CHECK_FALSE(execution_order_cost(config, input));
    }
}

TEST_CASE("Tower routing shortens complete connectors without disturbing material changes",
          "[MultiDiameter][TowerRoute]")
{
    using namespace Slic3r;
    PrintConfig config;
    config.travel_speed.values = {100., 100.};
    config.wipe_tower_no_sparse_layers.value = false;
    config.wipe_tower_wipe_before_nozzle_change.value = false;
    OrderFixture f;
    auto &input = f.input;
    auto tower = std::make_shared<TowerPlanningInput>();
    input.tower_input = tower;
    MultiDiameterTowerPlan plan;
    const auto add = [&](TowerPathKind kind, double from, double to, unsigned filament = 0) {
        const PlanId id = f.add(RegionRole::Tower, 0, filament, 0.40);
        auto &event = input.plan.events.back();
        event.transaction_id = 11 + filament;
        event.deposition->nozzle.physical_nozzle_id = filament;
        auto &binding = input.paths.back();
        binding.tower_source->purge = kind == TowerPathKind::Purge;
        binding.path = ExtrusionPath(erWipeTower, .1, .4f, .1f);
        binding.path.polyline.points = {Point::new_scale(from, 0.), Point::new_scale(to, 0.)};
        auto &band = plan.bands.emplace_back();
        band.id = id;
        band.before_event_id = 100 + filament;
        band.filament_id = filament;
        band.span = event.deposition->span;
        if (kind == TowerPathKind::Purge) band.demand_id = 200 + id;
        if (kind == TowerPathKind::OuterWall) {
            band.kind = TowerBandKind::OuterWall;
            binding.path.polyline.points.push_back(Point::new_scale(from, 0.));
        }
        band.paths.push_back({kind, binding.path});
        plan.schedule.push_back({0, id, event.print_z, filament});
    };
    const auto route = [&] { return shorten_tower_routes(config, input, plan, {}); };
    SECTION("Use the next nozzle's inset purge entry and leave both purges untouched") {
        add(TowerPathKind::Purge, 0., 60.);
        add(TowerPathKind::SupportFill, 0., 60.);
        add(TowerPathKind::Purge, 60., 0., 1);
        CHECK(route().groups == 0); // Equal before and after without the inset.
        input.tower_starts[3].entry = Point::new_scale(58., 0.);
        const auto changes = route();
        CHECK(changes.reversed_support_ids == std::vector<PlanId>{2});
        for (size_t i : {0u, 2u})
            CHECK(plan.bands[i].paths.front().path.polyline.points == input.paths[i].path.polyline.points);
        const auto &fill = plan.bands[1].paths.front().path;
        CHECK(fill.first_point() == input.paths[1].path.last_point());
        CHECK(fill.last_point() == input.paths[1].path.first_point());
        CHECK(fill.total_volume() == input.paths[1].path.total_volume());
    }
    SECTION("A return to an object uses its instance shift and plate origin") {
        add(TowerPathKind::Purge, 0., 60.);
        add(TowerPathKind::SupportFill, 0., 60.);
        f.add(RegionRole::Wall, 42, 0, 0.40);
        input.plan.events.back().transaction_id = 11;
        auto path = std::make_shared<ExtrusionPath>(erPerimeter, .1, .4f, .1f);
        path->polyline.points = {Point::new_scale(60., 0.), Point::new_scale(70., 0.)};
        input.paths.back().entity = path;
        auto &owner = input.objects.emplace_back();
        owner.source_object_id = 42;
        owner.instances = {{1, Point::new_scale(20., 0.)}};
        input.source_plate_origin = Vec3d(80., 0., 0.);
        CHECK(route().reversed_support_ids == std::vector<PlanId>{2});
    }
    SECTION("Swap strips only inside the same anchor and transaction") {
        add(TowerPathKind::Purge, 10., 0.);
        add(TowerPathKind::SupportFill, 40., 60.);
        add(TowerPathKind::SupportFill, 0., 20.);
        add(TowerPathKind::Purge, 60., 70., 1);
        plan.bands[2].before_event_id = 101;
        auto separate = plan;
        CHECK(shorten_tower_routes(config, input, separate, {}).reordered_groups == 0);
        plan.bands[2].before_event_id = 100;
        CHECK(route().reordered_groups == 1);
        CHECK(plan.schedule[1].band_id == 3);
        CHECK(plan.schedule[2].band_id == 2);
    }
    SECTION("A paired fill must follow its leader even if swapping them shortens the trip") {
        add(TowerPathKind::Purge, 10., 0.);
        add(TowerPathKind::SupportFill, 40., 60.);
        add(TowerPathKind::SupportFill, 0., 20.);
        add(TowerPathKind::Purge, 60., 70., 1);
        tower->anchors = {{90, 0.30, 0}, {100, 0.50, 1}};
        plan.bands[0].before_event_id = 90;
        plan.bands[1].slot = 0;
        plan.bands[2].slot = 1;
        plan.bands[2].span.top_z = std::nextafter(0.40, 0.);
        auto separate = plan;
        REQUIRE(shorten_tower_routes(config, input, separate, {}).reordered_groups == 1);
        tower->grouped_support_anchors.insert(100);
        CHECK(route().reordered_groups == 0);
        CHECK(plan.schedule[1].band_id == 2);
        CHECK(plan.schedule[2].band_id == 3);
    }
    SECTION("A closed automatic wall keeps its orientation when the fill moves in front") {
        add(TowerPathKind::Purge, 10., 0.);
        add(TowerPathKind::OuterWall, 60., 70.);
        add(TowerPathKind::SupportFill, 0., 60.);
        add(TowerPathKind::Purge, 60., 70., 1);
        tower->wall_filament = 0;
        CHECK(route().groups == 0);
        tower->wall_filament = invalid_tool;
        CHECK(route().reordered_groups == 1);
        CHECK(plan.schedule[1].band_id == 3);
        CHECK(plan.bands[1].paths.front().path.polyline.points == input.paths[1].path.polyline.points);
    }
    SECTION("The fifth strip starts from the chosen exit of the first four") {
        add(TowerPathKind::Purge, 10., 0.);
        add(TowerPathKind::SupportFill, 50., 70.);
        add(TowerPathKind::SupportFill, 30., 60.);
        add(TowerPathKind::SupportFill, 70., 10.);
        add(TowerPathKind::SupportFill, 0., 60.);
        add(TowerPathKind::SupportFill, 20., 50.);
        add(TowerPathKind::Purge, 40., 60., 1);
        const auto changes = route();
        CHECK(changes.groups == 1);
        CHECK(changes.reversed_support_ids == std::vector<PlanId>{3});
        CHECK(plan.schedule[4].band_id == 4); // Exit at 10, not the original 60.
        CHECK(plan.bands[5].paths.front().path.first_point() == Point::new_scale(20., 0.));
    }
    SECTION("A shorter connector cannot increase time or move a protected path") {
        add(TowerPathKind::Purge, 0., 60.);
        add(TowerPathKind::SupportFill, 0., 60.);
        add(TowerPathKind::Purge, 40., 60., 1);
        auto &band = plan.bands[1];
        SECTION("Slower travel on the incoming nozzle") { config.travel_speed.values[1] = 20.; }
        SECTION("Reserved zero-budget support") { band.demand_id = 102; }
        SECTION("Bed foundation") { band.span.bottom_z = 0.; }
        SECTION("Contact path") { band.paths[0].kind = TowerPathKind::MaterialContact; }
        SECTION("A different material lands on the support") { plan.bands[2].supporting_bands.push_back(2); }
        SECTION("Directional path") { band.paths[0].path.set_reverse(); }
        SECTION("Pre-change nozzle wipe") { config.wipe_tower_wipe_before_nozzle_change.value = true; }
        SECTION("Compacted tower") { config.wipe_tower_no_sparse_layers.value = true; }
        SECTION("Start of a material visit") { input.plan.events.front().transaction_id = 10; }
        SECTION("Pause") {
            input.plan.events.back().kind = ExecutionEventKind::Pause;
            input.plan.events.back().deposition.reset();
        }
        CHECK(route().groups == 0);
        CHECK(band.paths[0].path.polyline.points == input.paths[1].path.polyline.points);
    }
}

TEST_CASE("Export view preserves island multiplicity and classified surface roles", "[MultiDiameter][Export]")
{
    using namespace Slic3r;
    ExPolygon rim {{0, 0}, {100, 0}, {100, 100}, {0, 100}};
    rim.holes.push_back(Slic3r::Polygon {{20, 20}, {20, 80}, {80, 80}, {80, 20}});
    const ExPolygon insert {{30, 30}, {50, 30}, {50, 50}, {30, 50}};
    const ExPolygons expected {rim, insert};
    CHECK(same_export_islands({insert, rim}, expected));
    CHECK_FALSE(same_export_islands({rim, insert, insert}, expected));
    CHECK_FALSE(same_export_islands({rim}, expected));
    auto wrong_hole = rim;
    wrong_hole.holes.front().points.front().x() += 1;
    CHECK_FALSE(same_export_islands({wrong_hole, insert}, expected));

    SurfaceCollection source;
    source.surfaces.emplace_back(stBottomBridge, insert);
    source.surfaces.front().bridge_angle = 0.5;
    auto copy = source;
    CHECK(same_export_fill_surfaces(copy, source));
    SECTION("Coincident solid and bridge footprints still have different print roles") {
        copy.surfaces.front().surface_type = stInternalSolid;
    }
    SECTION("Bridge direction follows the native classified region") {
        copy.surfaces.front().bridge_angle += 0.25;
    }
    SECTION("A thick fill cannot use the height of a skipped base layer") {
        copy.surfaces.front().thickness_layers++;
    }
    CHECK_FALSE(same_export_fill_surfaces(copy, source));
}

TEST_CASE("Placed model paths distinguish shared edges from colliding deposition", "[MultiDiameter][PathCollision]")
{
    using namespace Slic3r;
    OrderFixture f;
    auto &owner = f.input.objects.emplace_back();
    owner.source_object_id = 7;
    owner.instances = {{41, Point::new_scale(100., 50.)}, {42, Point::new_scale(120., 50.)}};
    f.input.source_plate_origin = Vec3d(100., 50., 0.);
    f.add(RegionRole::Wall, 7, 0, 0.2, 0);
    f.add(RegionRole::SolidInfill, 7, 0, 0.2, 1);
    auto first = std::make_shared<ExtrusionPath>(erExternalPerimeter, 0.08, 0.4f, 0.1f);
    first->polyline.points = {Point::new_scale(0., 0.), Point::new_scale(10., 0.)};
    auto second = std::make_shared<ExtrusionPath>(erSolidInfill, 0.08, 0.4f, 0.1f);
    auto place_second = [&](double y) {
        second->polyline.points = {Point::new_scale(-19., y), Point::new_scale(-11., y)};
    };
    place_second(0.);
    f.input.paths[0].entity = first;
    f.input.paths[1].entity = second;
    SECTION("Two instances at different origins can deposit on the same plate line") {
        CHECK_THROWS_AS(check_placed_execution_paths(f.input), ObjectPathConflict);
        f.input.plan.events[1].layer->instance_index = 0;
        second->polyline.points = first->polyline.points;
        CHECK_NOTHROW(check_placed_execution_paths(f.input));
    }
    SECTION("Crossing lines and shared endpoints are detected") {
        second->polyline.points = {Point::new_scale(-15., -1.), Point::new_scale(-15., 1.)};
        try {
            check_placed_execution_paths(f.input);
            FAIL("Expected the crossing extrusions to report their contact");
        } catch (const ObjectPathConflict &hit) {
            CHECK(hit.first_object == 7);
            CHECK(hit.second_object == 7);
            CHECK(hit.first_instance == 0);
            CHECK(hit.second_instance == 1);
            const Point origin = Point::new_scale(f.input.source_plate_origin.head<2>());
            const coord_t column = second->polyline.points.front().x() + owner.instances[1].shift.x() - origin.x();
            const coord_t row = first->polyline.points.front().y() + owner.instances[0].shift.y() - origin.y();
            CHECK(hit.plate_xy == Point(column, row));
            CHECK(hit.bottom_z == Approx(0.1));
            CHECK(hit.top_z == Approx(0.2));
            CHECK(hit.reach_mm == Approx(0.4));
        }
        second->polyline.points = {Point::new_scale(-10., 0.), Point::new_scale(-9., 1.)};
        CHECK_THROWS_AS(check_placed_execution_paths(f.input), ObjectPathConflict);
    }
    SECTION("The exterior of two beads can meet while both centerlines remain clear") {
        place_second(0.3906);
        CHECK_NOTHROW(check_placed_execution_paths(f.input));
        place_second(0.30);
        CHECK_THROWS_AS(check_placed_execution_paths(f.input), ObjectPathConflict);
        place_second(0.15);
        CHECK_THROWS_AS(check_placed_execution_paths(f.input), ObjectPathConflict);
    }
    SECTION("A wide constituent stroke is checked with its own native width") {
        place_second(0.29);
        auto multi = std::make_shared<ExtrusionMultiPath>();
        multi->paths.push_back(*second);
        multi->paths.back().width = 0.18f;
        f.input.paths[1].entity = multi;
        CHECK_NOTHROW(check_placed_execution_paths(f.input));
        multi->paths.push_back(*second);
        multi->paths.back().width = 0.65f;
        CHECK_THROWS_AS(check_placed_execution_paths(f.input), ObjectPathConflict);
    }
    SECTION("Round filaments have no rectangular shoulder allowance") {
        place_second(0.395);
        f.input.plan.events[1].deposition->cross_section = DepositionCrossSection::RoundBridge;
        f.input.plan.events[0].deposition->cross_section = DepositionCrossSection::RoundBridge;
        CHECK_THROWS_AS(check_placed_execution_paths(f.input), ObjectPathConflict);
    }
    SECTION("Only the interior of a deposited Z range collides, including a round bridge") {
        auto &upper = *f.input.plan.events[1].deposition;
        upper.span = {0.2, 0.3, 0.1};
        CHECK_NOTHROW(check_placed_execution_paths(f.input));
        upper.cross_section = DepositionCrossSection::RoundBridge;
        upper.actual_height = 0.18;
        CHECK_THROWS_AS(check_placed_execution_paths(f.input), ObjectPathConflict);
    }
    SECTION("Native E0 connections deposit nothing") {
        second->set_force_no_extrusion(true);
        CHECK_NOTHROW(check_placed_execution_paths(f.input));
    }
}

TEST_CASE("Multi-diameter layer bands use the mapped nozzle despite uniform project limits",
          "[MultiDiameter][LayerBands]")
{
    using namespace Slic3r;
    PrintConfig config;
    config.multi_nozzle_diameter_mode.value = true;
    config.nozzle_diameter.values = {0.4, 0.2, 0.6, 0.8};
    config.min_layer_height.values.assign(4, 0.08);
    config.max_layer_height.values.assign(4, 0.40);
    config.filament_diameter.values.assign(4, 1.75);
    config.filament_map.values = {2, 1, 3, 4};

    const LayerHeightRange expected[] = {{0.04, 0.14}, {0.08, 0.28}, {0.12, 0.42}, {0.16, 0.56}};
    std::vector<NozzleAssignment> nozzles;
    for (unsigned filament = 0; filament < 4; ++filament) {
        CAPTURE(filament);
        const auto resolved = resolve_nozzle_assignment(config, filament);
        REQUIRE(std::holds_alternative<NozzleAssignment>(resolved));
        nozzles.push_back(std::get<NozzleAssignment>(resolved));
        const auto &nozzle = nozzles.back();
        CHECK(nozzle.heights.minimum == Approx(expected[filament].minimum));
        CHECK(nozzle.heights.maximum == Approx(expected[filament].maximum));
        CHECK(nozzle_layer_band_max_height(config, nozzle.diameter) == Approx(expected[filament].maximum));
    }

    // Reproduce the fine grid around Z=23.14 mm in the 1-cube project.
    LayerGrid grid;
    grid.bottom_z = 23.06;
    grid.print_z = {23.10, 23.14};
    LayerBandRequest request;
    request.nozzle = nozzles[0];
    request.top_layer = 1;
    const auto fine = plan_layer_bands(grid, request);
    REQUIRE(std::holds_alternative<LayerBandPlan>(fine));
    CHECK(std::get<LayerBandPlan>(fine).bands.size() == 2);

    request.nozzle = nozzles[1];
    const auto coarse = plan_layer_bands(grid, request);
    REQUIRE(std::holds_alternative<LayerBandPlan>(coarse));
    CHECK(std::get<LayerBandPlan>(coarse).bands.size() == 1);

    // A material boundary prevents merging. Only the fine nozzle may cover
    // the two steps independently during simplified object replanning.
    grid.hard_boundaries.push_back({23.10, BoundaryReason::Material});
    const auto retry = ModelPlanning::plan_simplified_object_bands(grid, {nozzles[0], nozzles[1]}, 0.08);
    REQUIRE(std::holds_alternative<ObjectBandSchedule>(retry));
    const auto &schedule = std::get<ObjectBandSchedule>(retry);
    CHECK(schedule.at(0).size() == 2);
    CHECK(schedule.at(1).empty());

    config.multi_nozzle_diameter_mode.value = false;
    CHECK(nozzle_layer_band_max_height(config, 0.6) == Approx(0.40));
    CHECK(config.min_layer_height.get_at(1) == Approx(0.08));
}

static Slic3r::DynamicPrintConfig mixed_nozzle_plate_config()
{
    using namespace Slic3r;
    auto cfg = DynamicPrintConfig::full_print_config();
    cfg.set_num_filaments(2);
    cfg.set("printer_model", "Creality K3");
    cfg.set_key_value("gcode_flavor", new ConfigOptionEnum<GCodeFlavor>(gcfKlipper));
    cfg.set("printer_variant", "0.4");
    cfg.set("multi_nozzle_diameter_mode", true);
    cfg.set("single_extruder_multi_material", false);
    cfg.set("silent_mode", false);
    cfg.set("enable_prime_tower", false);
    cfg.set("enable_support", false);
    cfg.set("initial_layer_print_height", 0.2);
    cfg.set("layer_height", 0.16);
    cfg.set("elefant_foot_compensation", 0.);
    cfg.set("wall_filament", 1);
    cfg.set("sparse_infill_filament", 1);
    cfg.set("solid_infill_filament", 1);
    cfg.set_key_value("nozzle_diameter", new ConfigOptionFloats{0.2, 0.4});
    cfg.set_key_value("min_layer_height", new ConfigOptionFloats{0.04, 0.08});
    cfg.set_key_value("max_layer_height", new ConfigOptionFloats{0.14, 0.28});
    cfg.set_key_value("filament_colour", new ConfigOptionStrings{"#000000", "#ffffff"});
    cfg.set_key_value("filament_diameter", new ConfigOptionFloats{1.75, 1.75});
    cfg.set_key_value("filament_type", new ConfigOptionStrings{"PLA", "PLA"});
    cfg.set_key_value("filament_map", new ConfigOptionInts{1, 2});
    cfg.set_key_value("filament_diameter_map", new ConfigOptionStrings{"0.2", "0.4"});
    cfg.set_key_value("filament_volume_map", new ConfigOptionInts{0, 0});
    for (const char *key : {"printer_extruder_id", "print_extruder_id"})
        cfg.set_key_value(key, new ConfigOptionInts{1, 2});
    for (const char *key : {"printer_nozzle_types", "print_nozzle_types", "filament_nozzle_types"})
        cfg.set_key_value(key, new ConfigOptionStrings{"Direct Drive Standard", "Direct Drive Standard"});
    for (const auto *keys : {&printer_options_with_variant_1, &printer_options_with_variant_2,
                             &print_options_with_variant, &filament_options_with_variant})
        for (const std::string &key : *keys)
            if (auto *rows = dynamic_cast<ConfigOptionVectorBase *>(cfg.option(key)))
                rows->resize(2);
    return cfg;
}

TEST_CASE("A missed internal bridge retries only its narrow island at band height",
          "[MultiDiameter][BridgeRetry]")
{
    using namespace Slic3r;
    auto cfg = mixed_nozzle_plate_config();
    cfg.set("layer_height", 0.2);
    cfg.set("thick_internal_bridges", true);
    cfg.set("sparse_infill_filament", 2);
    cfg.set_key_value("nozzle_diameter", new ConfigOptionFloats{0.4, 0.6});
    cfg.set_key_value("filament_diameter_map", new ConfigOptionStrings{"0.4", "0.6"});
    cfg.set_key_value("filament_map_mode", new ConfigOptionEnum<FilamentMapMode>(fmmManual));
    Model model;
    auto *part = model.add_object();
    part->add_volume(make_cube(20., 20., 4.));
    part->add_instance()->set_offset(Vec3d(60., 60., 0.));
    Print print;
    print.set_status_silent();
    print.apply(model, cfg);
    PlanStamp stamp;
    stamp.owner_id = print.id().id;
    stamp.revision = 1;
    PrintObject &object = *print.get_object(size_t(0));
    auto result = build_model_plan(object, stamp, [] {});
    if (auto *error = std::get_if<PlanError>(&result)) FAIL(error->message);
    auto &plan = std::get<ModelWallPlan>(result);
    auto &patches = plan.fill_patches;
    const auto it = std::find_if(patches.begin(), patches.end(), [](const ModelFillPatch &p) {
        return !p.bed_contact && p.surface.surface_type == stInternalSolid && p.band.span.top_z < 1.;
    });
    REQUIRE(it != patches.end());
    const size_t first = size_t(it - patches.begin());
    // Put two disconnected bridge islands over the solid base. The narrow
    // one is the carrier, so its neighbor must take ownership of the round paths.
    it->surface = Surface(stInternalBridge, ExPolygon{{-25000, -25000}, {25000, -25000},
                                                     {25000, 25000}, {-25000, 25000}});
    it->surface.bridge_angle = 0.;
    it->allow_round_bridge = true;
    it->no_overlap = {it->surface.expolygon};
    ModelFillPatch wide = *it;
    wide.id = patches.back().id + 1;
    wide.surface.expolygon = ExPolygon{{200000, 200000}, {600000, 200000},
                                      {600000, 600000}, {200000, 600000}};
    wide.no_overlap = {wide.surface.expolygon};
    patches.push_back(std::move(wide));
    if (auto error = ModelPlanning::generate_infill(object, plan, [] {})) FAIL(error->message);
    const auto &thin = plan.fills[first];
    const auto &round = plan.fills.back();
    CHECK(thin.cross_section == ModelFillCrossSection::ThinBridge);
    CHECK(thin.actual_height == Approx(patches[first].band.span.height));
    CHECK(thin.fill_carrier_patch_id == patches[first].id);
    CHECK_FALSE(intersection_pl(thin.fills.as_polylines(), patches[first].surface.expolygon).empty());
    CHECK(round.cross_section == ModelFillCrossSection::RoundBridge);
    CHECK(round.actual_height == Approx(0.4));
    CHECK(round.fill_carrier_patch_id == patches.back().id);
    CHECK_FALSE(intersection_pl(round.fills.as_polylines(), patches.back().surface.expolygon).empty());
}

TEST_CASE("Mixed-diameter combination uses the sparse nozzle and preserves solid fill",
          "[MultiDiameter][InfillCombination][19317]")
{
    using namespace Slic3r;
    const bool combine = GENERATE(false, true);
    const int solid = GENERATE(1, 2);
    CAPTURE(combine, solid);
    auto cfg = mixed_nozzle_plate_config();
    cfg.set("layer_height", 0.2);
    cfg.set("sparse_infill_filament", 2);
    cfg.set("solid_infill_filament", solid);
    cfg.set("infill_combination", combine);
    cfg.set_key_value("sparse_infill_pattern", new ConfigOptionEnum<InfillPattern>(ipRectilinear));
    cfg.set_key_value("sparse_infill_density", new ConfigOptionPercent(10.));
    cfg.set_key_value("filament_map_mode", new ConfigOptionEnum<FilamentMapMode>(fmmManual));
    cfg.set_key_value("filament_adhesiveness_category", new ConfigOptionInts{0, 0});
    cfg.set_key_value("filament_flow_ratio", new ConfigOptionFloats{1., 1.});

    Model model;
    auto *part = model.add_object();
    part->add_volume(make_cube(24., 24., 8.));
    part->add_instance()->set_offset(Vec3d(60., 60., 0.));
    Print print;
    print.set_status_silent();
    print.apply(model, cfg);
    REQUIRE(print.uses_multi_diameter_execution());
    REQUIRE_FALSE(validate_model_execution_mode(print));
    PlanStamp stamp;
    stamp.owner_id = print.id().id;
    stamp.revision = 1;
    PrintObject &object = *print.get_object(size_t(0));
    auto result = build_model_plan(object, stamp, [] {});
    if (auto *error = std::get_if<PlanError>(&result)) FAIL(error->message);
    auto &plan = std::get<ModelWallPlan>(result);
    REQUIRE(plan.fill_patches.size() == plan.fills.size());
    const double expected = combine ? 0.4 : 0.2;
    bool saw_sparse = false, saw_solid = false;
    for (size_t i = 0; i < plan.fill_patches.size(); ++i) {
        const auto &patch = plan.fill_patches[i];
        const auto &output = plan.fills[i];
        if (patch.surface.is_solid()) {
            CHECK(patch.height_policy != ModelHeightPolicy::CombinedSparse);
            CHECK(patch.nozzle.filament_id == unsigned(solid - 1));
            saw_solid |= !output.fills.empty();
            continue;
        }
        if (patch.surface.surface_type != stInternal || output.fills.empty()) continue;
        CHECK(patch.nozzle.filament_id == 1);
        CHECK(patch.band.span.height <= expected + EPSILON);
        if (std::abs(patch.band.span.height - expected) > EPSILON) continue;
        CHECK((patch.height_policy == ModelHeightPolicy::CombinedSparse) == combine);
        CHECK(output.actual_height == Approx(expected));
        REQUIRE_FALSE(validate_height_policy(patch.band.span, patch.nozzle, patch.height_policy, std::nullopt));
        std::vector<const ExtrusionEntity *> entities;
        collect_execution_entities(output.fills, entities);
        std::vector<const ExtrusionPath *> paths;
        for (const auto *entity : entities) REQUIRE(collect_native_execution_paths(*entity, paths));
        REQUIRE_FALSE(paths.empty());
        for (const auto *path : paths) {
            CHECK(path->height == Approx(expected));
            const Flow flow(path->width, float(expected), float(patch.nozzle.diameter));
            CHECK(path->mm3_per_mm == Approx(flow.mm3_per_mm()));
        }
        saw_sparse = true;
    }
    REQUIRE(saw_sparse);
    REQUIRE(saw_solid);
    if (!combine) return;

    const auto merged = std::find_if(plan.fill_patches.begin(), plan.fill_patches.end(),
        [](const ModelFillPatch &p) {
            return p.height_policy == ModelHeightPolicy::CombinedSparse &&
                   p.band.span.height > p.nozzle.heights.maximum + EPSILON;
        });
    REQUIRE(merged != plan.fill_patches.end());
    REQUIRE(merged->band.bottom_layer > 0);
    REQUIRE(merged->band.bottom_layer < merged->band.top_layer);
    auto invalid = *merged;
    invalid.surface.surface_type = stInternalSolid;
    CHECK(ModelPlanning::validate_fill_patch_height(plan, invalid).has_value());
    CHECK(validate_height_policy(merged->band.span, merged->nozzle, ModelHeightPolicy::Normal, std::nullopt).has_value());

    const size_t region = merged->region, floor = merged->band.bottom_layer, top = merged->band.top_layer;
    SECTION("An intermediate bridge floor splits a combined band even for the same filament")
    {
        const ModelPlanning::SparseFillFloors floors{{region, {floor}}};
        ModelPlanning::FillPlanner planner(object, plan, {});
        if (auto error = planner.run({})) FAIL(error->message);
        if (auto error = planner.run(floors)) FAIL(error->message);
        REQUIRE_FALSE(ModelPlanning::validate_model_fill_plan(plan, {}, &object));
        bool ends_at_floor = false;
        for (const auto &band : plan.fill_bands) {
            if (band.region != region || !band.includes_sparse) continue;
            CHECK_FALSE((band.band.bottom_layer <= floor && band.band.top_layer > floor));
            ends_at_floor |= band.band.top_layer == floor;
        }
        CHECK(ends_at_floor);

        // A retry must see the original fine contours, including the portion
        // previously reserved for a thick band that now crosses the floor.
        const auto cached = std::move(plan.fill_bands);
        if (auto error = ModelPlanning::plan_model_infill(object, plan, {}, floors)) FAIL(error->message);
        REQUIRE(plan.fill_bands.size() == cached.size());
        for (size_t i = 0; i < cached.size(); ++i) {
            const auto &fresh = plan.fill_bands[i];
            CHECK(fresh.band.bottom_layer == cached[i].band.bottom_layer);
            CHECK(fresh.band.top_layer == cached[i].band.top_layer);
            CHECK(fresh.height_policy == cached[i].height_policy);
            CHECK(fresh.area == cached[i].area);
        }
    }
    SECTION("A void on one fine layer preserves fine sparse fill on the other layers")
    {
        const Point probe = get_extents(merged->surface.expolygon).center();
        auto &surfaces = plan.fine_surfaces[region][floor + 1].surfaces.surfaces;
        auto source = std::find_if(surfaces.begin(), surfaces.end(), [&](const Surface &s) {
            return s.surface_type == stInternal && s.expolygon.contains(probe);
        });
        REQUIRE(source != surfaces.end());
        Slic3r::Polygon hole = BoundingBox(Point::new_scale(-3., -3.), Point::new_scale(3., 3.)).polygon();
        hole.translate(probe);
        hole.make_clockwise();
        source->expolygon.holes.push_back(hole);
        hole.make_counter_clockwise();
        surfaces.emplace_back(stInternalVoid, ExPolygon(hole));
        if (auto error = ModelPlanning::plan_model_infill(object, plan, {})) FAIL(error->message);
        REQUIRE_FALSE(ModelPlanning::validate_model_fill_plan(plan, {}, &object));
        CHECK(std::any_of(plan.fill_patches.begin(), plan.fill_patches.end(), [&](const ModelFillPatch &p) {
            return p.region == region && p.height_policy == ModelHeightPolicy::CombinedSparse &&
                   p.band.bottom_layer == floor && p.band.top_layer == top;
        }));
        // The common footprint ends at the edge of the 6 mm square. The
        // adjacent fine beads need clearance, but the center must survive.
        Point near_edge = probe;
        near_edge.x() += scale_(2.95);
        for (size_t layer = floor; layer <= top; ++layer) {
            size_t owners = 0;
            for (const auto &p : plan.fill_patches) {
                if (p.region != region || layer < p.band.bottom_layer || layer > p.band.top_layer) continue;
                CHECK_FALSE(p.surface.expolygon.contains(near_edge));
                if (!p.surface.expolygon.contains(probe)) continue;
                ++owners;
                CHECK(p.surface.surface_type == stInternal);
                CHECK(p.band.bottom_layer == p.band.top_layer);
            }
            CHECK(owners == (layer == floor + 1 ? 0u : 1u));
        }
    }
}

TEST_CASE("Mixed-diameter sparse fill keeps its bridge trees across merged bands and retries",
          "[MultiDiameter][AdaptiveCubic][Lightning]")
{
    using namespace Slic3r;
    const auto pattern = GENERATE(ipAdaptiveCubic, ipSupportCubic, ipLightning);
    const double diameter = GENERATE(0.6, 0.8);
    CAPTURE(pattern, diameter);
    auto cfg = mixed_nozzle_plate_config();
    cfg.set("layer_height", 0.2);
    cfg.set("sparse_infill_filament", 2);
    cfg.set_key_value("nozzle_diameter", new ConfigOptionFloats{0.4, diameter});
    cfg.set_key_value("filament_diameter_map", new ConfigOptionStrings{"0.4", diameter == 0.6 ? "0.6" : "0.8"});
    cfg.set_key_value("filament_map_mode", new ConfigOptionEnum<FilamentMapMode>(fmmManual));
    cfg.set_key_value("filament_adhesiveness_category", new ConfigOptionInts{0, 0});
    cfg.set_key_value("filament_flow_ratio", new ConfigOptionFloats{1., 1.});
    cfg.set_key_value("sparse_infill_pattern", new ConfigOptionEnum<InfillPattern>(pattern));
    cfg.set_key_value("sparse_infill_density", new ConfigOptionPercent(15.));

    Model model;
    auto *part = model.add_object();
    part->add_volume(make_cube(32., 32., 12.));
    part->add_instance()->set_offset(Vec3d(60., 60., 0.));
    Print print;
    print.set_status_silent();
    print.apply(model, cfg);
    REQUIRE(print.uses_multi_diameter_execution());
    REQUIRE_FALSE(validate_model_execution_mode(print));
    PlanStamp stamp;
    stamp.owner_id = print.id().id;
    stamp.revision = 1;
    PrintObject &object = *print.get_object(size_t(0));
    auto result = build_model_plan(object, stamp, [] {});
    if (auto *error = std::get_if<PlanError>(&result)) FAIL(error->message);
    auto &plan = std::get<ModelWallPlan>(result);
    REQUIRE(bool(plan.fill_trees.adaptive) == (pattern == ipAdaptiveCubic));
    REQUIRE(bool(plan.fill_trees.support) == (pattern == ipSupportCubic));
    REQUIRE(bool(plan.fill_trees.lightning) == (pattern == ipLightning));
    if (pattern == ipLightning)
        REQUIRE(plan.fill_trees.lightning->layer_count() == plan.grid.print_z.size());
    const auto has_sparse_paths = [&] {
        if (plan.fills.size() != plan.fill_patches.size()) return false;
        for (size_t i = 0; i < plan.fill_patches.size(); ++i) {
            const auto &patch = plan.fill_patches[i];
            if (patch.surface.surface_type == stInternal && patch.band.bottom_layer < patch.band.top_layer &&
                patch.nozzle.filament_id == 1 && std::abs(patch.nozzle.diameter - diameter) < EPSILON &&
                std::abs(plan.fills[i].actual_height - patch.band.span.height) < EPSILON &&
                !plan.fills[i].fills.entities.empty())
                return true;
        }
        return false;
    };
    REQUIRE(has_sparse_paths());
    plan.fills.clear();
    REQUIRE_FALSE(ModelPlanning::generate_infill(object, plan, [] {}));
    REQUIRE(has_sparse_paths());

    // A missing tree must fail before a worker dereferences the filler context.
    plan.fill_trees = {};
    const auto error = ModelPlanning::generate_infill(object, plan, [] {});
    REQUIRE(error);
    CHECK(error->code == PlanErrorCode::InvalidReference);
    CHECK(error->message.find(pattern == ipLightning ? "lightning" : "octree") != std::string::npos);
}

TEST_CASE("Lightning respects part-level sparse nozzles, densities and hollow neighbours",
          "[MultiDiameter][Lightning]")
{
    using namespace Slic3r;
    const bool two_densities = GENERATE(false, true);
    CAPTURE(two_densities);
    auto cfg = mixed_nozzle_plate_config();
    cfg.set_key_value("filament_map_mode", new ConfigOptionEnum<FilamentMapMode>(fmmManual));
    cfg.set_key_value("filament_adhesiveness_category", new ConfigOptionInts{0, 0});
    cfg.set_key_value("filament_flow_ratio", new ConfigOptionFloats{1., 1.});
    cfg.set_key_value("sparse_infill_pattern", new ConfigOptionEnum<InfillPattern>(ipGrid));
    cfg.set_key_value("sparse_infill_density", new ConfigOptionPercent(0.));

    Model model;
    auto *part = model.add_object();
    auto &first = part->add_volume(make_cube(25., 25., 6.))->config;
    if (two_densities) {
        first.set_key_value("sparse_infill_pattern", new ConfigOptionEnum<InfillPattern>(ipLightning));
        first.set_key_value("sparse_infill_density", new ConfigOptionPercent(4.));
    }
    auto mesh = make_cube(25., 25., 6.);
    mesh.translate(30.f, 0.f, 0.f);
    auto &local = part->add_volume(std::move(mesh))->config;
    local.set_key_value("sparse_infill_filament", new ConfigOptionInt(2));
    local.set_key_value("sparse_infill_pattern", new ConfigOptionEnum<InfillPattern>(ipLightning));
    local.set_key_value("sparse_infill_density", new ConfigOptionPercent(15.));
    part->add_instance()->set_offset(Vec3d(70., 70., 0.));
    Print print;
    print.set_status_silent();
    print.apply(model, cfg);
    REQUIRE(print.uses_multi_diameter_execution());
    REQUIRE_FALSE(validate_model_execution_mode(print));
    auto &object = *print.get_object(size_t(0));
    PlanStamp stamp;
    stamp.owner_id = print.id().id;
    stamp.revision = 1;
    auto result = build_model_plan(object, stamp, [] {});
    if (auto *error = std::get_if<PlanError>(&result)) FAIL(error->message);
    const auto &plan = std::get<ModelWallPlan>(result);
    REQUIRE(plan.fill_trees.lightning);
    double volume[2] = {};
    for (size_t i = 0; i < plan.fill_patches.size(); ++i) {
        const auto &patch = plan.fill_patches[i];
        if (patch.surface.surface_type != stInternal || plan.fills[i].fills.entities.empty()) continue;
        const auto &region = object.printing_region(plan.regions[patch.region].source.region_id);
        CHECK(region.config().sparse_infill_pattern.value == ipLightning);
        REQUIRE(patch.nozzle.filament_id < 2);
        CHECK(patch.nozzle.filament_id == (region.config().sparse_infill_density.value == 15. ? 1 : 0));
        CHECK_FALSE(plan.fill_trees.lightning->getTreesForLayer(patch.band.top_layer).tree_roots.empty());
        if (!two_densities) {
            const Flow flow = region.flow(object, frInfill, object.slicing_parameters().layer_height, false);
            CHECK(plan.fill_trees.lightning->infilll_extrusion_width() == Approx(flow.scaled_width()).margin(1.));
        }
        volume[patch.nozzle.filament_id] += plan.fills[i].fills.total_volume();
    }
    CAPTURE(volume[0], volume[1]);
    CHECK((volume[0] > 0.) == two_densities);
    CHECK(volume[1] > volume[0]);
}

TEST_CASE("Mixed-diameter tree-based fill is limited to direct sparse patterns", "[MultiDiameter][AdaptiveCubic][Lightning]")
{
    using namespace Slic3r;
    PrintRegionConfig config;
    for (auto pattern : {ipAdaptiveCubic, ipSupportCubic, ipLightning}) {
        CHECK(ModelPlanning::supports_native_fill_pattern(config, pattern, true));
        CHECK_FALSE(ModelPlanning::supports_native_fill_pattern(config, pattern, false));
        config.locked_skin_infill_pattern.value = pattern;
        config.locked_skeleton_infill_pattern.value = ipGrid;
        CHECK_FALSE(ModelPlanning::supports_native_fill_pattern(config, ipLockedZag, true));
        config.locked_skin_infill_pattern.value = ipGrid;
        config.locked_skeleton_infill_pattern.value = pattern;
        CHECK_FALSE(ModelPlanning::supports_native_fill_pattern(config, ipLockedZag, true));
    }
    CHECK_FALSE(ModelPlanning::supports_native_fill_pattern(config, ipField, true));
    CHECK(ModelPlanning::supports_native_fill_pattern(config, ipGrid, true));
}

TEST_CASE("Mixed-diameter export filters pinholes only in merged layer islands", "[MultiDiameter][Export][17177]")
{
    using namespace Slic3r;
    auto box = [](double x, double y, double side) {
        return BoundingBox(Point::new_scale(x, y), Point::new_scale(x + side, y + side)).polygon();
    };
    // Keep both holes in the source region. Only the 0.02 mm square should disappear on merging.
    ExPolygon left(box(0., 0., 6.));
    left.holes = {box(2., 2., 0.02), box(4., 4., 0.04)};
    for (Slic3r::Polygon &hole : left.holes)
        hole.make_clockwise();

    Model model;
    auto *part = model.add_object();
    auto add = [&](const ExPolygon &shape, int filament) {
        auto *volume = part->add_volume(TriangleMesh(slices_to_mesh({{shape}}, 0., 0.4, 0.4)));
        for (const char *key : {"extruder", "wall_filament", "sparse_infill_filament", "solid_infill_filament"})
            volume->config.set_key_value(key, new ConfigOptionInt(filament));
    };
    add(left, 1);
    add(ExPolygon(box(6., 0., 6.)), 2);
    part->add_instance()->set_offset(Vec3d(60., 60., 0.));
    auto cfg = mixed_nozzle_plate_config();
    cfg.set_key_value("filament_adhesiveness_category", new ConfigOptionInts{0, 0});
    cfg.set_key_value("filament_flow_ratio", new ConfigOptionFloats{1., 1.});
    cfg.set_key_value("filament_map_mode", new ConfigOptionEnum<FilamentMapMode>(fmmManual));
    cfg.set("slice_closing_radius", 0.);
    cfg.set("resolution", 0.001);
    Print print;
    print.set_status_silent();
    print.apply(model, cfg);
    REQUIRE(print.uses_multi_diameter_execution());
    print.process();

    PlanStamp stamp;
    stamp.owner_id = print.id().id;
    stamp.revision = 1;
    auto result = make_prepared_model_execution(print, stamp);
    if (auto *error = std::get_if<PlanError>(&result)) FAIL(error->message);
    const auto &input = std::get<PreparedExecutionInput>(result);
    REQUIRE(input.objects.size() == 1);
    const auto &view = input.objects.front().export_object;
    REQUIRE(view);
    REQUIRE_FALSE(view->layers().empty());
    const Layer &layer = *view->layers().front();
    REQUIRE(layer.region_count() == 2);
    Polygons polygons;
    for (const LayerRegion *region : layer.regions())
        polygons_append(polygons, region->raw_slices);
    const ExPolygons raw = union_safety_offset_ex(polygons);
    REQUIRE(raw.size() == 1);
    REQUIRE(raw.front().holes.size() == 2);
    REQUIRE(layer.lslices.size() == 1);
    REQUIRE(layer.lslices.front().holes.size() == 1);
    CHECK(std::abs(layer.lslices.front().holes.front().area()) > sqr(scale_(0.03)));
    CHECK_FALSE(same_export_islands(layer.lslices, raw));
    CHECK_FALSE(validate_bound_execution_paths(print, input));
}

TEST_CASE("K3 derives only travel retraction length by diameter and keeps toolchange length editable",
          "[MultiDiameter][Retraction][19224]")
{
    using namespace Slic3r;
    auto cfg = mixed_nozzle_plate_config();
    cfg.set_key_value("filament_map_mode", new ConfigOptionEnum<FilamentMapMode>(fmmManual));
    cfg.set_key_value("nozzle_diameter", new ConfigOptionFloats{0.2, 0.8});
    cfg.set_key_value("filament_map", new ConfigOptionInts{2, 1});
    cfg.set_key_value("filament_diameter_map", new ConfigOptionStrings{"0.8", "0.2"});
    cfg.set_deserialize_strict("retraction_length", "0.5,2");
    cfg.set_deserialize_strict("retract_length_toolchange", "0.8,0.8");
    cfg.set_deserialize_strict("retraction_speed", "41,42");
    cfg.set_deserialize_strict("deretraction_speed", "35,36");
    cfg.set_deserialize_strict("retraction_minimum_travel", "1.25,1.75");
    for (const char *key : {"retraction_length", "retract_length_toolchange", "retraction_speed",
                            "deretraction_speed", "retraction_minimum_travel"})
        cfg.set_deserialize_strict(std::string("filament_") + key, "nil,nil");
    CHECK(is_multi_nozzle_auto_option("retraction_length#0"));
    for (const char *key : {"retract_length_toolchange", "retract_restart_extra_toolchange",
                            "retraction_speed", "deretraction_speed", "retraction_minimum_travel"})
        CHECK_FALSE(is_multi_nozzle_auto_option(std::string(key) + "#0"));

    Model model;
    auto *part = model.add_object();
    part->add_volume(make_cube(5., 5., 1.));
    part->add_instance();
    Print print;
    print.set_status_silent();
    print.apply(model, cfg);
    const auto &out = print.config();
    CHECK(out.retraction_length.values == std::vector<double>{2., 0.5});
    CHECK(out.retract_length_toolchange.values == std::vector<double>{0.8, 0.8});
    CHECK(out.retraction_speed.values == std::vector<double>{42., 41.});
    CHECK(out.deretraction_speed.values == std::vector<double>{36., 35.});
    CHECK(out.retraction_minimum_travel.values == std::vector<double>{1.75, 1.25});
    CHECK(print.full_print_config().option<ConfigOptionFloats>("retraction_speed")->values ==
          std::vector<double>{41., 42.});

    SECTION("Explicit zero and non-zero overrides follow the filament after remapping") {
        cfg.set_deserialize_strict("retract_length_toolchange", "1.1,1.1");
        cfg.set_deserialize_strict("filament_retract_length_toolchange", "0,nil");
        cfg.set_deserialize_strict("filament_retraction_speed", "nil,33");
        cfg.set_deserialize_strict("filament_deretraction_speed", "nil,0");
        cfg.set_deserialize_strict("filament_retraction_minimum_travel", "0,nil");
        cfg.set_key_value("filament_map", new ConfigOptionInts{1, 2});
        cfg.set_key_value("filament_diameter_map", new ConfigOptionStrings{"0.2", "0.8"});
        print.apply(model, cfg);
        CHECK(out.retract_length_toolchange.values == std::vector<double>{0., 1.1});
        CHECK(out.retraction_speed.values == std::vector<double>{41., 33.});
        CHECK(out.deretraction_speed.values == std::vector<double>{35., 0.});
        CHECK(out.retraction_minimum_travel.values == std::vector<double>{0., 1.75});
    }
    SECTION("Single-diameter mode restores mapped printer values") {
        cfg.set("multi_nozzle_diameter_mode", false);
        cfg.set_key_value("nozzle_diameter", new ConfigOptionFloats{0.4, 0.4});
        cfg.set_key_value("filament_diameter_map", new ConfigOptionStrings{"0.4", "0.4"});
        print.apply(model, cfg);
        CHECK(out.retract_length_toolchange.values == std::vector<double>{0.8, 0.8});
        CHECK(out.retraction_speed.values == std::vector<double>{42., 41.});
    }
}

TEST_CASE("Toolchange retracts only the difference and applies the pending extra once",
          "[GCodeWriter][Retraction][19224]")
{
    using namespace Slic3r;
    for (bool shared : {false, true}) {
        CAPTURE(shared);
        GCodeWriter writer;
        writer.config.gcode_flavor.value = gcfKlipper;
        writer.config.use_relative_e_distances.value = true;
        writer.config.single_extruder_multi_material.value = shared;
        writer.config.retraction_length.values = {0.5};
        writer.config.retract_restart_extra.values = {0.04};
        writer.config.retract_length_toolchange.values = {0.5};
        writer.config.retract_restart_extra_toolchange.values = {0.12};
        writer.set_extruders({0, 1});
        writer.toolchange(0);
        REQUIRE_FALSE(writer.retract().empty());
        CHECK(writer.retract_for_toolchange(false, 0.3).empty());
        CHECK(writer.retract_for_toolchange(true, 0.5).empty());
        CHECK(writer.extruder()->restart_extra() == Approx(0.04));
        CHECK(writer.retract_for_toolchange().empty());
        CHECK(writer.retract().empty());
        writer.toolchange(1);
        CHECK(writer.extruder()->restart_extra() == Approx(shared ? 0.12 : 0.));
        writer.toolchange(0);
        GCodeReader reader;
        reader.apply_config(writer.config);
        reader.parse_buffer(writer.unretract());
        CHECK(reader.e() == Approx(0.62));
        CHECK(writer.unretract().empty());

        // K3's 0.2 mm nozzle has already retracted 0.5 mm towards the shared 0.8 mm target.
        writer.config.retract_length_toolchange.values = {0.8};
        REQUIRE_FALSE(writer.retract().empty());
        reader.parse_buffer(writer.retract_for_toolchange());
        CHECK(reader.e() == Approx(-0.3));
        CHECK(writer.retract_for_toolchange().empty());
        reader.parse_buffer(writer.unretract());
        CHECK(reader.e() == Approx(0.92));
    }
}

TEST_CASE("K3 spiral vases use one physical nozzle and one continuous wall per object",
          "[MultiDiameter][SpiralVase]")
{
    using namespace Slic3r;
    auto cfg = mixed_nozzle_plate_config();
    cfg.set("spiral_mode", true);
    cfg.opt<ConfigOptionBoolsNullable>("filament_retract_when_changing_layer", true)->values.assign(2, false);
    cfg.set("layer_height", 0.2);
    cfg.set("wall_loops", 1);
    cfg.set("top_shell_layers", 0);
    cfg.set("bottom_shell_layers", 3);
    cfg.set("enable_prime_tower", true);
    cfg.set_key_value("sparse_infill_density", new ConfigOptionPercent(0.));
    cfg.set_key_value("print_sequence", new ConfigOptionEnum<PrintSequence>(PrintSequence::ByObject));
    cfg.set_key_value("filament_map_mode", new ConfigOptionEnum<FilamentMapMode>(fmmManual));
    cfg.set_key_value("filament_flow_ratio", new ConfigOptionFloats{1., 1.});
    cfg.set_key_value("filament_adhesiveness_category", new ConfigOptionInts{0, 0});

    Model model;
    for (int filament : {1, 2}) {
        auto *part = model.add_object();
        auto &volume = part->add_volume(make_cube(10., 10., 2.))->config;
        for (const char *key : {"extruder", "wall_filament", "sparse_infill_filament", "solid_infill_filament"})
            volume.set_key_value(key, new ConfigOptionInt(filament));
        part->add_instance()->set_offset(Vec3d(25. + 110. * (filament - 1), 55., 0.));
    }
    Print print;
    print.set_status_silent();

    SECTION("Every wall above the base spirals at the height of the active nozzle") {
        print.apply(model, cfg);
        REQUIRE_FALSE(print.uses_multi_diameter_execution());
        REQUIRE_FALSE(print.config().enable_prime_tower.value);
        const bool preflight = GENERATE(true, false);
        CAPTURE(preflight);
        if (preflight)
            REQUIRE(print.validate().string.empty());
        print.process();
        REQUIRE(print.objects().size() == 2);
        const auto path = boost::filesystem::temp_directory_path() /
                          boost::filesystem::unique_path("k3-spiral-%%%%-%%%%.gcode");
        ScopeGuard cleanup([&] { boost::system::error_code ec; boost::filesystem::remove(path, ec); });
        print.export_gcode(path.string(), nullptr);

        std::vector<int> sequence;
        int tool = -1;
        std::map<int, std::vector<double>> spiral_z;
        GCodeReader reader;
        reader.apply_config(cfg);
        REQUIRE(reader.parse_file(path.string(), [&](GCodeReader &state, const GCodeReader::GCodeLine &line) {
            if (line.cmd_is("T0") || line.cmd_is("T1"))
                tool = line.cmd_is("T0") ? 0 : 1;
            if (line.cmd_is("G1") && line.has(Z) && (line.has_x() || line.has_y()) && line.extruding(state)) {
                if (sequence.empty() || sequence.back() != tool)
                    sequence.push_back(tool);
                spiral_z[tool].push_back(line.new_Z(state));
            }
        }));
        REQUIRE(sequence == std::vector<int>{0, 1});
        for (const PrintObject *object : print.objects()) {
            const unsigned filament = object->object_extruders().front();
            const double height = filament == 0 ? 0.1 : 0.2;
            CHECK(object->slicing_parameters().layer_height == Approx(height));
            CHECK(object->slicing_parameters().first_print_layer_height == Approx(height));
            const auto &zs = spiral_z[filament];
            REQUIRE(zs.size() > object->layers().size());
            CHECK(zs.front() >= 3. * height - EPSILON);
            CHECK(zs.front() < 4. * height);
            CHECK(zs.back() == Approx(2.));
            CHECK(std::is_sorted(zs.begin(), zs.end()));
        }
    }
    SECTION("A single vase can use the smaller nozzle in by-layer mode") {
        model.delete_object(1);
        cfg.set_key_value("print_sequence", new ConfigOptionEnum<PrintSequence>(PrintSequence::ByLayer));
        print.apply(model, cfg);
        REQUIRE(print.validate().string.empty());
        print.process();
        REQUIRE(print.objects().size() == 1);
        CHECK(print.objects().front()->slicing_parameters().layer_height == Approx(0.1));
    }
    SECTION("By-layer printing cannot alternate between vases") {
        cfg.set_key_value("print_sequence", new ConfigOptionEnum<PrintSequence>(PrintSequence::ByLayer));
        print.apply(model, cfg);
        CHECK(print.validate().type == STRING_EXCEPT_SPIRAL_MODE_REQUIRES_BY_OBJECT);
        CHECK_THROWS_AS(print.process(), SlicingError);
    }
    SECTION("A separate bottom tool on the second vase is rejected") {
        model.objects.back()->volumes.front()->config.set_key_value("solid_infill_filament", new ConfigOptionInt(1));
        print.apply(model, cfg);
        CHECK(print.validate().type == STRING_EXCEPT_SPIRAL_MODE_MULTI_MATERIAL_UNSUPPORTED);
        CHECK_THROWS_AS(print.process(), SlicingError);
    }
}

static Slic3r::DynamicPrintConfig two_cube_plate(Slic3r::Model &model, bool tower,
                                                  const Slic3r::Vec3d &origin = Slic3r::Vec3d::Zero())
{
    using namespace Slic3r;
    for (int filament : {1, 2}) {
        auto *part = model.add_object();
        auto &volume = part->add_volume(make_cube(4., 4., 0.8))->config;
        for (const char *key : {"extruder", "wall_filament", "sparse_infill_filament", "solid_infill_filament"})
            volume.set_key_value(key, new ConfigOptionInt(filament));
        part->add_instance()->set_offset(origin + Vec3d(30. * filament, 60., 0.));
    }
    auto cfg = mixed_nozzle_plate_config();
    cfg.set("enable_prime_tower", tower);
    cfg.set_key_value("filament_adhesiveness_category", new ConfigOptionInts{0, 0});
    cfg.set_key_value("filament_flow_ratio", new ConfigOptionFloats{1., 1.});
    cfg.set_key_value("filament_minimal_purge_on_wipe_tower", new ConfigOptionFloats{15., 15.});
    cfg.set_key_value("wipe_tower_x", new ConfigOptionFloats{90.});
    cfg.set_key_value("wipe_tower_y", new ConfigOptionFloats{90.});
    cfg.set_key_value("filament_map_mode", new ConfigOptionEnum<FilamentMapMode>(fmmManual));
    return cfg;
}

TEST_CASE("Final K3 tower placement checks the deposited volume of a single placed instance",
          "[MultiDiameter][TowerOverlap]")
{
    using namespace Slic3r;
    OrderFixture f;
    auto &owner = f.input.objects.emplace_back();
    owner.source_object_id = 7;
    owner.instances = {{41, Point::new_scale(110., 60.)}};
    f.input.source_plate_origin = Vec3d(100., 50., 0.);
    f.add(GENERATE(RegionRole::Wall, RegionRole::SupportBase, RegionRole::Adhesion), 7, 0, 0.2);
    auto path = std::make_shared<ExtrusionPath>(erExternalPerimeter, 0.08, 0.4f, 0.1f);
    path->polyline.points = {Point::new_scale(0., 0.), Point::new_scale(10., 0.)};
    f.input.paths[0].entity = path;
    f.add(RegionRole::Tower, 0, 0, 0.25);
    auto plan = std::make_shared<MultiDiameterTowerPlan>();
    auto &band = plan->bands.emplace_back();
    // The path centreline stays outside. Only the bead edge overlaps the tower.
    band.area = {ExPolygon{Point::new_scale(12., 10.15), Point::new_scale(18., 10.15),
                           Point::new_scale(18., 11.), Point::new_scale(12., 11.)}};
    band.span = {0.15, 0.25, 0.1};
    plan->maximum_z = 0.25;
    f.input.tower_input = std::make_shared<TowerPlanningInput>();
    f.input.tower_plan = plan;
    TowerPathOverlap overlap;
    const auto error = check_execution_tower_obstacles(f.input, overlap);
    REQUIRE(error);
    REQUIRE(error->tower_order_failure == TowerOrderFailure::Obstacle);
    CHECK(overlap.bottom_z == Approx(0.15));
    CHECK(overlap.top_z == Approx(0.2));
    CHECK(unscale<double>(overlap.plate_xy.y()) >= 10.15 - EPSILON);
    owner.instances.front().shift = Point::new_scale(110., 58.);
    CHECK_FALSE(check_execution_tower_obstacles(f.input, overlap));
    owner.instances.front().shift = Point::new_scale(110., 60.);
    band.span = {0.2, 0.25, 0.05};
    CHECK_FALSE(check_execution_tower_obstacles(f.input, overlap));
    f.input.paths[0].entity.reset();
    const auto invalid = check_execution_tower_obstacles(f.input, overlap);
    REQUIRE(invalid);
    CHECK(invalid->tower_order_failure != TowerOrderFailure::Obstacle);
}

TEST_CASE("K3 tower overlaps allow temporary preview only and clear after repositioning",
          "[MultiDiameter][TowerOverlap]")
{
    using namespace Slic3r;
    Model model;
    const Vec3d origin(624., -312., 0.);
    auto cfg = two_cube_plate(model, true, origin);
    cfg.set_key_value("wipe_tower_x", new ConfigOptionFloats{30.});
    cfg.set_key_value("wipe_tower_y", new ConfigOptionFloats{60.});
    Print print;
    print.set_status_silent();
    print.set_plate_origin(origin);
    print.apply(model, cfg);
    print.process();
    PlanStamp stamp;
    stamp.owner_id = print.id().id;
    stamp.revision = 1;
    auto prepared = make_prepared_model_execution(print, stamp);
    if (auto *error = std::get_if<PlanError>(&prepared)) FAIL(error->message);
    auto &input = std::get<PreparedExecutionInput>(prepared);
    REQUIRE(input.tower_input);
    REQUIRE(input.tower_input->obstacles.empty());
    REQUIRE_FALSE(validate_prepared_execution_input(print, input));
    const auto path = boost::filesystem::temp_directory_path() /
                      boost::filesystem::unique_path("k3-overlap-%%%%-%%%%.gcode");
    ScopeGuard cleanup([&] { boost::system::error_code ec; boost::filesystem::remove(path, ec); });
    GCodeProcessorResult preview;
    // Direct export must check a caller-supplied plan even without the Print wrapper.
    GCode direct;
    REQUIRE_THROWS_AS(direct.do_export(&print, path.string().c_str(), &preview, {}, {}, &input), TowerPathConflict);
    REQUIRE_FALSE(boost::filesystem::exists(path));
    REQUIRE_THROWS_AS(print.export_gcode(path.string(), &preview), TowerPathConflict);
    REQUIRE_FALSE(boost::filesystem::exists(path));
    print.export_gcode(path.string(), &preview, {}, {}, nullptr, ObjectPathConflictPolicy::Report);
    print.wait_for_gcode_write();
    REQUIRE(boost::filesystem::file_size(path) > 0);
    REQUIRE(preview.conflict_result);
    CHECK(preview.conflict_result->_obj1 == nullptr);
    REQUIRE(preview.conflict_result->path_overlap);
    CHECK(preview.conflict_result->path_overlap->bottom_z == Approx(0.));
    CHECK_FALSE(preview.moves.empty());
    preview.reset();
    print.export_gcode_from_previous_file(path.string(), &preview, {});
    REQUIRE(preview.conflict_result);
    REQUIRE(preview.conflict_result->path_overlap);
    cfg.set_key_value("wipe_tower_x", new ConfigOptionFloats{90.});
    cfg.set_key_value("wipe_tower_y", new ConfigOptionFloats{90.});
    print.apply(model, cfg);
    print.process();
    print.export_gcode(path.string(), &preview);
    print.wait_for_gcode_write();
    CHECK_FALSE(preview.conflict_result);
    CHECK_FALSE(print.get_conflict_result());
}

TEST_CASE("K3 binds each pause once before all same-layer paths, including the tower",
          "[MultiDiameter][ExecutionOrder][Pause]")
{
    using namespace Slic3r;
    Model model;
    const Vec3d origin(624., -312., 0.);
    const bool tower = GENERATE(false, true);
    auto cfg = two_cube_plate(model, tower, origin);
    cfg.set("machine_pause_gcode", "PAUSE");
    model.plates_custom_gcodes[0].gcodes = {
        {0.01, CustomGCode::PausePrint, 1, "", "first"},
        {0.02, CustomGCode::PausePrint, 1, "", "second"},
        {0.39, CustomGCode::PausePrint, 1, "", "middle"},
        {1.0, CustomGCode::PausePrint, 1, "", "unreachable"}
    };
    Print print;
    print.set_status_silent();
    print.set_plate_origin(origin);
    print.apply(model, cfg);
    print.process();
    PlanStamp stamp;
    stamp.owner_id = print.id().id;
    stamp.revision = 1;
    auto result = make_prepared_model_execution(print, stamp);
    if (auto *error = std::get_if<PlanError>(&result)) FAIL(error->message);
    auto &input = std::get<PreparedExecutionInput>(result);
    REQUIRE_FALSE(validate_prepared_execution_input(print, input));
    auto &events = input.plan.events;
    std::vector<size_t> indices;
    double last_z = -1.;
    for (const auto &event : events) {
        if (event.deposition) last_z = event.print_z;
        if (event.kind != ExecutionEventKind::Pause) continue;
        REQUIRE(event.pause_index);
        CHECK_FALSE(event.layer);
        CHECK_FALSE(event.transaction_id);
        CHECK(last_z < event.print_z - EPSILON);
        indices.push_back(*event.pause_index);
    }
    const std::vector<size_t> expected{0, 1, 2};
    REQUIRE(indices == expected);
    auto mid = std::find_if(events.begin(), events.end(), [](const auto &event) { return event.pause_index == 2; });
    REQUIRE(mid + 1 != events.end());
    REQUIRE((mid + 1)->deposition);
    REQUIRE(mid->print_z == (mid + 1)->print_z);
    SECTION("Export starts pauses before deposition and never returns to a fictitious startup XY") {
        const auto path = boost::filesystem::temp_directory_path() /
                          boost::filesystem::unique_path("k3-pause-%%%%-%%%%.gcode");
        ScopeGuard cleanup([&] { boost::system::error_code ec; boost::filesystem::remove(path, ec); });
        GCodeProcessorResult preview;
        print.export_gcode(path.string(), &preview);
        std::vector<double> ticks;
        for (const auto &item : preview.custom_gcode_per_print_z)
            if (item.type == CustomGCode::PausePrint) ticks.push_back(item.print_z);
        REQUIRE(ticks.size() == 3);
        CHECK(ticks[0] == events.front().print_z);
        CHECK(ticks[1] == ticks[0]);
        CHECK(ticks[2] == mid->print_z);
        size_t count = 0;
        bool layer = false, started = false, startup = true;
        GCodeReader reader;
        reader.apply_config(cfg);
        REQUIRE(reader.parse_file(path.string(), [&](GCodeReader &, const GCodeReader::GCodeLine &line) {
            if (line.raw() == ";LAYER_CHANGE") {
                layer = true;
                started = false;
            }
            if (line.raw().find(";K3_EXECUTION_TRANSACTION ") == 0 || line.raw().find(";K3_EXECUTION_PATH ") == 0) {
                startup = false;
                started = true;
            }
            if (layer && startup)
                CHECK_FALSE((line.has_x() || line.has_y()));
            if (line.cmd_is("PAUSE")) {
                CHECK(layer);
                CHECK_FALSE(started);
                ++count;
            }
        }));
        CHECK(count == 3);
    }
    SECTION("Reject a pause delayed past the first path") {
        std::iter_swap(mid, mid + 1);
        CHECK(validate_prepared_execution_input(print, input));
    }
    SECTION("Reject a missing pause") {
        events.erase(mid);
        CHECK(validate_prepared_execution_input(print, input));
    }
    SECTION("Reject a duplicate binding") {
        mid->pause_index = 1;
        CHECK(validate_prepared_execution_input(print, input));
    }
}

TEST_CASE("Tower candidates verify their schedule and device bindings before plate bed contacts are frozen",
          "[MultiDiameter][TowerCandidate]")
{
    using namespace Slic3r;
    Model model;
    auto cfg = two_cube_plate(model, true);
    Print print;
    print.set_status_silent();
    print.apply(model, cfg);
    print.process();
    PlanStamp stamp;
    stamp.owner_id = print.id().id;
    stamp.revision = 1;
    std::vector<int> percentages;
    std::vector<std::string> phases;
    print.set_status_callback([&](const PrintBase::SlicingStatus &status) {
        if (status.percent < 0) return;
        percentages.push_back(status.percent);
        if (phases.empty() || phases.back() != status.text) phases.push_back(status.text);
    });
    auto result = make_prepared_model_execution(print, stamp);
    print.set_status_silent();
    if (auto *error = std::get_if<PlanError>(&result)) FAIL(error->message);
    SECTION("Progress identifies each object's walls and infill in order without going backwards") {
        REQUIRE_FALSE(percentages.empty());
        CHECK(percentages.front() == 75);
        CHECK(percentages.back() == 79);
        CHECK(std::is_sorted(percentages.begin(), percentages.end()));
        const std::vector<std::string> per_object{
            "Generating walls", "Reading wall contours", "Planning wall bands", "Assigning wall materials",
            "Planning wall patches", "Recovering wall patches", "Checking wall geometry", "Finalizing wall geometry",
            "Generating wall paths", "Classifying infill surfaces", "Planning infill bands", "Checking infill geometry",
            "Generating infill toolpath", "Generating support", "Generating support contact layers"
        };
        // Ignore the additional progress messages with completed/total counts.
        std::vector<std::string> stages;
        for (const auto& phase : phases)
            if (std::find(per_object.begin(), per_object.end(), phase) != per_object.end())
                stages.push_back(phase);
        CAPTURE(stages);
        REQUIRE(stages.size() == 2 * per_object.size());
        CHECK(std::equal(per_object.begin(), per_object.end(), stages.begin()));
        CHECK(std::equal(per_object.begin(), per_object.end(), stages.begin() + per_object.size()));
    }
    auto &input = std::get<PreparedExecutionInput>(result);
    REQUIRE(input.tower_plan);
    REQUIRE_FALSE(input.tower_plan->bands.empty());
    REQUIRE_FALSE(input.bed_contact.filaments.empty());
    input.bed_contact = {};
    REQUIRE_FALSE(validate_execution_tower_candidate(print, input));
    const auto stale = validate_prepared_execution_input(print, input);
    REQUIRE(stale);
    CHECK(stale->code == PlanErrorCode::StalePlan);

    SECTION("Externally supplied inputs always get full preflight before writing the file") {
        const auto path = boost::filesystem::temp_directory_path() /
                          boost::filesystem::unique_path("k3-external-preflight-%%%%-%%%%.gcode");
        const auto copied = input; // The source revision still matches, but the plate bed contact was erased.
        REQUIRE_FALSE(validate_execution_source_revision(print, copied));
        GCode exporter;
        REQUIRE_THROWS_AS(exporter.do_export(&print, path.string().c_str(), nullptr, {}, {}, &copied), SlicingError);
        CHECK_FALSE(boost::filesystem::exists(path));
    }
    SECTION("A plan cannot cross a plate switch even when the two plate origins coincide") {
        print.set_plate_index(print.get_plate_index() + 1);
        const auto error = validate_execution_source_revision(print, input);
        REQUIRE(error);
        CHECK(error->code == PlanErrorCode::StalePlan);
    }
    SECTION("A bead crossing the plate boundary fails during source binding") {
        // Move the plate origin past both test cubes while leaving the source entities intact.
        input.source_plate_origin.x() += 100.;
        const auto error = validate_bound_execution_paths(print, input);
        REQUIRE(error);
        CHECK(error->message == "Source extrusion leaves the printable area.");
    }
    SECTION("A missing device binding disqualifies a candidate") {
        REQUIRE_FALSE(input.transactions.empty());
        input.transactions.pop_back();
        const auto error = validate_execution_tower_candidate(print, input);
        REQUIRE(error);
        CHECK(error->code == PlanErrorCode::InvalidTransaction);
    }
    SECTION("A missing scheduled tower path disqualifies a candidate") {
        const auto path = std::find_if(input.paths.begin(), input.paths.end(),
            [](const ExecutionPathBinding &binding) { return binding.tower_source.has_value(); });
        REQUIRE(path != input.paths.end());
        path->tower_source.reset();
        const auto error = validate_execution_tower_candidate(print, input);
        REQUIRE(error);
        CHECK(error->code == PlanErrorCode::InvalidEvent);
    }
}

TEST_CASE("A mixed-diameter export waits for preheat and print temperature without a tower",
          "[MultiDiameter][ToolchangeWait]")
{
    using namespace Slic3r;
    const bool wait_enabled = GENERATE(false, true);
    CAPTURE(wait_enabled);
    auto cfg = mixed_nozzle_plate_config();
    cfg.set("ooze_prevention", true);
    cfg.set("wait_for_temperature_after_toolchange", wait_enabled);
    const std::string startup_wait = "M109 S215 ; custom startup wait";
    cfg.set_key_value("machine_start_gcode", new ConfigOptionString(startup_wait));
    cfg.set_key_value("filament_adhesiveness_category", new ConfigOptionInts{0, 0});
    cfg.set_key_value("filament_flow_ratio", new ConfigOptionFloats{1., 1.});
    cfg.set_key_value("filament_map_mode", new ConfigOptionEnum<FilamentMapMode>(fmmManual));
    cfg.set_key_value("nozzle_temperature", new ConfigOptionInts{220, 220});
    cfg.set_key_value("nozzle_temperature_initial_layer", new ConfigOptionInts{220, 220});

    Model model;
    for (int filament : {1, 2}) {
        auto *part = model.add_object();
        auto &volume = part->add_volume(make_cube(4., 4., 0.8))->config;
        for (const char *key : {"extruder", "wall_filament", "sparse_infill_filament", "solid_infill_filament"})
            volume.set_key_value(key, new ConfigOptionInt(filament));
        part->add_instance()->set_offset(Vec3d(30. * filament, 60., 0.));
    }
    Print print;
    print.set_status_silent();
    print.apply(model, cfg);
    REQUIRE(print.uses_multi_diameter_execution());
    print.process();
    const auto path = boost::filesystem::temp_directory_path() /
                      boost::filesystem::unique_path("k3-temperature-wait-%%%%-%%%%.gcode");
    ScopeGuard cleanup([&] { boost::system::error_code ec; boost::filesystem::remove(path, ec); });
    print.export_gcode(path.string(), nullptr);

    std::vector<unsigned> waits, preheats;
    size_t custom_startup_waits = 0;
    int selected_tool = -1;
    size_t paths = 0;
    bool saw_path = false, deposited = false;
    GCodeReader reader;
    reader.apply_config(cfg);
    const bool parsed = reader.parse_file(path.string(), [&](GCodeReader &state, const GCodeReader::GCodeLine &line) {
        if (line.raw().find(";K3_EXECUTION_TRANSACTION ") == 0) {
            waits.push_back(0);
            preheats.push_back(0);
            saw_path = deposited = false;
        } else if (line.raw().find(";K3_EXECUTION_PATH ") == 0) {
            ++paths;
            saw_path = true;
        } else if (line.cmd_is("T0") || line.cmd_is("T1")) {
            selected_tool = line.cmd_is("T0") ? 0 : 1;
        } else if (line.cmd_is("M109")) {
            CHECK(waits.empty());
            if (line.raw().find(startup_wait) == 0)
                ++custom_startup_waits;
        } else if (line.cmd_is("M8109")) {
            REQUIRE_FALSE(waits.empty());
            CHECK_FALSE(deposited);
            float temperature = 0.f, tool = -1.f;
            REQUIRE(line.has_value('S', temperature));
            REQUIRE(line.has_value('T', tool));
            if (line.raw().find(GCodeProcessor::ToolchangePreheatWaitComment) != std::string::npos) {
                CHECK(waits.back() == 0);
                CHECK(temperature == 190.f);
                ++preheats.back();
            } else {
                CHECK(temperature == 220.f);
                ++waits.back();
            }
            CHECK(tool == selected_tool);
        } else if (saw_path && (line.has_x() || line.has_y()) && line.extruding(state)) {
            deposited = true;
        }
    });
    REQUIRE(parsed);
    CHECK(custom_startup_waits == 1);
    REQUIRE(waits.size() > 1);
    REQUIRE(paths > waits.size()); // The same filament printed multiple paths within a visit.
    CHECK(waits.front() == 0); // Initial tool selection.
    CHECK(preheats.front() == 0);
    for (size_t i = 1; i < waits.size(); ++i) {
        CHECK(preheats[i] == (wait_enabled ? 1u : 0u));
        CHECK(waits[i] == (wait_enabled ? 1u : 0u));
    }
}

TEST_CASE("Pre-toolchange wipe follows deposited tower lines", "[MultiDiameter][TowerWipe]")
{
    using namespace Slic3r;
    Print print;
    PrintConfig config;
    config.apply(mixed_nozzle_plate_config(), true);
    CHECK_FALSE(config.wipe_tower_wipe_before_nozzle_change.value);
    config.wipe_tower_wipe_before_nozzle_change.value = true;
    config.z_hop.values = {0.4, 0.4};
    config.z_hop_types.values = {zhtSlope, zhtSlope};
    config.travel_slope.values = {3., 3.};
    config.travel_speed.values = {120., 120.};
    config.travel_speed_z.values = {120., 120.};
    config.machine_max_speed_z.values = {120., 120.};
    config.enable_prime_tower.value = true;
    GCode gcode;
    gcode.apply_print_config(config);
    gcode.writer().set_extruders({0, 1});
    gcode.writer().set_extruder(0);
    gcode.writer().set_is_first_layer(false);
    gcode.writer().set_position(Vec3d(20., 25., 0.18));
    WipeTower::ToolChangeResult tower{};

    SECTION("A lower tower permits an isolated purge line and leaves from the top of the lift") {
        struct Route {
            float line_end, purge_x, next_x;
            int slope_direction;
            float bed_max_x = 120.f;
            bool spiral_clear = true;
        };
        const Route route = GENERATE(
            Route{65.f, 80.f, 90.f,  1}, // Both directions fit. The next move is ahead.
            Route{65.f, 80.f, 10.f, -1}, // The next move is behind.
            Route{65.f, 80.f, 39.95f, 1}, // The two routes differ by less than a nozzle diameter.
            Route{45.f, 20.f, 90.f, -1}, // Start at X20 even with the purge entry there. Only 5 mm remain ahead.
            Route{26.f, 80.f, 90.f, -1}, // The 1 mm short-line margin stays clear.
            Route{65.f, 80.f, 90.f, -1, 45.f}, // The forward ramp would leave the plate at X45.
            Route{45.f, 42.1f, 90.f, -1, 120.f, false}); // Both helix directions enter the 2 mm purge exclusion.
        const auto mode = GENERATE(zhtSlope, zhtAuto, zhtNormal, zhtSpiral);
        const bool zero_hop = GENERATE(false, true);
        const double tower_z = zero_hop ? 0.18 : 0.10;
        if (zero_hop)
            config.z_hop.values = {0., 0.};
        config.z_hop_types.values = {mode, mode};
        config.printable_area.values = {{0., 0.}, {route.bed_max_x, 0.}, {route.bed_max_x, 120.}, {0., 120.}};
        gcode.apply_print_config(config);
        gcode.set_origin(8., 11.);
        CAPTURE(route.line_end, route.purge_x, route.next_x, route.bed_max_x, mode, zero_hop);
        tower.new_tool = 0;
        tower.is_tool_change = true;
        tower.extrusions = {{Vec2f(20, 30), 0.f, 0}, {Vec2f(route.line_end, 30), 0.45f, 0}};
        tower.purge_extrusions = std::make_pair(size_t(0), tower.extrusions.size());
        // A distant deposited row extends to the right of the first purge line.
        // Start at the left edge even when the head is already at the right.
        tower.extrusions.emplace_back(Vec2f(20, 36), 0.f, 0);
        tower.extrusions.emplace_back(Vec2f(90, 36), 0.45f, 0);
        gcode.writer().set_position(Vec3d(85., 25., 0.18));

        const std::string block = WipeTowerIntegration::wipe_nozzle_on_printed_tower(gcode, print, {&tower}, &tower,
            tower_z, Vec2f(route.purge_x, 30.f), 0.18, Vec2f::Zero(), 0.f, gcode.gcode_to_point(Vec2d(route.next_x, 30.)));
        REQUIRE(block.find("; PRE_TOOLCHANGE_TOWER_WIPE_START\n") == 0);
        CHECK(block.find("; PRE_TOOLCHANGE_TOWER_WIPE_END\n") != std::string::npos);
        const auto start = block.find(";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Start) + "\n");
        const auto end = block.find(";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_End) + "\n");
        REQUIRE(end != std::string::npos);
        REQUIRE(start < end);
        GCodeReader reader;
        reader.apply_config(config);
        reader.parse_buffer(block.substr(0, start));
        constexpr double wipe_start_x = 20.;
        const double wipe_length = route.line_end == 26.f ? 5. : 20.;
        CHECK(reader.x() == Approx(wipe_start_x));
        CHECK(reader.y() == Approx(30.));
        CHECK(reader.z() == Approx(tower_z));
        unsigned strokes = 0;
        reader.parse_buffer(block.substr(start, end - start), [&](GCodeReader &state, const GCodeReader::GCodeLine &line) {
            if (!line.cmd_is("G1")) return;
            CHECK_FALSE(line.has_e());
            if (line.has_x() || line.has_y()) {
                ++strokes;
                CHECK(line.dist_XY(state) == Approx(wipe_length));
                CHECK(line.new_Z(state) == Approx(tower_z));
                CHECK(line.new_F(state) == Approx(1800.));
            }
        });
        REQUIRE(strokes == 1);
        const double wipe_end_x = wipe_start_x + wipe_length;
        CHECK(reader.x() == Approx(wipe_end_x));
        const double exit_z = zero_hop ? tower_z : 0.58;
        const bool spiral = mode == zhtSpiral && route.spiral_clear;
        const bool sloped = mode != zhtNormal && !spiral;
        const double ramp_run = std::min(wipe_length, (exit_z - tower_z) / std::tan(3. * PI / 180.));
        const double exit_x = wipe_end_x + (sloped ? route.slope_direction * ramp_run : 0.);
        unsigned exit_moves = 0;
        reader.parse_buffer(block.substr(end), [&](GCodeReader &state, const GCodeReader::GCodeLine &line) {
            if (!(line.has_x() || line.has_y() || line.has_z())) return;
            ++exit_moves;
            CHECK_FALSE(line.has_e());
            CHECK(line.new_Z(state) > state.z());
            if (spiral)
                CHECK((line.cmd_is("G2") || line.cmd_is("G3")));
            else
                CHECK(line.cmd_is("G1"));
            CHECK(line.new_F(state) == Approx(7200.));
        });
        CHECK(exit_moves == (zero_hop ? 0u : 1u));
        CHECK(reader.x() == Approx(exit_x).margin(0.001));
        CHECK(reader.y() == Approx(30.));
        CHECK(reader.z() == Approx(exit_z));
        const Vec3d writer_position = gcode.writer().get_position();
        const Vec2d last_xy = gcode.point_to_gcode(gcode.last_pos());
        CHECK(writer_position.x() == Approx(reader.x()).margin(0.001));
        CHECK(writer_position.y() == Approx(reader.y()).margin(0.001));
        CHECK(writer_position.z() == Approx(reader.z()).margin(0.001));
        CHECK(last_xy.x() == Approx(reader.x()).margin(0.001));
        CHECK(last_xy.y() == Approx(reader.y()).margin(0.001));
        CHECK(gcode.writer().get_zhop() == Approx(exit_z - 0.18));
    }

    SECTION("Start at the tower edge on the outgoing visit's first purge line") {
        auto band = [](unsigned filament, float x0, float x1, float y) {
            WipeTower::ToolChangeResult result{};
            result.is_tool_change = true;
            result.new_tool = int(filament);
            result.extrusions = {{Vec2f(x0, y), 0.f, filament}, {Vec2f(x1, y), 0.45f, filament},
                                 {Vec2f(x1, y + 0.4f), 0.45f, filament}, {Vec2f(x0, y + 0.4f), 0.45f, filament}};
            result.purge_extrusions = std::make_pair(size_t(0), result.extrusions.size());
            return result;
        };
        const double head_x = GENERATE(15., 80.);
        const auto wipe = [&](const std::vector<const WipeTower::ToolChangeResult*>& surface,
                              const WipeTower::ToolChangeResult* outgoing, float purge_x = 80.f, double surface_z = 0.18) {
            gcode.writer().set_position(Vec3d(head_x, 25., surface_z));
            return WipeTowerIntegration::wipe_nozzle_on_printed_tower(gcode, print, surface, outgoing, surface_z,
                Vec2f(purge_x, 30.f), surface_z, Vec2f::Zero(), 0.f, Point::new_scale(80., 30.));
        };
        auto check_stroke = [&](const std::string& block, double start_x, double end_x, double surface_z = 0.18) {
            REQUIRE_FALSE(block.empty());
            GCodeReader reader;
            reader.apply_config(config);
            unsigned strokes = 0;
            reader.parse_buffer(block, [&](GCodeReader& state, const GCodeReader::GCodeLine& line) {
                if (line.has_z())
                    CHECK(line.new_Z(state) >= surface_z - EPSILON);
                if (line.cmd_is("G1") && line.has_x() && line.new_F(state) == 1800.) {
                    ++strokes;
                    CHECK(state.x() == Approx(start_x));
                    CHECK(line.new_X(state) == Approx(end_x));
                    CHECK(state.y() == Approx(30.));
                    CHECK(line.new_Y(state) == Approx(30.));
                    CHECK(line.new_Z(state) == Approx(surface_z));
                    CHECK_FALSE(line.has_e());
                }
            });
            CHECK(strokes == 1);
        };
        const auto older = band(0, 10, 60, 50);
        auto recent = band(0, 30, 60, 30);
        recent.extrusions.emplace(recent.extrusions.begin() + 1, Vec2f(34, 30), 0.45f, 0);
        auto other = band(1, 10, 60, 70);

        // The two collinear extrusion moves form the old filament's first line.
        // Its ends are equally close to the edges when it is the only deposit.
        check_stroke(wipe({&recent}, &recent), 30., 50.);
        // The stroke starts from the right tower edge, wherever the incoming filament starts.
        for (const float purge_x : {30.f, 45.f, 60.f, 80.f}) {
            CAPTURE(purge_x);
            check_stroke(wipe({&older, &recent, &other}, &recent, purge_x), 60., 40.);
        }
        // At Z12 all printed rows are at Y70 or farther, leaving a gap above Y30.
        // Project the outgoing Z11.9 first line onto Z12 even over that gap.
        recent.print_z = 11.9f;
        other.print_z = 12.f;
        check_stroke(wipe({&other}, &recent, 60.f, other.print_z), 60., 40., other.print_z);
        // Both old endpoints extend beyond this narrower top layer. X60 is closer to its X59 edge.
        auto narrower_surface = band(1, 40, 59, 70);
        narrower_surface.print_z = 12.f;
        check_stroke(wipe({&narrower_surface}, &recent, 60.f, narrower_surface.print_z), 60., 40., narrower_surface.print_z);
        recent = band(0, 54, 60, 30);
        recent.extrusions.insert(recent.extrusions.end(), older.extrusions.begin(), older.extrusions.end());
        // On a 6 mm line, only the 1 mm far-end margin shortens the stroke.
        for (const float purge_x : {54.f, 57.f, 60.f, 80.f}) {
            CAPTURE(purge_x);
            check_stroke(wipe({&older, &recent, &other}, &recent, purge_x), 60., 55.);
        }
        // Removing its neighboring row still uses the short first line.
        recent.extrusions[3].width = 0.f;
        check_stroke(wipe({&older, &recent, &other}, &recent), 60., 55.);
        CHECK(wipe({&older}, nullptr).empty());
        CHECK(wipe({&older}, &other).empty());
        recent.is_tool_change = false;
        CHECK(wipe({&older}, &recent).empty());
        recent.is_tool_change = true;
        recent.extrusions.clear();
        CHECK(wipe({&older}, &recent).empty());
    }

    SECTION("The native retraction wipe counts toward the total tower tail length") {
        const float available = GENERATE(6.f, 20.f, 25.f);
        const float tail_start = 20.f + available;
        const float retraction_end = tail_start - 3.f;
        tower.new_tool = 1;
        tower.extrusions = {{Vec2f(20, 30), 0.f, 0}, {Vec2f(tail_start, 30), 0.45f, 0}};
        tower.purge_extrusions = std::make_pair(size_t(2), tower.extrusions.size());
        const auto extension = WipeTowerIntegration::tower_wipe_extension(gcode, print, tower, 1,
            {Vec2f(tail_start, 30), Vec2f(retraction_end, 30)}, 0.10, Vec2f(80.f, 10.f), 90.f);
        REQUIRE(extension.has_value());
        // The 90-degree rotation maps the local X coordinate to world Y before translation.
        REQUIRE(extension->points.size() == 2);
        const Vec2d wipe_start = unscale(extension->points.front());
        const Vec2d wipe_end = unscale(extension->points.back());
        CHECK(wipe_start.x() == Approx(50.).margin(0.001));
        CHECK(wipe_start.y() == Approx(10. + tail_start).margin(0.001));
        CHECK(wipe_end.x() == Approx(50.).margin(0.001));
        CHECK(wipe_end.y() == Approx(10. + retraction_end - (available < 20.f ? 2. : 17.)).margin(0.001));
    }

    SECTION("The short tail margin also applies where the incoming purge cuts the printed line") {
        tower.new_tool = 1;
        tower.extrusions = {{Vec2f(20, 30), 0.f, 0}, {Vec2f(45, 30), 0.45f, 0},
                            {Vec2f(32, 30), 0.f, 1}, {Vec2f(32, 35), 0.45f, 1}};
        tower.purge_extrusions = std::make_pair(size_t(2), tower.extrusions.size());
        const auto extension = WipeTowerIntegration::tower_wipe_extension(gcode, print, tower, 1,
            {Vec2f(45, 30), Vec2f(42, 30)}, 0.10, Vec2f::Zero(), 0.f);
        REQUIRE(extension.has_value());
        // The 2 mm exclusion starts at X34. Leave 1 mm of the 11 mm available line.
        REQUIRE(extension->points.size() == 2);
        CHECK(extension->points.front() == Point(scale_(45.), scale_(30.)));
        CHECK(extension->points.back() == Point(scale_(35.), scale_(30.)));
    }
}

TEST_CASE("A shelf owns the covered part of a lower cap beginning at its design floor",
          "[MultiDiameter][ContactOwnership]")
{
    using namespace Slic3r;
    Model model;
    auto add = [&](TriangleMesh mesh, int material) {
        auto *part = model.add_object();
        part->add_volume(std::move(mesh))->config.set_key_value("extruder", new ConfigOptionInt(material));
        part->add_instance()->set_offset(Vec3d(60., 60., 0.));
        return part;
    };
    constexpr double floor = 5.965;
    auto *base = add(make_cube(14., 8., 6.0375), 1);
    auto leg = make_cube(4., 8., 8.);
    leg.translate(15.f, 0.f, 0.f);
    auto shelf = make_cube(9., 8., 1.);
    shelf.translate(6.f, 0.f, float(floor));
    leg.merge(shelf);
    auto *top = add(std::move(leg), 1);
    // Exercise real mixed-diameter routing without assigning the coarse nozzle to the contact.
    auto remote = make_cube(3., 3., 1.);
    remote.translate(28.f, 0.f, 0.f);
    add(std::move(remote), 2);

    auto cfg = mixed_nozzle_plate_config();

    Print print;
    print.set_status_silent();
    print.apply(model, cfg);
    REQUIRE(print.uses_multi_diameter_execution());
    print.process();
    auto source = [&](const ModelObject &part) -> const PrintObject & {
        for (const auto *object : print.objects())
            if (object->model_object()->id() == part.id()) return *object;
        throw std::logic_error("Missing test object");
    };
    const auto &lower = source(*base);
    const auto &upper = source(*top);
    REQUIRE_FALSE(lower.layers().empty());
    const double original_top = lower.layers().back()->print_z;
    REQUIRE(original_top > floor + EPSILON);
    const auto bounds = get_extents(lower.layers().back()->lslices);
    const Point exposed(bounds.min.x() + scaled<coord_t>(2.), bounds.center().y());
    const Point covered(bounds.min.x() + scaled<coord_t>(10.), bounds.center().y());
    const Point above = covered + lower.instances().front().shift - upper.instances().front().shift;

    const auto path = boost::filesystem::temp_directory_path() /
                      boost::filesystem::unique_path("k3-contact-%%%%-%%%%.gcode");
    ScopeGuard cleanup([&] { boost::system::error_code ec; boost::filesystem::remove(path, ec); });
    REQUIRE_NOTHROW(print.export_gcode(path.string(), nullptr));
    REQUIRE(boost::filesystem::file_size(path) > 0);

    auto contains_material = [](const Layer &layer, const Point &probe) {
        for (const auto *region : layer.regions())
            for (const ExPolygon &island : region->raw_slices)
                if (island.contains(probe)) return true;
        return false;
    };
    double cap_covered = 0., cap_exposed = 0., shelf_bottom = upper.layers().back()->print_z;
    for (const Layer *layer : lower.layers()) {
        if (contains_material(*layer, covered)) cap_covered = layer->print_z;
        if (contains_material(*layer, exposed)) cap_exposed = layer->print_z;
    }
    for (const Layer *layer : upper.layers())
        if (contains_material(*layer, above)) shelf_bottom = std::min(shelf_bottom, layer->bottom_z());
    CHECK(cap_covered == Approx(floor).margin(EPSILON));
    CHECK(shelf_bottom == Approx(floor).margin(EPSILON));
    CHECK(cap_exposed == Approx(original_top).margin(EPSILON));
}

namespace {
struct BrimPlate {
    Slic3r::Model model;
    Slic3r::Print print;
    std::vector<ModelWallPlan> walls;
    std::vector<SupportMergePlan> supports;
    std::vector<AdhesionObjectSource> inputs;
    PlanStamp stamp;

    Slic3r::ModelObject *add(Slic3r::TriangleMesh mesh, int filament, double x, double y)
    {
        using namespace Slic3r;
        auto *part = model.add_object();
        auto &config = part->add_volume(std::move(mesh))->config;
        for (const char *key : {"extruder", "wall_filament", "sparse_infill_filament", "solid_infill_filament"})
            config.set_key_value(key, new ConfigOptionInt(filament));
        part->add_instance()->set_offset(Vec3d(x, y, 0.));
        return part;
    }

    void slice()
    {
        using namespace Slic3r;
        auto cfg = mixed_nozzle_plate_config();
        cfg.set_key_value("filament_map_mode", new ConfigOptionEnum<FilamentMapMode>(fmmManual));
        cfg.set_key_value("brim_type", new ConfigOptionEnum<BrimType>(btOuterOnly));
        cfg.set("brim_width", 2.);
        cfg.set("brim_object_gap", 0.1);
        cfg.set("skirt_loops", 0);
        print.set_status_silent();
        print.apply(model, cfg);
        REQUIRE(print.uses_multi_diameter_execution());
        print.process();
        REQUIRE(print.objects().size() == 2);
        stamp.owner_id = print.id().id;
        stamp.revision = 1;
        walls.reserve(2);
        supports.resize(2);
        for (PrintObject *object : print.objects()) {
            auto result = build_model_wall_plan(*object, stamp);
            REQUIRE(std::holds_alternative<ModelWallPlan>(result));
            walls.push_back(std::move(std::get<ModelWallPlan>(result)));
            auto &support = supports[inputs.size()];
            support.stamp = stamp;
            support.object_id = object->id().id;
            inputs.push_back({object, &walls.back(), &support});
        }
    }

    AdhesionPlan adhesion() const
    {
        auto result = build_plate_adhesion_plan(inputs, stamp);
        if (auto *error = std::get_if<PlanError>(&result)) FAIL(error->message);
        return std::move(std::get<AdhesionPlan>(result));
    }
};

static std::vector<const Slic3r::ExtrusionPath *> brim_paths(const AdhesionTask &brim)
{
    std::vector<const Slic3r::ExtrusionEntity *> leaves;
    std::vector<const Slic3r::ExtrusionPath *> paths;
    collect_execution_entities(brim.paths, leaves);
    for (const auto *leaf : leaves) REQUIRE(collect_native_execution_paths(*leaf, paths));
    REQUIRE_FALSE(paths.empty());
    return paths;
}
}

TEST_CASE("Brim uses the actual neighboring wall width over its whole printed height",
          "[MultiDiameter][BrimClearance]")
{
    using namespace Slic3r;
    BrimPlate plate;
    auto *neighbor_model = plate.add(make_cube(8., 8., 1.), 1, 60., 60.);
    plate.add(make_cube(8., 8., 0.18), 2, 68.8, 60.);
    neighbor_model->config.set_key_value("brim_width", new ConfigOptionFloat(0.));
    plate.slice();
    const size_t n = plate.inputs.front().source->model_object()->id() == neighbor_model->id() ? 0 : 1;
    const auto *neighbor = plate.inputs[n].source, *owner = plate.inputs[1 - n].source;
    auto &adjacent = plate.walls[n];
    const auto &model_owner = plate.walls[1 - n];

    // Give the native wall the same wide bead at three physical heights.
    const auto &caps = adjacent.wall_patches();
    const auto &owner_bands = model_owner.wall_patches();
    const auto bed = std::find_if(owner_bands.begin(), owner_bands.end(), [](const auto &p) { return p.bed_contact; });
    REQUIRE(bed != owner_bands.end());
    const size_t level = GENERATE(0, 1, 2);
    CAPTURE(level, bed->band.span.top_z);
    REQUIRE(model_owner.regions[bed->region].nozzle.diameter == Approx(0.4));
    const auto patch = std::find_if(caps.begin(), caps.end(), [&](const auto &p) {
        if (level == 0) return p.bed_contact;
        if (level == 1) return !p.bed_contact && p.band.span.bottom_z < bed->band.span.top_z - EPSILON;
        return p.band.span.bottom_z >= bed->band.span.top_z - EPSILON;
    });
    REQUIRE(patch != caps.end());
    REQUIRE(adjacent.regions[patch->region].nozzle.diameter == Approx(0.2));
    auto out = std::find_if(adjacent.walls.begin(), adjacent.walls.end(),
        [&](const auto &w) { return w.patch_id == patch->id; });
    REQUIRE(out != adjacent.walls.end());
    const BoundingBox box = get_extents(patch->area);
    const coord_t x = box.max.x() - scaled<coord_t>(0.01);
    const Line native_line({x, box.center().y() - scaled<coord_t>(2.)}, {x, box.center().y() + scaled<coord_t>(2.)});
    const Flow wall_flow(0.55f, float(patch->band.span.height), 0.2f);
    ExtrusionPath wall(erExternalPerimeter, wall_flow.mm3_per_mm(), wall_flow.width(), wall_flow.height());
    wall.polyline.points = {native_line.a, native_line.b};
    out->perimeters.append(wall);

    const AdhesionPlan plan = plate.adhesion();
    REQUIRE(plan.tasks.size() == 1);
    const AdhesionTask &brim = plan.tasks.front();
    REQUIRE(brim.source_object_id == owner->id().id);
    const Point delta = owner->instances().front().shift - neighbor->instances().front().shift;
    const BoundingBox footprint = get_extents(brim.source_footprint);
    bool reaches_clear_side = false;
    double min_clearance = std::numeric_limits<double>::infinity();
    for (const ExtrusionPath *path : brim_paths(brim)) {
        const double spacing = Flow::rounded_rectangle_extrusion_spacing(path->width, path->height);
        const double minimum = std::max({0.5 * path->width, 0.5 * wall.width, 0.5 * (spacing + wall_flow.spacing())});
        for (Line line : path->polyline.lines()) {
            if (std::max(line.a.x(), line.b.x()) > footprint.max.x() + scaled<coord_t>(1.))
                reaches_clear_side = true;
            line.translate(delta);
            Point crossing;
            const double distance = line.intersection(native_line, &crossing) ? 0. : unscale<double>(std::min({
                native_line.distance_to(line.a), native_line.distance_to(line.b),
                line.distance_to(native_line.a), line.distance_to(native_line.b)}));
            min_clearance = std::min(min_clearance, distance - minimum);
        }
    }
    CAPTURE(min_clearance);
    CHECK(reaches_clear_side);
    const double gap = neighbor->config().brim_object_gap.value;
    if (level == 2) CHECK(min_clearance < gap); // The higher wall does not reserve this XY.
    else CHECK(min_clearance >= gap - EPSILON);
}

TEST_CASE("A neighboring brim respects the hole side selected on a ring",
          "[MultiDiameter][BrimClearance]")
{
    using namespace Slic3r;
    BrimPlate plate;
    const bool allow_inner_brim = GENERATE(false, true);
    CAPTURE(allow_inner_brim);
    Slic3r::Polygon outline = BoundingBox(Point::new_scale(0., 0.), Point::new_scale(30., 26.)).polygon();
    Slic3r::Polygon hole = BoundingBox(Point::new_scale(2., 2.), Point::new_scale(28., 24.)).polygon();
    hole.make_clockwise();
    const ExPolygon ring(outline, hole);
    REQUIRE(ring.is_valid());
    auto *ring_model = plate.add(TriangleMesh(slices_to_mesh({{ring}}, 0., 1., 1.)), 1, 60., 60.);
    ring_model->config.set_key_value("brim_type", new ConfigOptionEnum<BrimType>(allow_inner_brim ? btOuterAndInner : btOuterOnly));
    ring_model->config.set_key_value("brim_width", new ConfigOptionFloat(0.7));
    plate.add(make_cube(3., 4., 1.), 2, 64., 71.);
    plate.slice();
    const size_t r = plate.inputs.front().source->model_object()->id() == ring_model->id() ? 0 : 1;
    const auto *ring_object = plate.inputs[r].source, *island = plate.inputs[1 - r].source;
    const AdhesionPlan plan = plate.adhesion();
    const auto brim = std::find_if(plan.tasks.begin(), plan.tasks.end(),
        [&](const auto &task) { return task.source_object_id == island->id().id; });
    REQUIRE(brim != plan.tasks.end());

    const auto &section = ring_object->layers().front()->lslices;
    REQUIRE(section.size() == 1);
    REQUIRE(section.front().holes.size() == 1);
    const auto hole_bounds = get_extents(section.front().holes.front());
    const Point shift = island->instances().front().shift - ring_object->instances().front().shift;
    // The island straddles the native 5 mm no-inner-brim strip on the left.
    double nearest = std::numeric_limits<double>::infinity(), farthest = 0.;
    for (const auto *path : brim_paths(*brim))
        for (const Point &point : path->polyline.points) {
            const double inside = unscale<double>(point.x() + shift.x() - hole_bounds.min.x());
            nearest = std::min(nearest, inside);
            farthest = std::max(farthest, inside);
        }
    CAPTURE(nearest, farthest);
    CHECK(farthest > 5.5);
    if (allow_inner_brim) CHECK(nearest < 4.);
    else CHECK(nearest >= 5.);
}
