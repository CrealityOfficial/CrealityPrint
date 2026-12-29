#include <catch2/catch.hpp>

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/FDM/FlushReceiver/Motion.hpp"
#include "libslic3r/FDM/FlushReceiver/Plan.hpp"
#include "libslic3r/FDM/FlushReceiver/Program.hpp"
#include "libslic3r/FDM/FlushReceiver/Support.hpp"
#include "libslic3r/Fill/Fill.hpp"
#include "libslic3r/Flow.hpp"
#include "libslic3r/GCode/ToolOrdering.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/support_new/SupportCommon.hpp"

#include <boost/filesystem.hpp>
#include <algorithm>
#include <cmath>
#include <iomanip>
#include <fstream>
#include <memory>
#include <limits>
#include <set>
#include <sstream>

using namespace Slic3r;
using namespace Slic3r::FlushReceiver;

namespace {
using Source = SupportFlushPathSource;

DynamicPrintConfig ordinary_planning_config(bool hollow, unsigned walls, bool interface_guard)
{
    auto config = DynamicPrintConfig::full_print_config();
    config.set_num_filaments(2);
    config.set_deserialize_strict("prime_tower_toolchange_at_start", "1");
    const std::pair<const char*, const char*> values[] = {
        {"enable_prime_tower", "0"}, {"flush_into_solid_skeleton", "0"},
        {"single_extruder_multi_material", "1"}, {"multicolor_method", "0"},
        {"nozzle_diameter", "0.4"}, {"filament_diameter", "1.75,1.75"},
        {"filament_map", "1,1"}, {"filament_map_2", "0,0"}, {"filament_map_mode", "Manual"},
        {"filament_type", "PLA;PLA"}, {"filament_soluble", "0,0"}, {"filament_is_support", "0,0"},
        {"filament_flow_ratio", "1,1"}, {"print_flow_ratio", "1"},
        {"nozzle_temperature", "210,210"}, {"nozzle_temperature_initial_layer", "210,210"},
        {"printer_model", "OrdinaryProgramPlanningTest"}, {"gcode_flavor", "marlin2"},
        {"print_sequence", "by layer"}, {"exclude_object", "0"},
        {"timelapse_type", "-1"}, {"time_lapse_gcode", ""},
        {"layer_height", "0.2"}, {"initial_layer_print_height", "0.2"},
        {"sparse_infill_density", "0%"}, {"top_shell_layers", "2"}, {"bottom_shell_layers", "2"},
        {"flush_into_objects", "0"}, {"flush_into_infill", "0"},
        {"flush_into_support", "1"}, {"flush_into_skeleton", "0"},
        {"enable_support", "1"}, {"support_type", "normal(auto)"}, {"support_style", "grid"},
        {"support_filament", "0"}, {"support_interface_filament", interface_guard ? "1" : "0"},
        {"support_interface_not_for_body", interface_guard ? "1" : "0"},
        {"support_interface_top_layers", "2"}, {"support_interface_bottom_layers", "2"},
        {"support_top_z_distance", "0.2"}, {"support_bottom_z_distance", "0.2"},
        {"independent_support_layer_height", "0"}, {"support_base_pattern", hollow ? "hollow" : "rectilinear"},
        {"support_base_pattern_spacing", "2"}, {"support_threshold_angle", "45"},
        {"support_critical_regions_only", "0"}, {"tree_support_wall_count", walls == 0 ? "0" : walls == 2 ? "2" : "1"},
        {"raft_layers", "0"}, {"brim_type", "no_brim"}, {"skirt_loops", "0"},
        {"enable_arc_fitting", "0"}, {"wipe", "0"}, {"retraction_length", "0"},
        {"retract_length_toolchange", "0"}, {"z_hop", "0"},
        {"flush_volumes_matrix", "0,5,5,0"}, {"flush_multiplier", "1"},
        {"transmittance_matrix", "0,0.8,0.8,0"},
        {"machine_start_gcode", "G90\nM82\nG92 E0\n"}, {"machine_end_gcode", "M400\n"},
        {"before_layer_change_gcode", "; ordinary program planning\n"}, {"layer_change_gcode", ""},
        {"change_filament_gcode", "T[next_extruder]\nM83\n; FLUSH_START\nG1 E[flush_length] F200\n; FLUSH_END\nG90\nM82\nG92 E0\n"}
    };
    for (const auto& value : values)
        config.set_deserialize_strict(value.first, value.second);
    return config;
}

Polygon rectangle(double x1, double y1, double x2, double y2)
{
    return Polygon(Points{Point::new_scale(x1, y1), Point::new_scale(x2, y1),
        Point::new_scale(x2, y2), Point::new_scale(x1, y2)});
}

// Real native support generation with controlled source domains avoids a
// platform-dependent overhang detector choosing the critical hole/guard case.
// Model paths are generated normally, so ToolOrdering has two real physical
// tools and canonical model events. We neither hand-tag nor invent program
// membership: the active ordinary producer records it AFTER native modulation.
struct OrdinaryPlanningFixture {
    Model model;
    Print print;
    PrintObject* object = nullptr;
    SupportLayerPtrs output;
    std::vector<std::unique_ptr<SupportGeneratorLayer>> storage;
    SupportGeneratorLayersPtr raft, bottom, top, base, interfaces, base_interfaces;

    explicit OrdinaryPlanningFixture(bool hollow = false, unsigned walls = 1, bool guard = false, double guard_x = 30.,
        bool capture = true, bool share_interface_tool = false, bool mixed_base_interface = false,
        bool connected_body = false, bool unknown_transition = false)
    {
        const auto resources = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources";
        REQUIRE(boost::filesystem::is_directory(resources));
        set_resources_dir(resources.string());
        auto* first = model.add_object();
        first->add_volume(make_cube(20., 20., 1.2))->config.set_key_value("extruder", new ConfigOptionInt(1));
        first->add_instance()->set_offset(Vec3d(30., 30., 0.));
        first->add_instance()->set_offset(Vec3d(65., 30., 0.));
        auto* second = model.add_object();
        second->add_volume(make_cube(10., 10., 1.2))->config.set_key_value("extruder", new ConfigOptionInt(2));
        second->add_instance()->set_offset(Vec3d(110., 30., 0.));
        auto config = ordinary_planning_config(hollow, walls, guard);
        if (share_interface_tool) config.set_deserialize_strict("support_interface_not_for_body", "0");
        print.apply(model, config);
        print.set_status_silent();
        print.process();
        REQUIRE(allocation_eligibility(print));
        REQUIRE(print.objects().size() == 2);
        object = print.get_object(size_t(0));
        REQUIRE(object->instances().size() == 2);
        REQUIRE(object->support_layer_count() == 0);
        // A real annular island and a separate solid island force multiple
        // native contours/roots. Holes stay in the generator's domain.
        Polygon hole = rectangle(4., 4., 8., 8.);
        hole.reverse();
        Polygons domains{rectangle(0., 0., 12., 12.), hole, rectangle(16., 0., 24., 8.)};
        if (connected_body)
            domains = {Polygon(Points{Point::new_scale(0., 0.), Point::new_scale(24., 0.),
                Point::new_scale(24., 8.), Point::new_scale(12., 8.),
                Point::new_scale(12., 12.), Point::new_scale(0., 12.)}), hole};
        for (double z : {0.2, 0.4, 0.6, 0.8}) {
            const int index = int(output.size());
            output.push_back(object->add_support_layer(index, index, 0.2, z));
            add(base, sltBase, z, domains);
            if (guard && index > 0)
                add(interfaces, sltTopInterface, z, {rectangle(guard_x, 0., guard_x + 8., 8.)});
            if (mixed_base_interface && index == 2) {
                add(base_interfaces, sltBase, z, {rectangle(guard_x, 0., guard_x + 8., 8.)});
                base_interfaces.back()->flush_source_mixed = unknown_transition;
            }
        }
        SupportParameters parameters(*object);
        generate_support_toolpaths(*object, output, object->config(), parameters, object->slicing_parameters(),
            raft, bottom, top, base, interfaces, base_interfaces);
        // There are no further post-processing mutations in this controlled
        // source fixture. Capture the final native generator output once.
        if (!capture) return;
        const bool captured = capture_native_ordinary_support_programs(*object);
        if (walls > 0) {
            REQUIRE(captured);
            REQUIRE_FALSE(collect_ordinary_support_receiver_programs(*object, *output[1]).empty());
        }
    }

    void add(SupportGeneratorLayersPtr& bucket, SupporLayerType type, double z, Polygons domains)
    {
        auto source = std::make_unique<SupportGeneratorLayer>();
        source->layer_type = type;
        source->print_z = z;
        source->bottom_z = z - 0.2;
        source->height = 0.2;
        source->polygons = std::move(domains);
        bucket.push_back(source.get());
        storage.push_back(std::move(source));
    }

