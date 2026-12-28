#include "libslic3r/FDM/FlushReceiver/ExportSession.hpp"

#include <catch2/catch.hpp>

#include "libslic3r/Exception.hpp"
#include "libslic3r/FDM/NoWipeTowerPrintStart.hpp"
#include "libslic3r/GCode/ToolOrdering.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::FlushReceiver;

namespace {
const std::string first_recipe = "T[next_extruder]\n; FLUSH_START\nG1 E10\n; FLUSH_END\n";
const std::string second_recipe = "T[next_extruder]\n; FLUSH_START\nG1 E20\n; FLUSH_END\n";

struct ExternalEvent {
    Print print;
    Model model;
    FullPrintConfig config;
    std::vector<EventLayer> layers;
    LayerTools tools {0.2};
    NoWipeTowerPrintStartHistory history;
    LayerPlan planned;

    ExternalEvent()
    {
        set_recipe(first_recipe);
        planned.add_transition(0.2, 0, 1, 12., 3.);
    }

    void set_recipe(const std::string& recipe)
    {
        auto dynamic_config = DynamicPrintConfig::full_print_config();
        dynamic_config.set_deserialize_strict("change_filament_gcode", recipe);
        config.apply(dynamic_config);
        print.apply(model, dynamic_config);
    }

    PrepareInput input() const
    {
        return {print, layers, tools, config, false, history, 0.2};
    }
};
}

TEST_CASE("An unfinished export event cannot be replaced by the next event",
          "[FlushReceiver][ExportSession]")
{
    ExternalEvent event;
    ExportSession session;
    const LayerPlan executable = session.prepare_event(event.input(), event.planned);
    REQUIRE(executable.transitions.size() == 1);
    const TransitionPlan& transition = executable.transitions.front();
    CHECK(transition.required_mm3 == Approx(12.));
    CHECK(transition.external_mm3 == Approx(12.));
    CHECK(transition.internal_credit_mm3 == Approx(0.));
    CHECK(transition.receivers.empty());
    REQUIRE(session.route_for(transition) == ToolchangeRoute::FullTemplateExternal);

    session.begin_toolchange(transition);
    CHECK_THROWS_AS(session.finish_event(), SlicingError);
    CHECK_THROWS_AS(session.prepare_event(event.input(), event.planned), SlicingError);

    session.complete_toolchange(transition);
    CHECK_NOTHROW(session.finish_event());
    const LayerPlan next = session.prepare_event(event.input(), event.planned);
    REQUIRE(next.transitions.size() == 1);
    CHECK_NOTHROW(session.begin_toolchange(next.transitions.front()));
    session.complete_toolchange(next.transitions.front());
    CHECK_NOTHROW(session.finish_event());
}

TEST_CASE("Export toolchanges require one start and one completion per occurrence",
          "[FlushReceiver][ExportSession]")
{
    ExternalEvent event;
    ExportSession session;
    const LayerPlan executable = session.prepare_event(event.input(), event.planned);
    REQUIRE(executable.transitions.size() == 1);
    const TransitionPlan& transition = executable.transitions.front();

    CHECK_THROWS_AS(session.complete_toolchange(transition), SlicingError);
    session.begin_toolchange(transition);
    session.complete_toolchange(transition);
    CHECK_THROWS_AS(session.begin_toolchange(transition), SlicingError);
    CHECK_THROWS_AS(session.complete_toolchange(transition), SlicingError);

    TransitionPlan repeated = transition;
    repeated.occurrence = 1;
    REQUIRE(session.route_for(repeated) == ToolchangeRoute::FullTemplateExternal);
    CHECK_NOTHROW(session.begin_toolchange(repeated));
    session.complete_toolchange(repeated);
    CHECK_NOTHROW(session.finish_event());
}

TEST_CASE("Explicit export reset permits a new export after an abandoned toolchange",
          "[FlushReceiver][ExportSession]")
{
    ExternalEvent event;
    ExportSession session;
    const LayerPlan abandoned = session.prepare_event(event.input(), event.planned);
    REQUIRE(abandoned.transitions.size() == 1);
    session.begin_toolchange(abandoned.transitions.front());
    REQUIRE_THROWS_AS(session.finish_event(), SlicingError);

    session.reset_export();
    CHECK_THROWS_AS(session.verify_recipe(), SlicingError);
    const LayerPlan restarted = session.prepare_event(event.input(), event.planned);
    REQUIRE(restarted.transitions.size() == 1);
    CHECK_NOTHROW(session.begin_toolchange(restarted.transitions.front()));
    session.complete_toolchange(restarted.transitions.front());
    CHECK_NOTHROW(session.finish_event());
}

TEST_CASE("A rejected event boundary preserves the current frozen recipe",
          "[FlushReceiver][ExportSession]")
{
    ExternalEvent event;
    ExportSession session;
    const LayerPlan executable = session.prepare_event(event.input(), event.planned);
    REQUIRE(executable.transitions.size() == 1);
    const TransitionPlan& transition = executable.transitions.front();
    session.begin_toolchange(transition);

    event.set_recipe(second_recipe);
    CHECK_THROWS_AS(session.begin_toolchange(transition), SlicingError);
    CHECK_THROWS_AS(session.prepare_event(event.input(), event.planned), SlicingError);
    CHECK(session.recipe_matches(first_recipe));
    CHECK_FALSE(session.recipe_matches(second_recipe));
    CHECK_NOTHROW(session.verify_recipe());

    session.complete_toolchange(transition);
    session.finish_event();
    const LayerPlan next = session.prepare_event(event.input(), event.planned);
    CHECK_FALSE(session.recipe_matches(first_recipe));
    CHECK(session.recipe_matches(second_recipe));
    CHECK_NOTHROW(session.verify_recipe());
    REQUIRE(next.transitions.size() == 1);
    session.begin_toolchange(next.transitions.front());
    session.complete_toolchange(next.transitions.front());
    CHECK_NOTHROW(session.finish_event());
}