    ToolOrdering ordering() const
    {
        ToolOrdering result(print, static_cast<unsigned>(-1), false);
        // An explicit valid frozen 0->1 event order tests cross-layer changes,
        // two independent copies, and interface deadlines without relying on
        // matrix-cost ties to choose one of two equally cheap orders.
        for (auto& tools : result.layer_tools()) {
            REQUIRE(tools.has_object);
            REQUIRE(tools.has_extruder(0));
            REQUIRE(tools.has_extruder(1));
            tools.extruders = {0, 1};
        }
        plan_receivers(print, result);
        return result;
    }
};

std::string source_geometry(const PrintObject& object)
{
    std::ostringstream text;
    text << std::setprecision(17);
    for (const auto* layer : object.support_layers()) {
        text << layer->print_z << ':' << layer->support_fills.total_volume() << ':';
        for (size_t index = 0; index < layer->support_fills.size(); ++index) {
            const auto* root = layer->support_fills.entities[index];
            text << int(layer->support_fills.support_flush_source(index)) << ':' << root << ':';
            Polylines lines;
            root->collect_polylines(lines);
            for (const auto& line : lines)
                for (const auto& point : line.points)
                    text << point.x() << ',' << point.y() << ';';
        }
    }
    return text.str();
}

std::string plan_signature(const LayerPlan& plan)
{
    std::ostringstream text;
    text << std::setprecision(17);
    for (const auto& transition : plan.transitions) {
        text << transition.print_z << ':' << transition.old_filament_id << ':' << transition.new_filament_id
             << ':' << transition.occurrence << ':' << transition.required_mm3 << ':'
             << transition.external_mm3 << ':' << transition.internal_credit_mm3 << ':';
        double assigned = 0.;
        for (const auto& receiver : transition.receivers) {
            text << int(receiver.support_source) << ':' << receiver.instance_id << ':'
                 << receiver.support_program_id << ':' << receiver.support_program_fingerprint << ':';
            assigned += receiver.credit_mm3;
            for (const auto& member : receiver.support_members)
                text << member.root_index << ':' << member.expected_print_mm3 << ':'
                     << member.available_credit_mm3 << ':' << member.credit_mm3 << ':';
        }
        CHECK(assigned == Approx(transition.internal_credit_mm3).margin(1e-8));
        CHECK(transition.external_mm3 + assigned == Approx(transition.required_mm3).margin(1e-8));
    }
    return text.str();
}

const LayerTools* event_at(const ToolOrdering& ordering, double z)
{
    for (const auto& tools : ordering)
        if (std::abs(tools.print_z - z) <= EPSILON)
            return &tools;
    return nullptr;
}

ExtrusionPath* first_path(ExtrusionEntity& entity)
{
    if (auto* path = dynamic_cast<ExtrusionPath*>(&entity)) return path;
    if (auto* loop = dynamic_cast<ExtrusionLoop*>(&entity)) return loop->paths.empty() ? nullptr : &loop->paths.front();
    if (auto* multi = dynamic_cast<ExtrusionMultiPath*>(&entity)) return multi->paths.empty() ? nullptr : &multi->paths.front();
    if (auto* group = dynamic_cast<ExtrusionEntityCollection*>(&entity))
        for (auto* child : group->entities)
            if (child != nullptr)
                if (auto* path = first_path(*child)) return path;
    return nullptr;
}

size_t program_count(const ToolOrdering& ordering)
{
    size_t count = 0;
    for (const auto& tools : ordering)
        for (const auto& transition : tools.wiping_extrusions().flush_receiver_plan().transitions)
            for (const auto& receiver : transition.receivers)
                if (receiver.support_source == SupportReceiverSource::OrdinaryShellProgram) ++count;
    return count;
}
} // namespace

TEST_CASE("Ordinary native hollow and filled shell programs reserve every physical member once",
          "[OrdinarySupportProgram][Planning]")
{
    const bool hollow = GENERATE(true, false);
    OrdinaryPlanningFixture fixture(hollow, hollow ? 2 : 1);
    const auto native = source_geometry(*fixture.object);
    const auto ordering = fixture.ordering();
    REQUIRE(program_count(ordering) > 0);
    std::set<size_t> seen_copies;
    bool saw_unassigned_credit = false;
    for (const auto& tools : ordering) {
        std::set<ReceiverKey> used;
        const auto& plan = tools.wiping_extrusions().flush_receiver_plan();
        plan_signature(plan);
        for (const auto& transition : plan.transitions)
            for (const auto& receiver : transition.receivers) {
                REQUIRE(receiver.support_source == SupportReceiverSource::OrdinaryShellProgram);
                REQUIRE(validate_ordinary_support_reservation(fixture.print, tools, receiver, transition.new_filament_id));
                const auto* program = ordinary_support_program(*receiver.support_layer,
                    receiver.support_program_id, receiver.source_generation);
                REQUIRE(program != nullptr);
                REQUIRE_FALSE(program->members.empty());
                REQUIRE(receiver.support_members.size() == program->members.size());
                REQUIRE(receiver.source_entity_index == program->members.front().root_index);
                seen_copies.insert(receiver.instance_id);
                double printed = 0., credit = 0.;
                for (size_t index = 0; index < receiver.support_members.size(); ++index) {
                    const auto& member = receiver.support_members[index];
                    const auto& native_member = program->members[index];
                    CHECK(member.root_index == native_member.root_index);
                    CHECK(member.entity == native_member.entity);
                    CHECK_FALSE(member.is_wall); // BodyShell can include its associated infill.
                    CHECK(member.available_credit_mm3 > 0.);
                    CHECK(member.credit_mm3 >= 0.);
                    CHECK(member.credit_mm3 <= member.available_credit_mm3);
                    printed += member.expected_print_mm3;
                    credit += member.credit_mm3;
                    saw_unassigned_credit = saw_unassigned_credit || member.credit_mm3 < member.available_credit_mm3;
                }
                for (const auto& key : receiver.physical_keys())
                    CHECK(used.insert(key).second);
                CHECK(printed == Approx(receiver.expected_print_mm3).margin(1e-8));
                CHECK(credit == Approx(receiver.credit_mm3).margin(1e-8));
            }
    }
    CHECK((seen_copies == std::set<size_t>{0, 1}));
    CHECK(saw_unassigned_credit);
    CHECK(source_geometry(*fixture.object) == native);
}

TEST_CASE("Ordinary program density oracle and executable allocation share the exact native budget",
          "[OrdinarySupportProgram][DensityOracle]")
{
    OrdinaryPlanningFixture fixture;
    const auto native = source_geometry(*fixture.object);
    const auto ordering = fixture.ordering();
    const auto contexts = density_planning_layers(fixture.print, ordering);
    REQUIRE_FALSE(contexts.empty());
    size_t checked = 0;
    for (const auto& context : contexts) {
        const auto* tools = event_at(ordering, context.print_z());
        REQUIRE(tools != nullptr);
        const auto& actual = tools->wiping_extrusions().flush_receiver_plan();
        CHECK(context.model_regions().empty()); // Configured sparse zero creates no model capacity.
        CHECK(plan_signature(context.evaluate_current_model()) == plan_signature(actual));
        CHECK(plan_signature(context.evaluate({})) == plan_signature(actual));
        if (!actual.transitions.empty()) ++checked;
    }
    CHECK(checked > 0);
    CHECK(source_geometry(*fixture.object) == native);
}