TEST_CASE("Receiver preflight rejects duplicate paths but preserves independent prototype copies",
          "[FlushReceiver][ExportSession]")
{
    Model model;
    for (int tool : {1, 2}) {
        auto* item = model.add_object();
        item->add_volume(make_cube(12., 12., 2.))->config.set_key_value("extruder", new ConfigOptionInt(tool));
        item->add_instance()->set_offset(Vec3d(40. * tool, 30., 0.));
        if (tool == 1)
            item->add_instance()->set_offset(Vec3d(60., 30., 0.));
    }
    auto settings = DynamicPrintConfig::full_print_config();
    settings.set_num_filaments(2);
    for (const auto& option : std::vector<std::pair<const char*, const char*>>{
             {"prime_tower_toolchange_at_start", "1"}, {"enable_prime_tower", "0"},
             {"single_extruder_multi_material", "1"}, {"timelapse_type", "-1"},
             {"flush_into_skeleton", "1"}, {"gcode_flavor", "marlin2"}, {"print_sequence", "by layer"},
             {"filament_diameter", "1.75,1.75"}, {"nozzle_diameter", "0.4"},
             {"filament_map", "1,1"}, {"filament_map_mode", "Manual"}, {"filament_flow_ratio", "1,1"},
             {"filament_soluble", "0,0"}, {"filament_is_support", "0,0"}, {"print_flow_ratio", "1"},
             {"machine_start_gcode", ""}, {"layer_change_gcode", ""}, {"before_layer_change_gcode", ""}})
        settings.set_deserialize_strict(option.first, option.second);
    Print print;
    print.apply(model, settings);
    REQUIRE(global_eligibility(print));
    REQUIRE(print.objects().size() == 2);
    auto* object = print.get_object(size_t(0));
    REQUIRE(object->instances().size() == 2);
    // Slice the prototype so the schedule, ZAA decision and regions all
    // come from the normal preparation path before injecting a known fill.
    print.set_status_silent();
    object->slice();
    REQUIRE_FALSE(object->layers().empty());
    auto* layer = object->layers().front();
    REQUIRE_FALSE(layer->regions().empty());
    auto* region = layer->regions().front();
    ExtrusionPath path(erInternalInfill, .1, .45f, .2f);
    path.polyline.points = {Point::new_scale(0., 0.), Point::new_scale(10., 0.)};
    ExtrusionEntityCollection group;
    group.append(path);
    region->fills.append(group);
    const auto& root = dynamic_cast<const ExtrusionEntityCollection&>(*region->fills.entities.front());
    LayerTools tools(layer->print_z);
    tools.extruders = {0, 1};
    ReceiverReservation first;
    first.kind = ReceiverKind::Skeleton;
    first.object = object;
    first.source_layer = layer;
    first.source_layer_id = layer->id();
    first.region = region;
    first.entity = &root;
    first.original_extruder = tools.sparse_infill_filament(*region);
    first.expected_print_mm3 = 1.;
    first.credit_mm3 = .25;
    auto other = first;
    other.instance_id = 1;
    LayerPlan plan;
    auto& transition = plan.add_transition(layer->print_z, 0, 1, .5, 0.);
    transition.receivers = {first, first, other};
    FullPrintConfig config;
    config.apply(settings);
    const std::vector<EventLayer> layers{{layer, nullptr, object}};
    NoWipeTowerPrintStartHistory history;
    const PrepareInput input{print, layers, tools, config, false, history, layer->print_z};
    ExportSession session;
    const auto checked = session.prepare_event(input, plan);
    REQUIRE(checked.transitions.size() == 1);
    const auto& accepted = checked.transitions.front();
    REQUIRE(accepted.receivers.size() == 2);
    CHECK(accepted.receivers[0].instance_id == 0);
    CHECK(accepted.receivers[1].instance_id == 1);
    CHECK(accepted.internal_credit_mm3 == Approx(.5));
    REQUIRE(transition.receivers.size() == 3);
    for (const auto& receiver : accepted.receivers) {
        session.set_source_context({object, receiver.instance_id});
        CHECK(session.withhold_normal(layer, root.entities.front()));
    }

    // A shortfall after removing an alias must release both copies, including
    // descendants that can be dispatched separately by the normal infill pass.
    session.reset_export();
    transition.required_mm3 = .75;
    const auto refunded = session.prepare_event(input, plan);
    REQUIRE(refunded.transitions.size() == 1);
    CHECK(refunded.transitions.front().receivers.empty());
    CHECK(refunded.transitions.front().external_mm3 == Approx(.75));
    for (const auto& receiver : accepted.receivers) {
        session.set_source_context({object, receiver.instance_id});
        CHECK_FALSE(session.withhold_normal(layer, root.entities.front()));
    }
}