TEST_CASE("Ordinary program identity damage cannot degrade into individually reusable shell roots",
          "[OrdinarySupportProgram][Identity]")
{
    OrdinaryPlanningFixture fixture;
    auto before = fixture.ordering();
    REQUIRE(program_count(before) > 0);
    auto& layer = *fixture.output[1];
    const auto* program = ordinary_support_program(layer, 1);
    REQUIRE(program != nullptr);
    const size_t root = program->members.front().root_index;
    const int damage = GENERATE(0, 1, 2);
    INFO("damage=" << damage << " affected source Z=" << layer.print_z);
    if (damage == 0)
        layer.ordinary_receiver_metadata->programs.front().members.pop_back();
    else if (damage == 1)
        layer.support_fills.set_support_flush_source(root, root + 1, Source::Unknown);
    else {
        auto* path = first_path(*layer.support_fills.entities[root]);
        REQUIRE(path != nullptr);
        path->width += 0.05f;
    }
    CHECK_FALSE(capture_native_ordinary_support_programs(*fixture.object));
    const auto after = fixture.ordering();
    size_t identity_checks = 0, affected_before = 0, unaffected_after = 0, independent_on_layer = 0;
    for (const auto& tools : after) {
        const auto& plan = tools.wiping_extrusions().flush_receiver_plan();
        const auto* original_event = event_at(before, tools.print_z);
        REQUIRE(original_event != nullptr);
        const auto& original = original_event->wiping_extrusions().flush_receiver_plan();
        identity_checks += plan.qualification_audit.count(QualificationReason::OrdinaryProgramIdentity);
        for (const auto& transition : original.transitions)
            for (const auto& receiver : transition.receivers)
                if (receiver.source_layer == &layer && receiver.support_program_id == program->program_id) ++affected_before;
        // Truncating a derived recipe invalidates THAT complete cohort, not
        // another component's unchanged native roots and complete recipe. Changing
        // an actual source tag/geometry instead breaks the shared native-stack
        // seal, so all cohorts from this source epoch must lose their credit.
        if (damage == 0) {
            if (std::abs(tools.print_z - layer.print_z) > EPSILON)
                CHECK(plan_signature(plan) == plan_signature(original));
            std::set<ReceiverKey> used;
            for (const auto& transition : plan.transitions)
                for (const auto& receiver : transition.receivers) {
                    if (receiver.source_layer == &layer) {
                        CHECK(receiver.support_program_id != program->program_id);
                        ++independent_on_layer;
                    }
                    REQUIRE(receiver.support_source == SupportReceiverSource::OrdinaryShellProgram);
                    for (const auto& key : receiver.physical_keys()) CHECK(used.insert(key).second);
                    REQUIRE(validate_ordinary_support_reservation(fixture.print, tools, receiver, transition.new_filament_id));
                    ++unaffected_after;
                }
        } else {
            for (const auto& transition : plan.transitions) {
                CHECK(transition.receivers.empty());
                CHECK(transition.internal_credit_mm3 == 0.);
                CHECK(transition.external_mm3 == Approx(transition.required_mm3));
            }
        }
    }
    REQUIRE(affected_before > 0);
    if (damage == 0) {
        CHECK_FALSE(validate_ordinary_support_program(*fixture.object, layer, program->program_id,
            program->source_generation, program->geometry_fingerprint));
        REQUIRE(unaffected_after > 0);
        REQUIRE(independent_on_layer > 0);
    } else {
        CHECK(identity_checks > 0);
        CHECK(program_count(after) == 0);
    }
}

TEST_CASE("Independent ordinary support remains available after a distant interface",
          "[OrdinarySupportProgram][ToolWindow][OrdinaryLocalDependency]")
{
    const unsigned walls = GENERATE(0u, 1u, 2u);
    OrdinaryPlanningFixture fixture(false, walls, true);
    const auto native = source_geometry(*fixture.object);
    const auto ordering = fixture.ordering();
    const auto* tools = event_at(ordering, .4);
    REQUIRE(tools != nullptr);
    const auto& plan = tools->wiping_extrusions().flush_receiver_plan();
    const auto* transition = plan.find(0, 1, 0);
    REQUIRE(transition != nullptr);
    REQUIRE(fixture.output[1]->support_fills.has_support_flush_source(Source::Interface));
    // The native interface [30,38] is independent of both body domains
    // [0,12] and [16,24]. T0 must not close their later T1 window.
    REQUIRE_FALSE(transition->receivers.empty());
    CHECK(transition->internal_credit_mm3 == Approx(transition->required_mm3));
    CHECK(transition->external_mm3 == Approx(0.));
    for (const auto& receiver : transition->receivers) {
        CHECK(receiver.kind == ReceiverKind::SupportBody);
        if (walls > 0) {
            CHECK(receiver.support_source == SupportReceiverSource::OrdinaryShellProgram);
            CHECK(validate_ordinary_support_reservation(fixture.print, *tools, receiver, 1));
        } else {
            CHECK(receiver.support_source == SupportReceiverSource::Ordinary);
            CHECK(validate_ordinary_support_window(fixture.print, *tools, receiver, 1));
        }
        CHECK(receiver.support_dependency_generation != 0);
    }
    for (const auto& context : density_planning_layers(fixture.print, ordering)) {
        if (std::abs(context.print_z() - .4) > EPSILON) continue;
        CHECK(plan_signature(context.evaluate_current_model()) == plan_signature(plan));
    }
    CHECK(source_geometry(*fixture.object) == native);
}

TEST_CASE("Ordinary shell programs localize interface protection to dependent regions",
          "[OrdinarySupportProgram][OrdinaryLocalDependency][SupportInterfaceNeighborhood]")
{
    const unsigned walls = GENERATE(0u, 1u, 2u);
    const double guard_x = GENERATE(12., 24., 24.5);
    OrdinaryPlanningFixture fixture(false, walls, true, guard_x);
    const auto native = source_geometry(*fixture.object);
    const auto ordering = fixture.ordering();
    const auto* tools = event_at(ordering, .4);
    REQUIRE(tools != nullptr);
    const auto* transition = tools->wiping_extrusions().flush_receiver_plan().find(0, 1, 0);
    REQUIRE(transition != nullptr);
    if (guard_x == 12.) {
        // [12,20] touches the first body and overlaps the second.
        CHECK(transition->receivers.empty());
        CHECK(transition->external_mm3 == Approx(transition->required_mm3));
    } else {
        // [24,32] touches only the second; [24.5,32.5] lies in its
        // neighborhood. The first region's sheath and infill stay available.
        REQUIRE_FALSE(transition->receivers.empty());
        for (const auto& receiver : transition->receivers) {
            Polylines paths;
            if (walls > 0) {
                REQUIRE(receiver.support_source == SupportReceiverSource::OrdinaryShellProgram);
                REQUIRE(validate_ordinary_support_reservation(fixture.print, *tools, receiver, 1));
                for (const auto& member : receiver.support_members)
                    member.entity->collect_polylines(paths);
            } else {
                receiver.entity->collect_polylines(paths);
            }
            for (const auto& path : paths)
                for (const auto& point : path.points) CHECK(point.x() < scale_(12.));
        }
        CHECK(transition->external_mm3 == Approx(0.));
    }
    for (const auto& context : density_planning_layers(fixture.print, ordering))
        if (std::abs(context.print_z() - .4) <= EPSILON)
            CHECK(plan_signature(context.evaluate_current_model()) ==
                plan_signature(tools->wiping_extrusions().flush_receiver_plan()));
    CHECK(source_geometry(*fixture.object) == native);
}

TEST_CASE("Ordinary transition batches protect only dependent complete body components",
          "[OrdinarySupportProgram][OrdinaryTransitionLocalProtection]")
{
    const unsigned walls = GENERATE(1u, 2u);
    const double guard_x = GENERATE(30., 24.5, 12.);
    const bool connected = GENERATE(false, true);
    OrdinaryPlanningFixture fixture(false, walls, false, guard_x, true, false, true, connected);
    const auto native = source_geometry(*fixture.object);
    const auto& layer = *fixture.output[2];
    REQUIRE(layer.ordinary_receiver_metadata != nullptr);
    REQUIRE(layer.ordinary_receiver_metadata->excluded_producer_roots.empty());
    const auto* dependencies = ordinary_support_dependencies(*fixture.object, layer);
    REQUIRE(dependencies != nullptr);
    REQUIRE(dependencies->region_scoped);
    const auto ordering = fixture.ordering();
    const auto* tools = event_at(ordering, layer.print_z);
    REQUIRE(tools != nullptr);
    const auto* transition = tools->wiping_extrusions().flush_receiver_plan().find(0, 1, 0);
    REQUIRE(transition != nullptr);
    if (guard_x == 12. || (connected && guard_x == 24.5)) {
        CHECK(transition->receivers.empty());
        CHECK(transition->external_mm3 == Approx(transition->required_mm3));
    } else {
        REQUIRE_FALSE(transition->receivers.empty());
        for (const auto& receiver : transition->receivers) {
            REQUIRE(receiver.support_source == SupportReceiverSource::OrdinaryShellProgram);
            REQUIRE(validate_ordinary_support_reservation(fixture.print, *tools, receiver, 1));
            for (const auto& member : receiver.support_members) {
                REQUIRE(member.entity->role() == erSupportMaterial);
                if (guard_x == 24.5) {
                    Polylines paths;
                    member.entity->collect_polylines(paths);
                    for (const auto& path : paths)
                        for (const auto& point : path.points) CHECK(point.x() < scale_(12.));
                }
            }
        }
        CHECK(transition->external_mm3 == Approx(0.));
    }
    CHECK(source_geometry(*fixture.object) == native);
}

TEST_CASE("Ordinary transition admission requires complete local ownership",
          "[OrdinarySupportProgram][OrdinaryTransitionLocalProtection][Identity]")
{
    const unsigned walls = GENERATE(1u, 2u);
    const bool ordered = GENERATE(false, true);
    OrdinaryPlanningFixture fixture(false, walls, false, 30., false, false, true);
    auto& layer = *fixture.output[2];
    REQUIRE_FALSE(layer.ordinary_receiver_metadata->ordinary_transition_roots.empty());
    if (ordered) layer.support_fills.no_sort = true;
    else layer.ordinary_receiver_metadata->dependency_domains.front().roots.pop_back();
    CHECK(capture_native_ordinary_support_programs(*fixture.object) == !ordered);
    const auto* dependencies = ordinary_support_dependencies(*fixture.object, layer);
    if (ordered) CHECK(dependencies == nullptr);
    else {
        REQUIRE(dependencies != nullptr);
        CHECK_FALSE(dependencies->region_scoped);
    }
    CHECK(collect_ordinary_support_receiver_programs(*fixture.object, layer).empty());
    const auto ordering = fixture.ordering();
    const auto* tools = event_at(ordering, layer.print_z);
    REQUIRE(tools != nullptr);
    const auto& plan = tools->wiping_extrusions().flush_receiver_plan();
    REQUIRE_FALSE(plan.transitions.empty());
    for (const auto& transition : plan.transitions) {
        CHECK(transition.receivers.empty());
        CHECK(transition.external_mm3 == Approx(transition.required_mm3));
    }
}

TEST_CASE("Ordinary transition reservations bind guards and their immutable ownership",
          "[OrdinarySupportProgram][OrdinaryTransitionLocalProtection][Identity]")
{
    const int damage = GENERATE(0, 1, 2, 3, 4);
    OrdinaryPlanningFixture fixture(false, 1, false, 30., true, false, true);
    auto& layer = *fixture.output[2];
    auto& metadata = *layer.ordinary_receiver_metadata;
    REQUIRE_FALSE(metadata.ordinary_transition_roots.empty());
    const auto ordering = fixture.ordering();
    const auto* tools = event_at(ordering, layer.print_z);
    REQUIRE(tools != nullptr);
    const auto* transition = tools->wiping_extrusions().flush_receiver_plan().find(0, 1, 0);
    REQUIRE(transition != nullptr);
    REQUIRE_FALSE(transition->receivers.empty());
    const auto& receiver = transition->receivers.front();
    REQUIRE(validate_ordinary_support_reservation(fixture.print, *tools, receiver, 1));
    const auto* guard = metadata.ordinary_transition_roots.front();
    if (damage == 0) metadata.ordinary_transition_roots.clear();
    else if (damage == 1) metadata.ordinary_transition_roots.push_back(guard);
    else if (damage == 2) metadata.ordinary_transition_roots.front() = metadata.producer_roots.front();
    else if (damage == 3) {
        auto* path = first_path(*const_cast<ExtrusionEntity*>(guard));
        REQUIRE(path != nullptr);
        path->width += .01f;
    } else {
        const auto index = std::find(layer.support_fills.entities.begin(), layer.support_fills.entities.end(), guard) -
            layer.support_fills.entities.begin();
        layer.support_fills.set_support_flush_source(index, index + 1, Source::BodyInfill);
    }
    CHECK_FALSE(validate_ordinary_support_reservation(fixture.print, *tools, receiver, 1));
    CHECK_FALSE(validate_receiver_partitions(fixture.print, *tools, tools->wiping_extrusions().flush_receiver_plan()));
    CHECK_FALSE(capture_native_ordinary_support_programs(*fixture.object));
}

TEST_CASE("Connected or shared-root ordinary regions retain one protected shell program",
          "[OrdinarySupportProgram][OrdinaryLocalDependency][SupportInterfaceNeighborhood]")
{
    const unsigned walls = GENERATE(1u, 2u);
    const bool shared_root = GENERATE(false, true);
    OrdinaryPlanningFixture fixture(false, walls, true, 24.5, false, false, false, !shared_root);
    auto& layer = *fixture.output[1];
    if (shared_root) {
        // Model a producer keeping paths from two disjoint nominal domains in
        // one ordered root. Other roots remain in each domain, so admitting
        // either side independently would break the shared-root dependency.
        auto& fills = layer.support_fills;
        std::vector<std::size_t> left, right;
        for (std::size_t i = 0; i < fills.size(); ++i)
            if (fills.support_flush_source(i) == Source::BodyShell)
                (fills.entities[i]->first_point().x() < scale_(12.) ? left : right).push_back(i);
        REQUIRE(left.size() > 1);
        REQUIRE(right.size() > 1);
        const auto first = std::min(left.front(), right.front());
        const auto last = std::max(left.front(), right.front());
        const auto* old_first = fills.entities[first];
        const auto* old_last = fills.entities[last];
        const double volume = fills.total_volume();
        ExtrusionEntityCollection shared;
        shared.no_sort = true;
        shared.append(*old_first, Source::BodyShell);
        shared.append(*old_last, Source::BodyShell);
        fills.replace(first, shared);
        fills.set_support_flush_source(first, first + 1, Source::BodyShell);
        const auto* replacement = fills.entities[first];
        const auto rebind = [&](auto& roots) {
            std::replace(roots.begin(), roots.end(), old_first, replacement);
            roots.erase(std::remove(roots.begin(), roots.end(), old_last), roots.end());
        };
        auto& metadata = *layer.ordinary_receiver_metadata;
        rebind(metadata.producer_roots);
        for (auto& domain : metadata.dependency_domains) rebind(domain.roots);
        fills.remove(last);
        CHECK(fills.total_volume() == Approx(volume));
    }
    const auto native = source_geometry(*fixture.object);
    REQUIRE(capture_native_ordinary_support_programs(*fixture.object));
    const auto* dependencies = ordinary_support_dependencies(*fixture.object, layer);
    REQUIRE(dependencies != nullptr);
    REQUIRE(dependencies->region_scoped);
    const auto programs = collect_ordinary_support_receiver_programs(*fixture.object, layer);
    REQUIRE(programs.size() == 1);
    std::set<std::size_t> members;
    for (const auto& member : programs.front()->members) REQUIRE(members.insert(member.root_index).second);
    for (std::size_t i = 0; i < layer.support_fills.size(); ++i)
        CHECK((members.count(i) == 1) == (layer.support_fills.support_flush_source(i) == Source::BodyShell));
    const auto ordering = fixture.ordering();
    const auto* tools = event_at(ordering, .4);
    REQUIRE(tools != nullptr);
    const auto* transition = tools->wiping_extrusions().flush_receiver_plan().find(0, 1, 0);
    REQUIRE(transition != nullptr);
    CHECK(transition->receivers.empty());
    CHECK(transition->external_mm3 == Approx(transition->required_mm3));
    CHECK(source_geometry(*fixture.object) == native);
}

TEST_CASE("Incomplete or ordered ordinary ownership retains the global interface guard",
          "[OrdinarySupportProgram][OrdinaryLocalDependency]")
{
    const unsigned walls = GENERATE(0u, 1u, 2u);
    const bool ordered = GENERATE(false, true);
    OrdinaryPlanningFixture fixture(false, walls, true, 30., false);
    for (auto* layer : fixture.output)
        if (layer->ordinary_receiver_metadata) {
            if (ordered) layer->support_fills.no_sort = true;
            else layer->ordinary_receiver_metadata->dependency_domains.front().roots.pop_back();
        }
    CHECK(capture_native_ordinary_support_programs(*fixture.object) == !ordered);
    const auto* dependencies = ordinary_support_dependencies(*fixture.object, *fixture.output[1]);
    if (ordered) {
        REQUIRE(dependencies == nullptr);
        REQUIRE(collect_ordinary_support_receiver_programs(*fixture.object, *fixture.output[1]).empty());
    } else {
        REQUIRE(dependencies != nullptr);
        CHECK_FALSE(dependencies->region_scoped);
        if (walls > 0)
            REQUIRE(collect_ordinary_support_receiver_programs(*fixture.object, *fixture.output[1]).size() == 1);
    }
    const auto ordering = fixture.ordering();
    const auto* tools = event_at(ordering, .4);
    REQUIRE(tools != nullptr);
    const auto* transition = tools->wiping_extrusions().flush_receiver_plan().find(0, 1, 0);
    REQUIRE(transition != nullptr);
    CHECK(transition->receivers.empty());
    CHECK(transition->external_mm3 == Approx(transition->required_mm3));
}

TEST_CASE("Local ordinary reservations reject stale guards domains and generation",
          "[OrdinarySupportProgram][OrdinaryLocalDependency]")
{
    const unsigned walls = GENERATE(0u, 1u, 2u);
    const unsigned damage = GENERATE(0u, 1u, 2u, 3u, 4u, 5u, 6u);
    OrdinaryPlanningFixture fixture(false, walls, true);
    const auto ordering = fixture.ordering();
    const auto* tools = event_at(ordering, .4);
    REQUIRE(tools != nullptr);
    const auto* transition = tools->wiping_extrusions().flush_receiver_plan().find(0, 1, 0);
    REQUIRE(transition != nullptr);
    REQUIRE_FALSE(transition->receivers.empty());
    auto receiver = transition->receivers.front();
    const auto valid = [&] {
        return walls ? validate_ordinary_support_reservation(fixture.print, *tools, receiver, 1) :
            validate_ordinary_support_window(fixture.print, *tools, receiver, 1);
    };
    REQUIRE(valid());
    REQUIRE(validate_receiver_partitions(fixture.print, *tools, tools->wiping_extrusions().flush_receiver_plan()));
    auto& layer = *fixture.output[1];
    if (damage == 0) ++receiver.support_dependency_generation;
    else if (damage == 1 || damage == 2) {
        auto changed = std::make_shared<std::vector<NativeSupportDependencyDomain>>(
            *layer.ordinary_receiver_metadata->frozen_dependency_domains);
        if (damage == 1) changed->front().regions.front().contour.points.front().x() += scale_(1.);
        else changed->front().roots.clear();
        layer.ordinary_receiver_metadata->frozen_dependency_domains = changed;
    }
    else if (damage == 3) layer.ordinary_receiver_metadata.reset();
    else if (damage == 5) receiver.support_dependency_generation = 0; // Cannot strip the local proof.
    else if (damage == 6) const_cast<PrintObjectConfig&>(fixture.object->config()).set_deserialize_strict("support_line_width", "0.6");
    else {
        bool changed = false;
        for (std::size_t i = 0; i < layer.support_fills.size(); ++i)
            if (layer.support_fills.support_flush_source(i) == Source::Interface) {
                auto* path = first_path(*layer.support_fills.entities[i]);
                REQUIRE(path != nullptr);
                path->width += .01f;
                changed = true;
                break;
            }
        REQUIRE(changed);
    }
    CHECK_FALSE(valid());
    auto stale_plan = tools->wiping_extrusions().flush_receiver_plan();
    for (auto& change : stale_plan.transitions)
        if (change.old_filament_id == 0 && change.new_filament_id == 1 && change.occurrence == 0)
            change.receivers.front() = receiver;
    CHECK_FALSE(validate_receiver_partitions(fixture.print, *tools, stale_plan));
}

TEST_CASE("Locally reserved ordinary support exports once after the interface tool",
          "[OrdinarySupportProgram][OrdinaryLocalDependency][Integration]")
{
    const unsigned walls = GENERATE(0u, 1u, 2u);
    const double guard_x = GENERATE(24.5, 30.);
    const bool with_transition = GENERATE(false, true);
    OrdinaryPlanningFixture fixture(false, walls, true, guard_x, true, true, with_transition);
    auto& ordering = const_cast<ToolOrdering&>(fixture.print.tool_ordering());
    ordering = fixture.ordering();
    const auto native = source_geometry(*fixture.object);
    const auto* tools = event_at(ordering, with_transition ? .6 : .4);
    REQUIRE(tools != nullptr);
    const auto* transition = tools->wiping_extrusions().flush_receiver_plan().find(0, 1, 0);
    REQUIRE(transition != nullptr);
    REQUIRE_FALSE(transition->receivers.empty());
    for (const auto& receiver : transition->receivers) CHECK(receiver.original_extruder == 0);
    struct Output {
        boost::filesystem::path path = boost::filesystem::temp_directory_path() /
            boost::filesystem::unique_path("ordinary-local-%%%%-%%%%.gcode");
        GCodeProcessorResult result;
        std::string text;
        ~Output() {
            boost::system::error_code error;
            boost::filesystem::remove(path, error);
            boost::filesystem::remove(path.string() + ".tmp", error);
        }
        void run(Print& print) {
            print.export_gcode(path.string(), &result);
            print.wait_for_gcode_write();
            std::ifstream input(path.string(), std::ios::binary);
            REQUIRE(input.good());
            text.assign(std::istreambuf_iterator<char>(input), {});
        }
    };
    const auto sum = [](const auto& volumes) {
        double total = 0.;
        for (const auto& volume : volumes) total += volume.second;
        return total;
    };
    Output received;
    received.run(fixture.print);
    REQUIRE(sum(received.result.print_statistics.support_receiver_volumes_per_extruder) > 0.);
    CHECK(received.result.print_statistics.support_receiver_volumes_per_extruder.at(1) > 0.);
    REQUIRE(received.text.find(";TYPE:Support interface") != std::string::npos);
    if (with_transition) REQUIRE(received.text.find(";TYPE:Support transition") != std::string::npos);
    CHECK(source_geometry(*fixture.object) == native);
    Output repeated;
    repeated.run(fixture.print);
    CHECK(sum(repeated.result.print_statistics.support_receiver_volumes_per_extruder) ==
        Approx(sum(received.result.print_statistics.support_receiver_volumes_per_extruder)));
    CHECK(sum(repeated.result.print_statistics.support_volumes_per_extruder) ==
        Approx(sum(received.result.print_statistics.support_volumes_per_extruder)));
    CHECK(source_geometry(*fixture.object) == native);
    for (auto& event : ordering.layer_tools()) {
        auto& plan = const_cast<LayerPlan&>(event.wiping_extrusions().flush_receiver_plan());
        for (auto& change : plan.transitions) {
            change.receivers.clear();
            change.internal_credit_mm3 = 0.;
            change.external_mm3 = std::max(change.required_mm3, change.external_min_mm3);
        }
        plan.remainders.clear();
    }
    Output normal;
    normal.run(fixture.print);
    CHECK(sum(normal.result.print_statistics.support_receiver_volumes_per_extruder) == 0.);
    CHECK(sum(received.result.print_statistics.support_volumes_per_extruder) ==
        Approx(sum(normal.result.print_statistics.support_volumes_per_extruder)).margin(.1));
    CHECK(sum(received.result.print_statistics.model_volumes_per_extruder) ==
        Approx(sum(normal.result.print_statistics.model_volumes_per_extruder)).margin(.1));
    const auto role_volume = [](const Output& output) {
        return output.result.print_statistics.used_filaments_per_role.at(erSupportMaterialInterface).first;
    };
    CHECK(role_volume(received) == Approx(role_volume(normal)).margin(1e-6));
    CHECK(source_geometry(*fixture.object) == native);
}

TEST_CASE("Ordinary shell reservation rejects incomplete or rebound execution recipes",
          "[OrdinarySupportProgram][Reservation]")
{
    OrdinaryPlanningFixture fixture;
    const auto ordering = fixture.ordering();
    bool checked = false;
    for (const auto& tools : ordering) {
        for (const auto& transition : tools.wiping_extrusions().flush_receiver_plan().transitions) {
            for (const auto& receiver : transition.receivers) {
                REQUIRE(validate_ordinary_support_reservation(fixture.print, tools, receiver, transition.new_filament_id));
                auto missing = receiver;
                missing.support_members.pop_back();
                CHECK_FALSE(validate_ordinary_support_reservation(fixture.print, tools, missing, transition.new_filament_id));
                auto duplicate = receiver;
                duplicate.support_members.push_back(duplicate.support_members.front());
                CHECK_FALSE(validate_ordinary_support_reservation(fixture.print, tools, duplicate, transition.new_filament_id));
                auto wrong_copy = receiver;
                wrong_copy.instance_id = fixture.object->instances().size();
                CHECK_FALSE(validate_ordinary_support_reservation(fixture.print, tools, wrong_copy, transition.new_filament_id));
                auto wrong_tool = receiver;
                wrong_tool.original_extruder = 1; // Frozen event chooses automatic body T0.
                CHECK_FALSE(validate_ordinary_support_reservation(fixture.print, tools, wrong_tool, transition.new_filament_id));
                auto forged_capacity = receiver;
                forged_capacity.support_members.front().available_credit_mm3 *= 2.;
                CHECK_FALSE(validate_ordinary_support_reservation(fixture.print, tools, forged_capacity, transition.new_filament_id));
                auto wrong_generation = receiver;
                ++wrong_generation.source_generation;
                CHECK_FALSE(validate_ordinary_support_reservation(fixture.print, tools, wrong_generation, transition.new_filament_id));
                checked = true;
                break;
            }
            if (checked) break;
        }
        if (checked) break;
    }
    REQUIRE(checked);
}

TEST_CASE("A relabelled native shell infill member cannot borrow the legacy single-root route",
          "[OrdinarySupportProgram][Identity][LegacyFallback]")
{
    OrdinaryPlanningFixture fixture(false, 1);
    const auto before = fixture.ordering();
    REQUIRE(program_count(before) > 0);
    auto& layer = *fixture.output[1];
    const auto* program = ordinary_support_program(layer, 1);
    REQUIRE(program != nullptr);
    const double spacing = support_material_flow(fixture.object,
        float(fixture.object->slicing_parameters().layer_height)).spacing();
    // Use an ACTUAL sheath-associated fill root which would pass the old
    // single-root nominal-foundation test. A boundary contour which already
    // fails that test would not exercise the unwanted fallback at all.
    std::size_t relabelled = std::numeric_limits<std::size_t>::max();
    for (const auto& member : program->members)
        if (member.source == Source::BodyShell &&
            evaluate_support_foundation(*member.entity, layer, *fixture.object, spacing) == FoundationResult::Supported) {
            relabelled = member.root_index;
            break;
        }
    REQUIRE(relabelled != std::numeric_limits<std::size_t>::max());
    const ExtrusionEntity* root = layer.support_fills.entities[relabelled];
    REQUIRE(std::find(layer.ordinary_receiver_metadata->producer_roots.begin(),
        layer.ordinary_receiver_metadata->producer_roots.end(), root) !=
        layer.ordinary_receiver_metadata->producer_roots.end());
    layer.support_fills.set_support_flush_source(relabelled, relabelled + 1, Source::BodyInfill);
    REQUIRE(evaluate_support_foundation(*root, layer, *fixture.object, spacing) == FoundationResult::Supported);
    CHECK(collect_ordinary_support_receiver_programs(*fixture.object, layer).empty());
    CHECK_FALSE(capture_native_ordinary_support_programs(*fixture.object));
    const auto after = fixture.ordering();
    size_t identity_checks = 0;
    for (const auto& tools : after) {
        const auto& plan = tools.wiping_extrusions().flush_receiver_plan();
        identity_checks += plan.qualification_audit.count(QualificationReason::OrdinaryProgramIdentity);
        for (const auto& transition : plan.transitions) {
            CHECK(transition.receivers.empty());
            CHECK(transition.internal_credit_mm3 == 0.);
            CHECK(transition.external_mm3 == Approx(transition.required_mm3));
        }
    }
    CHECK(identity_checks > 0);
}


TEST_CASE("Excluded ordinary sheath infill cannot borrow the legacy single-root route",
          "[OrdinarySupportProgram][Identity][LegacyFallback][Bug18844]")
{
    OrdinaryPlanningFixture fixture(false, 1, false, 30., true, false, true, false, true);
    REQUIRE(program_count(fixture.ordering()) > 0);
    auto& layer = *fixture.output[2];
    REQUIRE(layer.ordinary_receiver_metadata != nullptr);
    const auto& excluded = layer.ordinary_receiver_metadata->excluded_producer_roots;
    REQUIRE_FALSE(excluded.empty());
    REQUIRE(layer.ordinary_receiver_metadata->native_snapshot != nullptr);
    CHECK(collect_ordinary_support_receiver_programs(*fixture.object, layer).empty());
    const double spacing = support_material_flow(fixture.object,
        float(fixture.object->slicing_parameters().layer_height)).spacing();
    std::size_t relabelled = std::numeric_limits<std::size_t>::max();
    for (std::size_t index = 0; index < layer.support_fills.size(); ++index) {
        const auto* root = layer.support_fills.entities[index];
        if (layer.support_fills.support_flush_source(index) == Source::BodyShell &&
            std::find(excluded.begin(), excluded.end(), root) != excluded.end() &&
            evaluate_support_foundation(*root, layer, *fixture.object, spacing) == FoundationResult::Supported) {
            relabelled = index;
            break;
        }
    }
    // A real excluded fill root passes the legacy coverage test. Its frozen
    // bucket ownership must still prevent it from being used independently.
    REQUIRE(relabelled != std::numeric_limits<std::size_t>::max());
    layer.support_fills.set_support_flush_source(relabelled, relabelled + 1, Source::BodyInfill);
    CHECK_FALSE(capture_native_ordinary_support_programs(*fixture.object));
    const auto after = fixture.ordering();
    const auto* event = event_at(after, layer.print_z);
    REQUIRE(event != nullptr);
    const auto& plan = event->wiping_extrusions().flush_receiver_plan();
    REQUIRE_FALSE(plan.transitions.empty());
    CHECK(plan.qualification_audit.count(QualificationReason::SupportProtectedSource) > 0);
    for (const auto& transition : plan.transitions) {
        CHECK(transition.receivers.empty());
        CHECK(transition.internal_credit_mm3 == 0.);
        CHECK(transition.external_mm3 == Approx(transition.required_mm3));
    }
}


TEST_CASE("Ordinary support export batches validate local and remote native geometry",
          "[OrdinarySupportPlanning][NativeSupportValidationBatch]")
{
    const bool local = GENERATE(false, true);
    OrdinaryPlanningFixture fixture;
    auto& layer = *fixture.output[2];
    const auto* program = ordinary_support_program(layer, 1);
    REQUIRE(program != nullptr);
    const auto valid = [&] {
        return validate_ordinary_support_program(*fixture.object, layer, program->program_id,
            program->source_generation, program->geometry_fingerprint);
    };
    {
        TreeValidationBatch batch;
        for (int i = 0; i < 4; ++i) REQUIRE(valid());
        auto* path = first_path(*fixture.output[local ? 2 : 0]->support_fills.entities.front());
        REQUIRE(path != nullptr);
        path->width += .01f;
        CHECK(valid() == !local);
        CHECK_THROWS_AS(batch.validate_before_publish(), std::logic_error);
    }
    CHECK_FALSE(valid());
}


TEST_CASE("A tolerated ordinary boundary path reserves whole and exports without fragments",
          "[OrdinarySupportPlanning][OrdinaryFoundationTolerance]")
{
    OrdinaryPlanningFixture fixture(false, 0, false, 30., false);
    const double spacing = support_material_flow(fixture.object,
        float(fixture.object->slicing_parameters().layer_height)).spacing();
    for (auto* layer : fixture.output) {
        layer->ordinary_receiver_metadata.reset();
        layer->support_fills.clear();
        ExtrusionPath path(erSupportMaterial, 1., .44f, .2f);
        const double x = 12. - spacing * .5 + .01;
        path.polyline = Polyline({Point::new_scale(x, 5.), Point::new_scale(x, 6.),
                                 Point::new_scale(6., 6.), Point::new_scale(6., 11.)});
        layer->support_fills.append(path, Source::BodyInfill);
        layer->support_islands = {ExPolygon(rectangle(0., 0., 12., 12.))};
    }
    const auto native = source_geometry(*fixture.object);
    const auto ordering = fixture.ordering();
    size_t checked = 0;
    for (const auto& tools : ordering) {
        if (tools.print_z < .39 || tools.print_z > .81) continue;
        const auto& plan = tools.wiping_extrusions().flush_receiver_plan();
        CHECK(validate_receiver_partitions(fixture.print, tools, plan));
        CHECK(plan.remainders.empty());
        for (const auto& change : plan.transitions) {
            REQUIRE_FALSE(change.receivers.empty());
            CHECK(change.full_internal_coverage());
            CHECK(change.internal_credit_mm3 + change.external_mm3 == Approx(change.required_mm3));
            for (const auto& r : change.receivers) {
                CHECK_FALSE(r.ordinary_partial);
                CHECK_FALSE(r.output);
                CHECK(r.fragment_id == 0);
                CHECK(r.source_begin_mm3 == 0.);
                CHECK(r.source_end_mm3 == 0.); // No sliced output: the original entity owns the whole path.
                CHECK(r.expected_print_mm3 == Approx(receiver_motion_volume(*r.entity)));
                CHECK(r.credit_mm3 <= r.expected_print_mm3);
            }
            ++checked;
        }
    }
    REQUIRE(checked >= 4);
    CHECK(source_geometry(*fixture.object) == native);
    const_cast<ToolOrdering&>(fixture.print.tool_ordering()) = ordering;
    const auto output = boost::filesystem::temp_directory_path() /
        boost::filesystem::unique_path("ordinary-tolerance-%%%%-%%%%.gcode");
    GCodeProcessorResult result;
    fixture.print.export_gcode(output.string(), &result);
    fixture.print.wait_for_gcode_write();
    double printed = 0., expected = 0., received = 0.;
    for (const auto& pair : result.print_statistics.support_volumes_per_extruder) printed += pair.second;
    for (const auto& pair : result.print_statistics.support_receiver_volumes_per_extruder) received += pair.second;
    for (const auto* layer : fixture.output)
        expected += 2. * receiver_motion_volume(layer->support_fills);
    CHECK(received > 0.);
    CHECK(printed == Approx(expected).margin(.01));
    CHECK(source_geometry(*fixture.object) == native);
    boost::filesystem::remove(output);
}

TEST_CASE("Ordinary uncovered endpoints retain the whole native path in normal output",
          "[OrdinarySupportPlanning][PartialFoundation][OrdinaryFoundationEnds]")
{
    // Prefix only, suffix only, then both ends. The qualified middle has no
    // internal gap, so the internal-gap guard alone cannot prevent these cuts.
    const int ends = GENERATE(0, 1, 2);
    OrdinaryPlanningFixture fixture(false, 0, false, 30., false);
    for (auto* layer : fixture.output) {
        layer->ordinary_receiver_metadata.reset();
        layer->support_fills.clear();
        ExtrusionPath path(erSupportMaterial, 1., .44f, .2f);
        path.polyline = Polyline(Points{Point::new_scale(0., 6.), Point::new_scale(20., 6.)});
        layer->support_fills.append(path);
        layer->support_fills.set_support_flush_source(0, 1, Source::BodyInfill);
        layer->support_islands = {ExPolygon(rectangle(ends == 1 ? -2. : 2., 0.,
                                                     ends == 0 ? 22. : 18., 12.))};
    }
    const double spacing = support_material_flow(fixture.object,
        float(fixture.object->slicing_parameters().layer_height)).spacing();
    const auto& layer = *fixture.output[1];
    const auto intervals = support_foundation_intervals(*layer.support_fills.entities.front(),
        layer, *fixture.object, spacing);
    REQUIRE_FALSE(intervals.empty());
    CHECK((intervals.front().begin_mm3 > 0.) == (ends != 1));
    CHECK((intervals.back().end_mm3 < receiver_motion_volume(*layer.support_fills.entities.front())) == (ends != 0));
    REQUIRE(std::adjacent_find(intervals.begin(), intervals.end(), [](const auto& a, const auto& b) {
        return b.begin_mm3 > a.end_mm3;
    }) == intervals.end());
    const auto native = source_geometry(*fixture.object);
    auto ordering = fixture.ordering();
    size_t checked = 0;
    for (const auto& tools : ordering) {
        const auto& plan = tools.wiping_extrusions().flush_receiver_plan();
        CHECK(validate_receiver_partitions(fixture.print, tools, plan));
        CHECK(plan.remainders.empty());
        for (const auto& change : plan.transitions) {
            CHECK(change.receivers.empty());
            CHECK(change.internal_credit_mm3 == 0.);
            CHECK(change.external_mm3 == Approx(change.required_mm3));
            ++checked;
        }
    }
    REQUIRE(checked >= 4);
    CHECK(source_geometry(*fixture.object) == native);
    const_cast<ToolOrdering&>(fixture.print.tool_ordering()) = ordering;
    struct Output {
        boost::filesystem::path path = boost::filesystem::temp_directory_path() /
            boost::filesystem::unique_path("ordinary-whole-%%%%-%%%%.gcode");
        GCodeProcessorResult result;
        ~Output() {
            boost::system::error_code error;
            boost::filesystem::remove(path, error);
            boost::filesystem::remove(path.string() + ".tmp", error);
        }
        void run(Print& print) { print.export_gcode(path.string(), &result); print.wait_for_gcode_write(); }
    };
    const auto sum = [](const auto& volumes) {
        double total = 0.; for (const auto& volume : volumes) total += volume.second; return total;
    };
    Output normal;
    normal.run(fixture.print);
    CHECK(sum(normal.result.print_statistics.support_receiver_volumes_per_extruder) == 0.);
    // Four 20 mm paths, flow 1 mm3/mm, on two copies. No lost or duplicated
    // prefix/suffix is allowed when falling back to the original support path.
    CHECK(sum(normal.result.print_statistics.support_volumes_per_extruder) == Approx(160.).margin(.01));
    CHECK(source_geometry(*fixture.object) == native);
}

TEST_CASE("Ordinary support with an internal foundation gap stays whole in normal output",
          "[OrdinarySupportPlanning][PartialFoundation][OrdinaryFoundationGap]")
{
    const bool alternative = GENERATE(false, true);
    OrdinaryPlanningFixture fixture(false, 0, false, 30., false);
    for (auto* layer : fixture.output) {
        layer->ordinary_receiver_metadata.reset();
        layer->support_fills.clear();
        ExtrusionPath path(erSupportMaterial, 1., .44f, .2f);
        path.polyline = Polyline({Point::new_scale(0., 6.), Point::new_scale(20., 6.)});
        layer->support_fills.append(path);
        if (alternative) {
            path.polyline = Polyline({Point::new_scale(2., 14.), Point::new_scale(8.1, 14.)});
            layer->support_fills.append(path);
        }
        layer->support_fills.set_support_flush_source(0, layer->support_fills.size(), Source::BodyInfill);
        layer->support_islands = {ExPolygon(rectangle(-2., 0., 8., 12.)),
            ExPolygon(rectangle(12., 0., 22., 12.)), ExPolygon(rectangle(0., 12., 12., 18.))};
    }
    const double spacing = support_material_flow(fixture.object,
        float(fixture.object->slicing_parameters().layer_height)).spacing();
    const auto& layer = *fixture.output[1];
    const auto intervals = support_foundation_intervals(*layer.support_fills.entities.front(),
        layer, *fixture.object, spacing);
    REQUIRE(intervals.size() >= 2);
    REQUIRE(intervals.front().begin_mm3 == 0.);
    REQUIRE(intervals.back().end_mm3 == receiver_motion_volume(*layer.support_fills.entities.front()));
    REQUIRE(std::adjacent_find(intervals.begin(), intervals.end(), [](const auto& a, const auto& b) {
        return b.begin_mm3 > a.end_mm3;
    }) != intervals.end());
    const auto native = source_geometry(*fixture.object);
    const auto ordering = fixture.ordering();
    size_t checked = 0;
    for (const auto& tools : ordering) {
        if (tools.print_z < .39 || tools.print_z > .81) continue;
        const auto& plan = tools.wiping_extrusions().flush_receiver_plan();
        CHECK(validate_receiver_partitions(fixture.print, tools, plan));
        // A rejected root needs neither receiver claims nor a cut-up normal
        // complement: export must retain the complete untouched native root.
        CHECK(plan.remainders.empty());
        for (const auto& change : plan.transitions) {
            CHECK(change.internal_credit_mm3 + change.external_mm3 == Approx(change.required_mm3));
            if (alternative) {
                REQUIRE(change.full_internal_coverage());
                REQUIRE_FALSE(change.receivers.empty());
                for (const auto& receiver : change.receivers) {
                    CHECK(receiver.source_entity_index == 1);
                    CHECK_FALSE(receiver.ordinary_partial);
                }
            } else {
                CHECK(change.receivers.empty());
                CHECK(change.internal_credit_mm3 == 0.);
                CHECK(change.external_mm3 == Approx(change.required_mm3));
            }
            ++checked;
        }
    }
    REQUIRE(checked >= 4);
    CHECK(source_geometry(*fixture.object) == native);
}

TEST_CASE("Ordinary receiver selection avoids many small roots when whole long paths cover both changes",
          "[OrdinarySupportPlanning][OrdinaryContinuity]")
{
    OrdinaryPlanningFixture fixture(false, 0, false, 30., false);
    for (auto* layer : fixture.output) {
        layer->ordinary_receiver_metadata.reset();
        layer->support_fills.clear();
        for (size_t index = 0; index < 6; ++index) {
            ExtrusionPath path(erSupportMaterial, 1., .44f, .2f);
            const double y = 2. + 2. * index;
            path.polyline = Polyline({Point::new_scale(2., y), Point::new_scale(index == 5 ? 8.1 : 3.02, y)});
            layer->support_fills.append(path);
        }
        layer->support_fills.set_support_flush_source(0, 6, Source::BodyInfill);
        layer->support_islands = {ExPolygon(rectangle(0., 0., 12., 16.))};
    }
    const auto native = source_geometry(*fixture.object);
    const auto ordering = fixture.ordering();
    size_t checked = 0;
    for (const auto& tools : ordering) {
        if (tools.print_z < .39 || tools.print_z > .81) continue;
        const auto& plan = tools.wiping_extrusions().flush_receiver_plan();
        CHECK(validate_receiver_partitions(fixture.print, tools, plan));
        for (const auto& change : plan.transitions) {
            REQUIRE(change.full_internal_coverage());
            REQUIRE(change.receivers.size() == 1);
            CHECK(change.receivers.front().source_entity_index == 5);
            ++checked;
        }
    }
    REQUIRE(checked >= 4);
    CHECK(source_geometry(*fixture.object) == native);
}

TEST_CASE("Ordinary receiver output avoids zigzag visits without changing path direction",
          "[OrdinarySupportPlanning][OrdinaryContinuity]")
{
    const bool preserve_native_order = GENERATE(false, true);
    OrdinaryPlanningFixture fixture(false, 0, false, 30., false);
    for (auto* layer : fixture.output) {
        layer->ordinary_receiver_metadata.reset();
        layer->support_fills.clear();
        layer->support_fills.no_sort = preserve_native_order;
        for (const double y : {2., 50., 4., 48., 6., 46.}) {
            ExtrusionPath path(erSupportMaterial, 1., .44f, .2f);
            path.polyline = Polyline({Point::new_scale(2., y), Point::new_scale(3.1, y)});
            layer->support_fills.append(path);
        }
        layer->support_fills.set_support_flush_source(0, 6, Source::BodyInfill);
        layer->support_islands = {ExPolygon(rectangle(0., 0., 12., 55.))};
    }
    const auto native = source_geometry(*fixture.object);
    const auto ordering = fixture.ordering();
    size_t checked = 0;
    for (const auto& tools : ordering) {
        if (tools.print_z < .39 || tools.print_z > .81) continue;
        for (const auto& change : tools.wiping_extrusions().flush_receiver_plan().transitions) {
            REQUIRE(change.full_internal_coverage());
            double travel = 0.;
            std::vector<const ReceiverReservation*> native_order;
            const ReceiverReservation* previous = nullptr;
            for (const auto& receiver : change.receivers) {
                REQUIRE(receiver.support_source == SupportReceiverSource::Ordinary);
                const auto* path = receiver.output_entity();
                native_order.push_back(&receiver);
                CHECK(path->first_point().x() < path->last_point().x());
                if (previous) {
                    const Point from = previous->output_entity()->last_point() +
                        previous->object->instances()[previous->instance_id].shift;
                    const Point to = path->first_point() + receiver.object->instances()[receiver.instance_id].shift;
                    travel += (from - to).cast<double>().norm() * SCALING_FACTOR;
                }
                previous = &receiver;
            }
            std::sort(native_order.begin(), native_order.end(), [](const auto* a, const auto* b) {
                return a->key() < b->key();
            });
            // Equal-size source roots were selected in this native key order.
            // Compare with that zigzag, keeping the event's entry and exit fixed.
            CHECK(native_order.front() == &change.receivers.front());
            CHECK(native_order.back() == &change.receivers.back());
            double native_travel = 0.;
            for (size_t i = 1; i < native_order.size(); ++i) {
                const auto* a = native_order[i - 1];
                const auto* b = native_order[i];
                const Point from = a->output_entity()->last_point() + a->object->instances()[a->instance_id].shift;
                const Point to = b->output_entity()->first_point() + b->object->instances()[b->instance_id].shift;
                native_travel += (from - to).cast<double>().norm() * SCALING_FACTOR;
            }
            if (preserve_native_order) CHECK(travel == Approx(native_travel));
            else CHECK(travel < .75 * native_travel);
            ++checked;
        }
    }
    REQUIRE(checked >= 4);
    CHECK(source_geometry(*fixture.object) == native);
}

TEST_CASE("Compact ordinary choices must not starve a later change in the same layer",
          "[OrdinarySupportPlanning][OrdinaryContinuity]")
{
    OrdinaryPlanningFixture fixture(false, 0, false, 30., false);
    const_cast<PrintConfig&>(fixture.print.config()).flush_volumes_matrix.values = {0., 10., 10., 0.};
    for (auto* layer : fixture.output) {
        layer->ordinary_receiver_metadata.reset();
        layer->support_fills.clear();
        size_t index = 0;
        for (const double length : {4.05, 2.55, 2.55, 1.05}) {
            const double y = 2. + 2. * index++;
            ExtrusionPath path(erSupportMaterial, 1., .44f, .2f);
            path.polyline = Polyline({Point::new_scale(2., y), Point::new_scale(2. + length, y)});
            layer->support_fills.append(path);
        }
        layer->support_fills.set_support_flush_source(0, 4, Source::BodyInfill);
        layer->support_islands = {ExPolygon(rectangle(0., 0., 12., 16.))};
    }
    const auto ordering = fixture.ordering();
    size_t checked = 0;
    for (const auto& tools : ordering) {
        if (tools.print_z < .39 || tools.print_z > .81) continue;
        const auto& plan = tools.wiping_extrusions().flush_receiver_plan();
        REQUIRE(plan.transitions.size() == 2);
        CHECK(validate_receiver_partitions(fixture.print, tools, plan));
        for (const auto& change : plan.transitions) {
            CHECK(change.full_internal_coverage());
            CHECK(change.internal_credit_mm3 == Approx(10.));
            ++checked;
        }
    }
    REQUIRE(checked >= 4);
}

TEST_CASE("Ordinary receiver ordering retains full credit under export accumulation",
          "[OrdinarySupportPlanning][OrdinaryContinuity]")
{
    OrdinaryPlanningFixture fixture(false, 0, false, 30., false);
    for (auto* layer : fixture.output) {
        layer->ordinary_receiver_metadata.reset();
        layer->support_fills.clear();
        for (size_t index = 0; index < 24; ++index) {
            const double y = index % 2 == 0 ? 2. + index : 100. - index;
            ExtrusionPath path(erSupportMaterial, 1., .44f, .2f);
            path.polyline = Polyline({Point::new_scale(2., y), Point::new_scale(2.7 + .047 * index, y)});
            layer->support_fills.append(path);
        }
        layer->support_fills.set_support_flush_source(0, 24, Source::BodyInfill);
        layer->support_islands = {ExPolygon(rectangle(0., 0., 12., 105.))};
    }
    size_t checked = 0;
    // Export accumulates in execution order and requires the complete demand.
    // Decimal budgets expose sums that fall a single ULP short after reordering.
    for (int hundredths = 2101; hundredths <= 2501; hundredths += 20) {
        const double demand = hundredths / 100.;
        const_cast<PrintConfig&>(fixture.print.config()).flush_volumes_matrix.values = {0., demand, demand, 0.};
        const auto ordering = fixture.ordering();
        for (const auto& tools : ordering) {
            if (tools.print_z < .39 || tools.print_z > .81) continue;
            for (const auto& change : tools.wiping_extrusions().flush_receiver_plan().transitions) {
                REQUIRE(change.full_internal_coverage());
                double exported_credit = 0.;
                for (const auto& receiver : change.receivers) exported_credit += receiver.credit_mm3;
                INFO("demand=" << demand << " incoming=" << change.new_filament_id);
                CHECK(exported_credit >= change.required_mm3);
                ++checked;
            }
        }
    }
    REQUIRE(checked >= 100);
}

TEST_CASE("Ordinary continuity prefers an intact root over cutting a partially covered source",
          "[OrdinarySupportPlanning][OrdinaryContinuity]")
{
    OrdinaryPlanningFixture fixture(false, 0, false, 30., false);
    for (auto* layer : fixture.output) {
        layer->ordinary_receiver_metadata.reset();
        layer->support_fills.clear();
        for (size_t index = 0; index < 6; ++index) {
            const bool intact = index == 5;
            const double y = intact ? 14. : 2. + 2. * index;
            ExtrusionPath path(erSupportMaterial, 1., .44f, .2f);
            path.polyline = Polyline({Point::new_scale(intact ? 2. : 0., y),
                                      Point::new_scale(intact ? 8.1 : 20., y)});
            layer->support_fills.append(path);
        }
        layer->support_fills.set_support_flush_source(0, 6, Source::BodyInfill);
        layer->support_islands = {ExPolygon(rectangle(2., 0., 8., 12.)),
            ExPolygon(rectangle(12., 0., 18., 12.)), ExPolygon(rectangle(0., 12., 12., 18.))};
    }
    const auto native = source_geometry(*fixture.object);
    const auto ordering = fixture.ordering();
    size_t checked = 0;
    for (const auto& tools : ordering) {
        if (tools.print_z < .39 || tools.print_z > .81) continue;
        const auto& plan = tools.wiping_extrusions().flush_receiver_plan();
        CHECK(validate_receiver_partitions(fixture.print, tools, plan));
        CHECK(plan.remainders.empty());
        for (const auto& change : plan.transitions) {
            REQUIRE(change.full_internal_coverage());
            REQUIRE(change.receivers.size() == 1);
            CHECK(change.receivers.front().source_entity_index == 5);
            CHECK_FALSE(change.receivers.front().ordinary_partial);
            ++checked;
        }
    }
    REQUIRE(checked >= 4);
    CHECK(source_geometry(*fixture.object) == native);
}

TEST_CASE("Fewer ordinary receivers must not replace nearby capacity with a distant visit",
          "[OrdinarySupportPlanning][OrdinaryContinuity]")
{
    OrdinaryPlanningFixture fixture(false, 0, false, 30., false);
    for (auto* layer : fixture.output) {
        layer->ordinary_receiver_metadata.reset();
        layer->support_fills.clear();
        for (size_t index = 0; index < 6; ++index) {
            const double y = index == 5 ? 50. : 2. + 2. * index;
            ExtrusionPath path(erSupportMaterial, 1., .44f, .2f);
            path.polyline = Polyline({Point::new_scale(2., y), Point::new_scale(index == 5 ? 5.1 : 3.02, y)});
            layer->support_fills.append(path);
        }
        layer->support_fills.set_support_flush_source(0, 6, Source::BodyInfill);
        layer->support_islands = {ExPolygon(rectangle(0., 0., 12., 55.))};
    }
    const auto ordering = fixture.ordering();
    size_t checked = 0;
    for (const auto& tools : ordering) {
        if (tools.print_z < .39 || tools.print_z > .81) continue;
        const auto& plan = tools.wiping_extrusions().flush_receiver_plan();
        REQUIRE(plan.transitions.size() == 2);
        for (const auto& change : plan.transitions) REQUIRE(change.full_internal_coverage());
        const auto& first = plan.transitions.front();
        REQUIRE_FALSE(first.receivers.empty());
        // Five nearby short paths are preferable to visiting both copies for
        // two long ones. The later change must also retain its complete budget.
        for (const auto& receiver : first.receivers) {
            CHECK(receiver.instance_id == first.receivers.front().instance_id);
            CHECK(receiver.source_entity_index != 5);
        }
        CHECK(validate_receiver_partitions(fixture.print, tools, plan));
        ++checked;
    }
    REQUIRE(checked >= 3);
}
