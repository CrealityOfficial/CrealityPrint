#include <catch2/catch.hpp>

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Fill/Fill.hpp"
#include "libslic3r/FDM/FlushReceiver/Plan.hpp"
#include "libslic3r/FDM/NoWipeTowerMaterialChange.hpp"
#include "libslic3r/FDM/FlushReceiver/Support.hpp"
#include "libslic3r/FDM/FlushReceiver/Program.hpp"
#include "libslic3r/Fill/Tower/FillLayerFilamentWipePacking.hpp"
#include "libslic3r/GCode/ToolOrdering.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Utils.hpp"

#include <boost/filesystem.hpp>
#include <algorithm>
#include <cmath>
#include <iomanip>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::FlushReceiver;

namespace {

DynamicPrintConfig native_tree_joint_config(const char* style, bool dependent, bool automatic)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict("prime_tower_toolchange_at_start", "1");
    config.set_num_filaments(2);
    const std::initializer_list<std::pair<const char*, const char*>> values = {
        // Combined native support and model planning explicitly selects both sources.
        {"enable_prime_tower", automatic ? "0" : "1"}, {"flush_into_solid_skeleton", "0"},
        {"single_extruder_multi_material", "1"}, {"multicolor_method", "1"},
        {"nozzle_diameter", "0.4"}, {"filament_diameter", "1.75,1.75"},
        {"filament_map", "1,1"}, {"filament_map_2", "0,0"}, {"filament_map_mode", "Manual"},
        {"filament_type", "PLA;PLA"}, {"filament_soluble", "0,0"}, {"filament_is_support", "0,0"},
        {"filament_flow_ratio", "1,1"}, {"print_flow_ratio", "1"}, {"printer_model", "TreeJointTest"},
        {"nozzle_temperature", "210,210"}, {"nozzle_temperature_initial_layer", "210,210"},
        {"gcode_flavor", "marlin2"}, {"print_sequence", "by layer"}, {"timelapse_type", "-1"},
        {"time_lapse_gcode", ""}, {"exclude_object", "0"},
        {"layer_height", "0.2"}, {"initial_layer_print_height", "0.2"},
        {"top_shell_layers", "2"}, {"bottom_shell_layers", "2"},
        {"sparse_infill_density", "20%"}, {"minimum_skeleton_infill_density", "20%"},
        {"flush_into_skeleton", "1"}, {"prime_volume", "0"}, {"skin_infill_depth", "0.8"},
        {"locked_skeleton_infill_pattern", "grid"},
        {"flush_into_objects", "0"}, {"flush_into_infill", "0"}, {"flush_into_support", "1"},
        {"enable_support", "1"}, {"support_type", "tree(auto)"}, {"support_style", style},
        {"support_filament", "0"}, {"support_interface_filament", "0"},
        {"support_interface_top_layers", "2"}, {"support_interface_bottom_layers", "2"},
        {"support_top_z_distance", "0.2"}, {"support_bottom_z_distance", "0.2"},
        {"independent_support_layer_height", "0"}, {"support_base_pattern", "rectilinear"},
        {"support_base_pattern_tree", dependent ? "rectilinear" : "hollow"},
        {"support_base_pattern_spacing", "2"}, {"support_critical_regions_only", "0"},
        {"support_threshold_angle", dependent && std::string(style) == "tree_hybrid" ? "30" : "45"},
        {"tree_support_wall_count", "0"}, {"tree_support_wall_count_tree", dependent ? "1" : "0"},
        // The verified independent Hybrid fixture uses the native 5 mm default.
        // A 2 mm branch changes native geometry and is not that positive control.
        {"tree_support_branch_diameter", dependent ? "6" : "5"},
        {"tree_support_organic_validate_repair", "0"}, {"tree_hybrid_cross_height", "0"},
        {"raft_layers", "0"}, {"brim_type", "no_brim"}, {"skirt_loops", "0"},
        {"enable_arc_fitting", "0"}, {"wipe", "0"}, {"retraction_length", "0"},
        {"retract_length_toolchange", "0"}, {"z_hop", "0"},
        {"flush_volumes_matrix", "0,80,80,0"}, {"flush_multiplier", "1"},
        {"transmittance_matrix", "0,0.8,0.8,0"}, {"filament_minimal_purge_on_wipe_tower", "5,5"},
        {"machine_start_gcode", "G90\nM82\nG92 E0\n"}, {"machine_end_gcode", "M400\n"},
        {"before_layer_change_gcode", "; native tree joint test\n"}, {"layer_change_gcode", ""},
        {"change_filament_gcode", "T[next_extruder]\nM83\n; FLUSH_START\nG1 E[flush_length] F200\n; FLUSH_END\nG90\nM82\nG92 E0\n"}
    };
    for (const auto& value : values) {
        INFO("tree joint fixture option " << value.first);
        REQUIRE(print_config_def.get(value.first) != nullptr);
        config.set_deserialize_strict(value.first, value.second);
    }
    return config;
}

// These are the already verified native branch geometries, not synthetic
// extrusion fixtures. The narrow Hybrid needs its 30-degree overhang threshold;
// Strong's broad/short cantilever deliberately keeps its proven configuration.
struct NativeTreeJointFixture {
    Model model;
    Print print;
    explicit NativeTreeJointFixture(const char* style = "tree_hybrid", bool dependent = true, bool automatic = true)
    {
        const auto resources = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources";
        REQUIRE(boost::filesystem::is_directory(resources));
        set_resources_dir(resources.string());
        const bool narrow = dependent && std::string(style) == "tree_hybrid";
        TriangleMesh stem = narrow ? make_cube(3., 8., 6.) : make_cube(4., 14., 3.);
        stem.translate(Vec3f(narrow ? 3.f : 10.f, 0.f, 0.f));
        TriangleMesh roof = narrow ? make_cube(9., 8., 0.8) : make_cube(24., 14., 0.8);
        roof.translate(Vec3f(0.f, 0.f, narrow ? 6.f : 3.f));
        stem.merge(roof);
        ModelObject* first = model.add_object();
        first->name = "native-tree-joint";
        first->add_volume(stem)->config.set_key_value("extruder", new ConfigOptionInt(1));
        first->add_instance()->set_offset(Vec3d(30., 30., 0.));
        first->add_instance()->set_offset(Vec3d(70., 30., 0.));
        first->ensure_on_bed();
        ModelObject* second = model.add_object();
        second->name = "tree-joint-second-material";
        second->add_volume(make_cube(10., 10., narrow ? 6.8 : 3.8))->config.set_key_value("extruder", new ConfigOptionInt(2));
        second->add_instance()->set_offset(Vec3d(120., 30., 0.));
        second->ensure_on_bed();
        const auto config = native_tree_joint_config(style, dependent, automatic);
        print.apply(model, config);
        print.set_status_silent();
        print.process();
        REQUIRE(print.objects().size() == 2);
        REQUIRE(print.used_physical_extruders().size() == 2);
        REQUIRE(allocation_eligibility(print) == automatic);
    }
};

struct SharedNativeTreeJointFixture {
    NativeTreeJointFixture source;
    Print print;

    explicit SharedNativeTreeJointFixture(const char* style) : source(style)
    {
        ModelObject* original = source.model.objects.front();
        original->config.set_key_value("extruder", new ConfigOptionInt(1));
        ModelObject* clone = source.model.add_object(*original);
        clone->name = "shared-tree-follower";
        clone->clear_instances();
        clone->add_instance()->set_offset(Vec3d(70., 80., 0.));
        REQUIRE(clone->volumes.front()->mesh_ptr().get() == original->volumes.front()->mesh_ptr().get());
        auto config = native_tree_joint_config(style, true, true);
        // Exhaust every physical copy so demand cannot hide a missing follower.
        config.set_deserialize_strict("flush_volumes_matrix", "0,1000000,1000000,0");
        print.apply(source.model, config);
        print.set_status_silent();
        print.process();
    }

    PrintObject* follower()
    {
        const auto found = std::find_if(print.objects().begin(), print.objects().end(),
            [](const PrintObject* object) { return object->get_shared_support_object() != nullptr; });
        REQUIRE(found != print.objects().end());
        return *found;
    }
};

void snapshot_entity(const ExtrusionEntity& entity, std::ostringstream& text)
{
    text << int(entity.role()) << ':' << entity.total_volume() << ':';
    if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&entity)) {
        text << "collection:" << collection->no_sort << ':' << collection->entities.size() << '{';
        for (const ExtrusionEntity* child : collection->entities) {
            REQUIRE(child != nullptr);
            snapshot_entity(*child, text);
        }
        text << '}';
    } else {
        Polylines paths;
        entity.collect_polylines(paths);
        for (const Polyline& path : paths) {
            text << '[';
            for (const Point& point : path.points)
                text << point.x() << ',' << point.y() << ';';
            text << ']';
        }
    }
}

std::string tree_geometry(const Print& print)
{
    std::ostringstream text;
    text << std::setprecision(17);
    for (const PrintObject* object : print.objects())
        for (const SupportLayer* layer : object->support_layers()) {
            text << "layer:" << layer->print_z << ':' << layer->height << ':';
            snapshot_entity(layer->support_fills, text);
        }
    return text.str();
}

std::string plan_identity(const LayerPlan& plan)
{
    std::ostringstream text;
    text << std::setprecision(17);
    for (const auto& transition : plan.transitions) {
        text << transition.print_z << ':' << transition.occurrence << ':' << transition.old_filament_id << ':'
             << transition.new_filament_id << ':' << transition.required_mm3 << ':' << transition.external_mm3 << ':';
        for (const auto& receiver : transition.receivers) {
            const auto key = receiver.key();
            text << int(key.kind) << ':' << key.object_id << ':' << key.instance_id << ':' << key.source_layer_id << ':'
                 << key.region_id << ':' << key.source_entity_index << ':' << receiver.entity << ':'
                 << int(receiver.support_source) << ':' << receiver.source_generation << ':'
                 << receiver.expected_print_mm3 << ':' << receiver.credit_mm3 << ':';
            text << "program:" << receiver.support_program_id << ':' << receiver.support_program_fingerprint << ':';
            for (const auto& member : receiver.support_members)
                text << member.root_index << ':' << member.entity << ':' << member.geometry_fingerprint << ':'
                     << member.expected_print_mm3 << ':' << member.available_credit_mm3 << ':'
                     << member.credit_mm3 << ':' << member.is_wall << ':';
            for (const auto& predecessor : receiver.tree_predecessors)
                text << "wall:" << predecessor.root_index << ':' << predecessor.entity << ':' << predecessor.source_generation
                     << ':' << predecessor.geometry_fingerprint << ':' << predecessor.original_extruder << ':';
            const auto& proof = receiver.tree_protection_window;
            text << "guard:" << proof.source_generation << ':' << proof.region_index << ':' << proof.component_id << ':'
                 << proof.geometry_fingerprint << ':' << proof.region_scoped << ':';
            for (const auto& root : proof.roots)
                text << root.root_index << ':' << root.entity << ':' << root.source_generation << ':'
                     << root.geometry_fingerprint << ':' << root.original_extruder << ':';
        }
    }
    return text.str();
}

std::string all_stored_plans(const Print& print)
{
    std::string result;
    for (const LayerTools& tools : print.tool_ordering())
        result += plan_identity(tools.wiping_extrusions().flush_receiver_plan());
    return result;
}

const LayerTools* event_at(const Print& print, double z)
{
    for (const LayerTools& tools : print.tool_ordering())
        if (std::abs(tools.print_z - z) <= EPSILON)
            return &tools;
    return nullptr;
}

LockedZagSkeletonGroupsByRegion ample_trial_model(const DensityPlanningLayer& context)
{
    LockedZagSkeletonGroupsByRegion groups;
    for (const LayerRegion* region : context.model_regions())
        groups[region].push_back({1000., 1000., 8}); // One proved two-point extrusion leaf.
    return groups;
}

// Failure output must distinguish native generation with no support from a
// generated group rejected by its source proof or an event's actual tool window.
// This is inspection only: it never fills in tags, finalizes metadata, or grants
// an obligation-free descriptor to make a test positive.
std::string native_tree_diagnostics(const Print& print)
{
    std::ostringstream text;
    text << std::setprecision(17);
    for (std::size_t object_index = 0; object_index < print.objects().size(); ++object_index) {
        const PrintObject& object = *print.objects()[object_index];
        text << "object=" << object_index << " support_layers=" << object.support_layers().size()
             << " branch_diameter=" << object.config().tree_support_branch_diameter.value << '\n';
        for (const SupportLayer* layer : object.support_layers()) {
            text << "z=" << layer->print_z << " roots=" << layer->support_fills.size()
                 << " metadata=" << bool(layer->tree_receiver_metadata);
            if (layer->tree_receiver_metadata)
                text << " finalized=" << layer->tree_receiver_metadata->finalized
                     << " generation=" << layer->tree_receiver_metadata->source_generation;
            for (std::size_t index = 0; index < layer->support_fills.size(); ++index) {
                if (layer->support_fills.support_flush_source(index) != SupportFlushPathSource::TreeBodyInfill)
                    continue;
                text << " body[" << index;
                if (const auto* descriptor = tree_receiver_descriptor(*layer, index))
                    text << ":node=" << descriptor->node_type << ":dependency=" << int(descriptor->dependency)
                         << ":detachable=" << descriptor->detachable
                         << ":generated_flags=" << std::uint32_t(descriptor->generation_rejections)
                         << ":final_flags=" << std::uint32_t(descriptor->finalization_rejections)
                         << ":predecessors=" << descriptor->predecessors.size();
                else
                    text << ":missing_descriptor";
                text << ']';
            }
            text << '\n';
        }
    }
    text << qualification_audit_comments(print, print.tool_ordering());
    return text.str();
}

ExtrusionPath* first_path(ExtrusionEntity& entity)
{
    if (auto* path = dynamic_cast<ExtrusionPath*>(&entity)) return path;
    if (auto* loop = dynamic_cast<ExtrusionLoop*>(&entity)) return loop->paths.empty() ? nullptr : &loop->paths.front();
    if (auto* multi = dynamic_cast<ExtrusionMultiPath*>(&entity)) return multi->paths.empty() ? nullptr : &multi->paths.front();
    if (auto* collection = dynamic_cast<ExtrusionEntityCollection*>(&entity))
        for (ExtrusionEntity* child : collection->entities)
            if (child != nullptr)
                if (ExtrusionPath* path = first_path(*child)) return path;
    return nullptr;
}

void restore_native_test_sources(Print& print)
{
    auto& ordering = const_cast<ToolOrdering&>(print.tool_ordering());
    ordering.clear();
    for (PrintObject* object : print.objects()) {
        for (SupportLayer* layer : object->support_layers()) finalize_tree_receiver_metadata(*layer);
    }
    ordering = ToolOrdering(print, -1, false);
    plan_receivers(print, ordering);
}

// Check every physical member, not only a multi-root program's anchor key.
// Complete events own each physical root once across the canonical-Z event.
// Incomplete forecast rows are capacity evidence whose ownership was returned.
void check_layer_budget_and_ownership(const LayerPlan& plan)
{
    std::set<ReceiverKey> physical;
    for (const auto& transition : plan.transitions) {
        double assigned = 0.;
        CHECK(transition.external_mm3 >= transition.external_min_mm3);
        CHECK(transition.external_mm3 == Approx(std::max(transition.external_min_mm3,
            transition.required_mm3 - transition.internal_credit_mm3)).margin(1e-6));
        for (const auto& receiver : transition.receivers) {
            CHECK(receiver.credit_mm3 > 0.);
            assigned += receiver.credit_mm3;
            if (transition.full_internal_coverage())
                for (const auto& key : receiver.physical_keys()) CHECK(physical.insert(key).second);
        }
        CHECK(assigned == Approx(transition.internal_credit_mm3).margin(1e-6));
        CHECK(transition.required_mm3 == Approx(transition.external_mm3 + assigned).margin(1e-6));
    }
}

std::size_t check_native_program_recipe(const Print& print, const LayerTools& tools,
                                       const TransitionPlan& transition, const ReceiverReservation& receiver)
{
    REQUIRE(receiver.support_source == SupportReceiverSource::TreeProgram);
    REQUIRE(receiver.object != nullptr);
    REQUIRE(receiver.support_layer != nullptr);
    const PrintObject* source = receiver.object->get_shared_support_object();
    if (source == nullptr) source = receiver.object;
    REQUIRE(receiver.support_layer->object() == source);
    REQUIRE(std::find(receiver.object->support_layers().begin(), receiver.object->support_layers().end(),
                      receiver.support_layer) != receiver.object->support_layers().end());
    REQUIRE(receiver.support_layer->tree_receiver_metadata != nullptr);
    REQUIRE(receiver.support_layer->tree_receiver_metadata->native_continuity != nullptr);
    REQUIRE(receiver.source_generation != 0);
    const auto* program = tree_receiver_program(*receiver.support_layer, receiver.support_program_id,
                                               receiver.source_generation);
    REQUIRE(program != nullptr);
    CHECK(program->admission == TreeProgramAdmission::NativeResearch);
    CHECK(program->obligations == tree_program_effective_rejections(*program));
    CHECK(program->foundation_proven);
    CHECK(receiver.support_program_fingerprint == program->geometry_fingerprint);
    REQUIRE_FALSE(receiver.support_members.empty());
    REQUIRE(receiver.support_members.size() == program->members.size());
    CHECK(receiver.source_entity_index == receiver.support_members.front().root_index);
    CHECK(receiver.entity == receiver.support_members.front().entity);
    REQUIRE(receiver.tree_predecessors.size() == program->external_predecessors.size());
    // Owned native walls are members, not invented old-tool prerequisites.
    // Do not require original < incoming for a self-contained whole program.
    std::size_t walls = 0;
    double printed = 0., credited = 0.;
    for (std::size_t i = 0; i < receiver.support_members.size(); ++i) {
        const auto& actual = receiver.support_members[i];
        const auto& expected = program->members[i];
        CHECK(actual.root_index == expected.root_index);
        REQUIRE(actual.root_index < receiver.support_layer->support_fills.size());
        CHECK(actual.entity == expected.entity);
        CHECK(actual.entity == receiver.support_layer->support_fills.entities[actual.root_index]);
        CHECK(actual.geometry_fingerprint == expected.geometry_fingerprint);
        CHECK(actual.geometry_fingerprint == tree_support_entity_fingerprint(*actual.entity));
        CHECK(receiver.support_layer->support_fills.support_flush_source(actual.root_index) == expected.source);
        CHECK(actual.is_wall == (expected.source == SupportFlushPathSource::TreeBranchShell));
        CHECK(actual.available_credit_mm3 > 0.);
        CHECK(actual.credit_mm3 >= 0.);
        CHECK(actual.credit_mm3 <= actual.available_credit_mm3 + 1e-6);
        if (i != 0) CHECK(receiver.support_members[i - 1].root_index < actual.root_index);
        walls += actual.is_wall ? 1 : 0;
        printed += actual.expected_print_mm3;
        credited += actual.credit_mm3;
    }
    CHECK(printed == Approx(receiver.expected_print_mm3).margin(1e-6));
    CHECK(credited == Approx(receiver.credit_mm3).margin(1e-6));
    REQUIRE(program->protection != nullptr);
    CHECK(receiver.tree_protection_window.geometry_fingerprint == program->protection->geometry_fingerprint);
    CHECK(receiver.tree_protection_window.roots.size() == program->protection->roots.size());
    CHECK(validate_tree_receiver_program(*receiver.object, *receiver.support_layer, receiver.support_program_id,
        receiver.source_generation, receiver.support_program_fingerprint));
    CHECK(validate_tree_protection_reservation(print, tools, receiver, transition.new_filament_id));
    return walls;
}

} // namespace

TEST_CASE("Model remainder planning retains native support without proposing support density changes",
          "[SupportDensityRemoval][NativeTree]")
{
    const char* style = GENERATE("tree_strong", "tree_hybrid");
    INFO("native-only support style " << style);
    NativeTreeJointFixture fixture(style);
    restore_native_test_sources(fixture.print);
    const auto geometry = tree_geometry(fixture.print);
    const auto stored = all_stored_plans(fixture.print);
    const auto plan = FillTower::plan_model_density(fixture.print, fixture.print.tool_ordering());
    REQUIRE_FALSE(plan.event_targets.empty());
    // Existing model infill may already cover the remainder without an override.
    CHECK(tree_geometry(fixture.print) == geometry);
    CHECK(all_stored_plans(fixture.print) == stored);
    NativeTreeJointFixture native_control(style, true, false);
    CHECK(tree_geometry(native_control.print) == geometry);
    std::size_t native_receivers = 0, model_remainders = 0;
    for (const auto& context : density_planning_layers(fixture.print, fixture.print.tool_ordering())) {
        const auto native = context.evaluate({});
        const auto with_model = context.evaluate(ample_trial_model(context));
        REQUIRE(native.transitions.size() == with_model.transitions.size());
        for (std::size_t i = 0; i < native.transitions.size(); ++i) {
            const auto& before = native.transitions[i];
            const auto& after = with_model.transitions[i];
            CHECK(after.native_tree_credit_mm3() == Approx(before.native_tree_credit_mm3()).margin(1e-6));
            if (before.native_tree_credit_mm3() > 0.) ++native_receivers;
            if (before.external_mm3 > after.external_mm3 + 1e-6) ++model_remainders;
        }
    }
    CHECK(native_receivers > 0);
    CHECK(model_remainders > 0);
}

TEST_CASE("Native Strong and Hybrid fixed programs retain complete recipes in model-density trials",
          "[FlushReceiver][TreeJointDensity][NativeTree]")
{
    const char* style = GENERATE("tree_strong", "tree_hybrid");
    INFO("native tree joint style " << style);
    NativeTreeJointFixture fixture(style);
    restore_native_test_sources(fixture.print);
    REQUIRE(automatic_no_wipe_tower_mode_enabled(fixture.print));
    REQUIRE(FillTower::model_density_mode_enabled(fixture.print));
    for (const PrintObject* object : fixture.print.objects()) {
        CHECK_FALSE(object->config().flush_into_objects.value);
        CHECK_FALSE(object->config().flush_into_infill.value);
        CHECK(object->config().flush_into_support.value);
        CHECK(object->config().flush_into_skeleton.value);
    }
    const auto density_plan = FillTower::plan_model_density(fixture.print, fixture.print.tool_ordering());
    REQUIRE_FALSE(density_plan.event_targets.empty());
    for (const auto& target : density_plan.event_targets) {
        CHECK(target.expected_required_mm3 == Approx(80.));
        CHECK(target.expected_floor_mm3 == Approx(0.));
    }
    const std::string geometry = tree_geometry(fixture.print);
    const std::string stored = all_stored_plans(fixture.print);
    const auto contexts = density_planning_layers(fixture.print, fixture.print.tool_ordering());
    REQUIRE_FALSE(contexts.empty());
    std::size_t tree_groups = 0, owned_wall_members = 0, virtual_model_groups = 0;
    std::set<std::size_t> instances;
    for (const DensityPlanningLayer& context : contexts) {
        const LayerTools* tools = event_at(fixture.print, context.print_z());
        REQUIRE(tools != nullptr);
        // Real-source baseline must agree with final allocation, not a volume
        // sum or a different forecast-only greedy selection policy.
        CHECK(plan_identity(context.evaluate_current_model()) == plan_identity(tools->wiping_extrusions().flush_receiver_plan()));
        const auto predicted = context.evaluate(ample_trial_model(context));
        CHECK(plan_identity(context.evaluate(ample_trial_model(context))) == plan_identity(predicted));
        // A caller may provide nominal volume without a proved E5 step count.
        // Unknown is not perfect output: such model groups lend zero credit,
        // while native fixed support remains independently eligible.
        auto unknown_counts = ample_trial_model(context);
        for (auto& region : unknown_counts)
            for (auto& metrics : region.second)
                metrics.e_quantization_steps = 0;
        for (const auto& transition : context.evaluate(unknown_counts).transitions)
            for (const auto& receiver : transition.receivers)
                CHECK(receiver.kind != ReceiverKind::Skeleton);
        check_layer_budget_and_ownership(predicted);
        for (const auto& transition : predicted.transitions) {
            CHECK(transition.required_mm3 == Approx(transition.external_mm3 + transition.internal_credit_mm3).margin(1e-6));
            for (const auto& receiver : transition.receivers) {
                if (receiver.kind == ReceiverKind::Skeleton) {
                    ++virtual_model_groups;
                    CHECK(receiver.entity == nullptr); // Never an executable reservation.
                    continue;
                }
                if (receiver.support_source != SupportReceiverSource::TreeProgram) continue;
                ++tree_groups;
                instances.insert(receiver.instance_id);
                owned_wall_members += check_native_program_recipe(fixture.print, *tools, transition, receiver);
            }
        }
    }
    REQUIRE(tree_groups > 0);
    REQUIRE(owned_wall_members > 0);
    REQUIRE(virtual_model_groups > 0);
    REQUIRE(instances.size() == 2);
    CHECK(tree_geometry(fixture.print) == geometry);
    CHECK(all_stored_plans(fixture.print) == stored);
    // A real tower-enabled native slice is the off-mode geometry control.
    // Do not use a removed experimental flag as a hidden baseline switch.
    NativeTreeJointFixture baseline(style, true, false);
    CHECK_FALSE(automatic_no_wipe_tower_mode_enabled(baseline.print));
    CHECK_FALSE(FillTower::model_density_mode_enabled(baseline.print));
    CHECK(tree_geometry(baseline.print) == geometry);
}

TEST_CASE("Independent native Hybrid sources retain whole-program and strict legacy fallback contracts",
          "[FlushReceiver][TreeJointDensity][IndependentTree]")
{
    const bool legacy_fallback = GENERATE(false, true);
    INFO("explicit strict legacy fallback " << legacy_fallback);
    NativeTreeJointFixture fixture("tree_hybrid", false);
    // Rebuild native source receipts to verify the strict fallback independently.
    restore_native_test_sources(fixture.print);
    const std::string geometry = tree_geometry(fixture.print);
    if (legacy_fallback) {
        // This branch intentionally lacks the native research receipt. It must
        // use the existing STRICT proof/fallback, never manufacture a new
        // receipt, erase cooling facts or disable the program-first allocator.
        for (const auto* object : fixture.print.objects())
            for (const auto* source : object->support_layers())
                if (source->tree_receiver_metadata) source->tree_receiver_metadata->native_continuity.reset();
        for (const auto* object : fixture.print.objects())
            for (const auto* source : object->support_layers())
                finalize_tree_receiver_metadata(*const_cast<SupportLayer*>(source));
    }
    ToolOrdering ordering(fixture.print, -1, false);
    plan_receivers(fixture.print, ordering);
    std::size_t independent = 0;
    for (const auto& context : density_planning_layers(fixture.print, ordering)) {
        const auto predicted = context.evaluate({});
        check_layer_budget_and_ownership(predicted);
        const auto& tools = ordering.tools_for_layer(context.print_z());
        for (const auto& transition : predicted.transitions)
            for (const auto& receiver : transition.receivers) {
                if (!legacy_fallback && receiver.support_source == SupportReceiverSource::TreeProgram) {
                    check_native_program_recipe(fixture.print, tools, transition, receiver);
                    if (std::any_of(receiver.support_members.begin(), receiver.support_members.end(),
                                    [](const SupportProgramMemberReservation& member) { return member.is_wall; })) continue;
                    REQUIRE(receiver.tree_predecessors.empty());
                    for (const auto& member : receiver.support_members) {
                        const auto* descriptor = tree_receiver_descriptor(*receiver.support_layer, member.root_index);
                        REQUIRE(descriptor != nullptr);
                        CHECK(descriptor->dependency == TreeReceiverDependency::None);
                    }
                    ++independent;
                } else if (legacy_fallback && receiver.support_source == SupportReceiverSource::TreeInterior) {
                    ++independent;
                    const auto* descriptor = tree_receiver_descriptor(*receiver.support_layer, receiver.source_entity_index);
                    REQUIRE(descriptor != nullptr);
                    CHECK(descriptor->dependency == TreeReceiverDependency::None);
                    CHECK(receiver.tree_predecessors.empty());
                    CHECK(receiver.source_generation != 0);
                    CHECK(receiver.tree_protection_window.source_generation == receiver.source_generation);
                    CHECK(validate_tree_protection_reservation(fixture.print, tools, receiver, transition.new_filament_id));
                }
            }
    }
    INFO(native_tree_diagnostics(fixture.print));
    REQUIRE(independent > 0);
    CHECK(tree_geometry(fixture.print) == geometry);
}

TEST_CASE("Tree density forecasts reject missing or stale real-source proof even with ample simulated model capacity",
          "[FlushReceiver][TreeJointDensity][TreeProof]")
{
    const char* damage = GENERATE("metadata", "generation", "source", "wall");
    INFO("tree forecast corruption " << damage);
    // Use the broad, short Strong positive for every corruption branch. The
    // narrow Hybrid produced zero support layers in the failed source branch,
    // before mutation, so that run did not exercise stale-proof rejection.
    NativeTreeJointFixture fixture("tree_strong");
    ReceiverReservation sample;
    bool found = false;
    // Copy a value recipe out of the temporary contexts before corrupting the
    // source. Existing contexts are immutable-lifetime objects and are discarded.
    unsigned int incoming = 0;
    for (const auto& context : density_planning_layers(fixture.print, fixture.print.tool_ordering())) {
        if (context.model_regions().empty()) continue; // Exercise the ample-model replacement too.
        for (const auto& transition : context.evaluate({}).transitions)
            for (const auto& receiver : transition.receivers)
                if (!found && receiver.support_source == SupportReceiverSource::TreeProgram &&
                    std::any_of(receiver.support_members.begin(), receiver.support_members.end(),
                                [](const SupportProgramMemberReservation& member) { return member.is_wall; })) {
                    sample = receiver;
                    incoming = transition.new_filament_id;
                    found = true;
                }
    }
    INFO(native_tree_diagnostics(fixture.print));
    REQUIRE(found);
    auto* layer = const_cast<SupportLayer*>(sample.support_layer);
    REQUIRE(layer != nullptr);
    const LayerTools* source_tools = event_at(fixture.print, layer->print_z);
    REQUIRE(source_tools != nullptr);
    CHECK(validate_tree_protection_reservation(fixture.print, *source_tools, sample, incoming));
    const std::string stored = all_stored_plans(fixture.print);
    const std::string before_geometry = tree_geometry(fixture.print);
    if (std::string(damage) == "metadata") {
        layer->tree_receiver_metadata.reset();
    } else if (std::string(damage) == "generation") {
        REQUIRE(layer->tree_receiver_metadata != nullptr);
        ++layer->tree_receiver_metadata->source_generation;
    } else if (std::string(damage) == "source") {
        layer->support_fills.set_support_flush_source(sample.source_entity_index, sample.source_entity_index + 1,
                                                     SupportFlushPathSource::Unknown);
    } else {
        const auto wall = std::find_if(sample.support_members.begin(), sample.support_members.end(),
            [](const SupportProgramMemberReservation& member) { return member.is_wall; });
        REQUIRE(wall != sample.support_members.end());
        ExtrusionPath* path = first_path(*layer->support_fills.entities[wall->root_index]);
        REQUIRE(path != nullptr);
        REQUIRE_FALSE(path->polyline.points.empty());
        path->polyline.points.front().x() += 1; // Even a one-unit stale wall must invalidate its seal.
    }
    CHECK_FALSE(validate_tree_protection_reservation(fixture.print, *source_tools, sample, incoming));
    std::size_t affected_events = 0, rejection_checks = 0, replacement_model_groups = 0;
    for (const auto& context : density_planning_layers(fixture.print, fixture.print.tool_ordering())) {
        if (std::abs(context.print_z() - layer->print_z) > EPSILON) continue;
        ++affected_events;
        const auto fixed_only = context.evaluate({});
        check_layer_budget_and_ownership(fixed_only);
        for (const auto& transition : fixed_only.transitions) {
            CHECK(transition.internal_credit_mm3 == Approx(0.).margin(1e-6));
            CHECK(transition.external_mm3 == Approx(transition.required_mm3).margin(1e-6));
        }
        const auto predicted = context.evaluate(ample_trial_model(context));
        check_layer_budget_and_ownership(predicted);
        rejection_checks += predicted.qualification_audit.count(QualificationReason::TreeMetadataMissing) +
                            predicted.qualification_audit.count(QualificationReason::TreeProtectionIdentity) +
                            predicted.qualification_audit.count(QualificationReason::TreeIdentityBinding);
        for (const auto& transition : predicted.transitions)
            for (const auto& receiver : transition.receivers) {
                CHECK_FALSE((receiver.kind == ReceiverKind::SupportBody && receiver.support_layer == layer));
                if (receiver.kind == ReceiverKind::Skeleton) {
                    ++replacement_model_groups;
                    CHECK(receiver.entity == nullptr);
                }
            }
    }
    REQUIRE(affected_events > 0);
    REQUIRE(rejection_checks > 0);
    REQUIRE(replacement_model_groups > 0);
    CHECK(all_stored_plans(fixture.print) == stored); // A trial never republishes the actual ledger.
    if (std::string(damage) != "wall") CHECK(tree_geometry(fixture.print) == before_geometry);
}

TEST_CASE("Native shared tree followers receive independent physical credit from their canonical source",
          "[FlushReceiver][TreeJointDensity][SharedTree]")
{
    const char* style = GENERATE("tree_hybrid", "tree_strong", "tree_slim");
    INFO("shared native tree style " << style);
    SharedNativeTreeJointFixture fixture(style);
    PrintObject* follower = fixture.follower();
    const PrintObject* representative = follower->get_shared_support_object();
    REQUIRE(follower->get_shared_object() == nullptr);
    REQUIRE(follower->layers().front() != representative->layers().front());
    REQUIRE(follower->layers().front()->regions().front() != representative->layers().front()->regions().front());
    REQUIRE(representative != nullptr);
    REQUIRE_FALSE(follower->support_layers().empty());
    REQUIRE(follower->support_layers().size() == representative->support_layers().size());
    for (std::size_t i = 0; i < follower->support_layers().size(); ++i) {
        CHECK(follower->support_layers()[i] == representative->support_layers()[i]);
        CHECK(follower->support_layers()[i]->object() == representative);
    }
    const auto geometry = tree_geometry(fixture.print);
    const auto stored = all_stored_plans(fixture.print);
    const auto contexts = density_planning_layers(fixture.print, fixture.print.tool_ordering());
    REQUIRE_FALSE(contexts.empty());
    std::size_t representative_claims = 0, follower_claims = 0;
    for (const auto& context : contexts) {
        const auto predicted = context.evaluate({});
        check_layer_budget_and_ownership(predicted);
        const LayerTools* tools = event_at(fixture.print, context.print_z());
        REQUIRE(tools != nullptr);
        CHECK(plan_identity(context.evaluate_current_model()) ==
              plan_identity(tools->wiping_extrusions().flush_receiver_plan()));
        std::vector<double> representative_credit(representative->instances().size(), 0.);
        std::vector<double> follower_credit(follower->instances().size(), 0.);
        for (const auto& transition : predicted.transitions) {
            CHECK(transition.required_mm3 == Approx(1000000.));
            CHECK(transition.external_mm3 > 0.);
            for (const auto& receiver : transition.receivers) {
                if (receiver.support_source != SupportReceiverSource::TreeProgram) continue;
                REQUIRE(receiver.object != nullptr);
                REQUIRE(receiver.object_id < fixture.print.objects().size());
                CHECK(fixture.print.objects()[receiver.object_id] == receiver.object);
                REQUIRE(receiver.instance_id < receiver.object->instances().size());
                check_native_program_recipe(fixture.print, *tools, transition, receiver);
                CHECK(receiver.source_layer == receiver.support_layer);
                CHECK(receiver.source_layer_id == receiver.support_layer->id());
                for (const auto& member : receiver.support_members)
                    CHECK(member.credit_mm3 == Approx(member.available_credit_mm3).margin(1e-6));
                if (receiver.object == representative) {
                    ++representative_claims;
                    representative_credit[receiver.instance_id] += receiver.credit_mm3;
                } else if (receiver.object == follower) {
                    ++follower_claims;
                    follower_credit[receiver.instance_id] += receiver.credit_mm3;
                } else {
                    FAIL("Native tree reservation lost the actual shared object identity");
                }
            }
        }
        REQUIRE_FALSE(representative_credit.empty());
        for (double credit : representative_credit)
            CHECK(credit == Approx(representative_credit.front()).margin(1e-6));
        for (double credit : follower_credit)
            CHECK(credit == Approx(representative_credit.front()).margin(1e-6));
    }
    INFO(native_tree_diagnostics(fixture.print));
    REQUIRE(representative_claims > 0);
    REQUIRE(follower_claims > 0);
    CHECK(tree_geometry(fixture.print) == geometry);
    CHECK(all_stored_plans(fixture.print) == stored);
}

TEST_CASE("Shared tree aliases reject changed follower config or stale canonical source evidence",
          "[FlushReceiver][TreeJointDensity][SharedTree][TreeProof]")
{
    const char* damage = GENERATE("follower_config", "follower_spacing", "both_spacing", "metadata", "geometry", "stack",
                                  "detached", "reordered_stack");
    INFO("shared tree corruption " << damage);
    SharedNativeTreeJointFixture fixture("tree_strong");
    PrintObject* follower = fixture.follower();
    const PrintObject* representative = follower->get_shared_support_object();
    REQUIRE(follower->get_shared_object() == nullptr);
    REQUIRE(follower->layers().front() != representative->layers().front());
    REQUIRE(follower->layers().front()->regions().front() != representative->layers().front()->regions().front());
    REQUIRE(representative != nullptr);
    ReceiverReservation sample;
    unsigned int incoming = 0;
    bool found = false;
    // Release every immutable oracle before changing its source evidence.
    for (const auto& context : density_planning_layers(fixture.print, fixture.print.tool_ordering()))
        for (const auto& transition : context.evaluate({}).transitions)
            for (const auto& receiver : transition.receivers)
                if (!found && receiver.object == follower &&
                    receiver.support_source == SupportReceiverSource::TreeProgram) {
                    sample = receiver;
                    incoming = transition.new_filament_id;
                    found = true;
                }
    INFO(native_tree_diagnostics(fixture.print));
    REQUIRE(found);
    const LayerTools* tools = event_at(fixture.print, sample.support_layer->print_z);
    REQUIRE(tools != nullptr);
    REQUIRE(validate_tree_receiver_program(*follower, *sample.support_layer, sample.support_program_id,
        sample.source_generation, sample.support_program_fingerprint));
    REQUIRE(validate_tree_protection_reservation(fixture.print, *tools, sample, incoming));
    const auto unrelated = std::find_if(fixture.print.objects().begin(), fixture.print.objects().end(),
        [follower, representative](const PrintObject* object) { return object != follower && object != representative; });
    REQUIRE(unrelated != fixture.print.objects().end());
    CHECK_FALSE(validate_tree_receiver_program(**unrelated, *sample.support_layer, sample.support_program_id,
        sample.source_generation, sample.support_program_fingerprint));
    REQUIRE_FALSE(fixture.source.print.objects().empty());
    CHECK_FALSE(validate_tree_receiver_program(*fixture.source.print.objects().front(), *sample.support_layer,
        sample.support_program_id, sample.source_generation, sample.support_program_fingerprint));
    const auto stored = all_stored_plans(fixture.print);
    auto* layer = const_cast<SupportLayer*>(sample.support_layer);
    if (std::string(damage) == "follower_config") {
        const_cast<PrintObjectConfig&>(follower->config()).support_filament.value = 1;
    } else if (std::string(damage) == "follower_spacing" || std::string(damage) == "both_spacing") {
        const_cast<PrintObjectConfig&>(follower->config()).support_base_pattern_spacing.value += 0.125;
        if (std::string(damage) == "both_spacing")
            const_cast<PrintObjectConfig&>(follower->get_shared_support_object()->config()).support_base_pattern_spacing.value += 0.125;
    } else if (std::string(damage) == "detached") {
        follower->clear_shared_object();
    } else if (std::string(damage) == "reordered_stack") {
        REQUIRE(follower->support_layers().size() > 1);
        std::swap(follower->support_layers()[0], follower->support_layers()[1]);
    } else if (std::string(damage) == "metadata") {
        layer->tree_receiver_metadata.reset();
    } else if (std::string(damage) == "geometry") {
        REQUIRE_FALSE(sample.support_members.empty());
        ExtrusionPath* path = first_path(*layer->support_fills.entities[sample.support_members.front().root_index]);
        REQUIRE(path != nullptr);
        REQUIRE_FALSE(path->polyline.points.empty());
        path->polyline.points.front().x() += 1;
    } else {
        const auto& stack = follower->get_shared_support_object()->support_layers();
        const auto other = std::find_if(stack.begin(), stack.end(),
            [layer](const SupportLayer* source) { return source != layer; });
        REQUIRE(other != stack.end());
        (*other)->height += 0.001; // A different layer still belongs to the producer's immutable stack.
    }
    CHECK_FALSE(validate_tree_receiver_program(*follower, *sample.support_layer, sample.support_program_id,
        sample.source_generation, sample.support_program_fingerprint));
    CHECK_FALSE(validate_tree_protection_reservation(fixture.print, *tools, sample, incoming));
    if (std::string(damage) == "detached") {
        // Detaching invalidates slicing/ZAA state; planning resumes after process().
        CHECK(validate_tree_receiver_program(*representative, *sample.support_layer, sample.support_program_id,
            sample.source_generation, sample.support_program_fingerprint));
        CHECK(all_stored_plans(fixture.print) == stored);
        return;
    }
    std::size_t affected_events = 0, representative_claims = 0;
    for (const auto& context : density_planning_layers(fixture.print, fixture.print.tool_ordering())) {
        if (std::abs(context.print_z() - layer->print_z) > EPSILON) continue;
        ++affected_events;
        const auto predicted = context.evaluate({});
        check_layer_budget_and_ownership(predicted);
        for (const auto& transition : predicted.transitions)
            for (const auto& receiver : transition.receivers) {
                if (receiver.support_source != SupportReceiverSource::TreeProgram) continue;
                CHECK(receiver.object != follower);
                if (receiver.object == representative) ++representative_claims;
            }
    }
    REQUIRE(affected_events > 0);
    if (std::string(damage) == "follower_config" || std::string(damage) == "follower_spacing" ||
        std::string(damage) == "detached" || std::string(damage) == "reordered_stack")
        REQUIRE(representative_claims > 0);
    if (std::string(damage) == "both_spacing") CHECK(representative_claims == 0);
    CHECK(all_stored_plans(fixture.print) == stored);
}

TEST_CASE("Shared tree proof rejects changes to native width clearance area and brim inputs",
          "[FlushReceiver][TreeJointDensity][SharedTreeConfig]")
{
    const char* key = GENERATE("line_width", "thick_bridges", "minimum_support_area", "brim_object_gap");
    const bool both = GENERATE(false, true);
    INFO("native source setting=" << key << " mutate canonical too=" << both);
    SharedNativeTreeJointFixture fixture("tree_slim");
    PrintObject* follower = fixture.follower();
    const PrintObject* owner = follower->get_shared_support_object();
    ReceiverReservation sample;
    bool found = false;
    for (const auto& context : density_planning_layers(fixture.print, fixture.print.tool_ordering()))
        for (const auto& transition : context.evaluate({}).transitions)
            for (const auto& receiver : transition.receivers)
                if (!found && receiver.object == follower && receiver.support_source == SupportReceiverSource::TreeProgram) {
                    sample = receiver;
                    found = true;
                }
    REQUIRE(found);
    REQUIRE(validate_tree_receiver_program(*follower, *sample.support_layer, sample.support_program_id,
        sample.source_generation, sample.support_program_fingerprint));
    const auto mutate = [key](const PrintObject* object) {
        auto& config = const_cast<PrintObjectConfig&>(object->config());
        if (std::string(key) == "line_width") config.line_width.values.assign(1, FloatOrPercent{0.631, false});
        else if (std::string(key) == "thick_bridges") config.thick_bridges.value = !config.thick_bridges.value;
        else if (std::string(key) == "minimum_support_area") config.minimum_support_area.value += 0.125;
        else config.brim_object_gap.value += 0.125;
    };
    mutate(follower);
    if (both) mutate(owner);
    CHECK_FALSE(validate_tree_receiver_program(*follower, *sample.support_layer, sample.support_program_id,
        sample.source_generation, sample.support_program_fingerprint));
    CHECK(validate_tree_receiver_program(*owner, *sample.support_layer, sample.support_program_id,
        sample.source_generation, sample.support_program_fingerprint) == !both);
}

namespace {
// The real simulator, native whole-group collector and incoming material flows
// supply this test's evidence. Unreachable initial Q exposes unsaturated group
// credit; it is not a guessed user-layer deficit or synthetic metric shortcut.
struct ModelSerializationGuardFixture {
    Model model;
    Print print;
    ModelSerializationGuardFixture()
    {
        const auto resources = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources";
        REQUIRE(boost::filesystem::is_directory(resources));
        set_resources_dir(resources.string());
        auto config = native_tree_joint_config("tree_strong", true, true);
        config.set_deserialize_strict("enable_support", "0");
        config.set_deserialize_strict("sparse_infill_density", "5%");
        config.set_deserialize_strict("minimum_skeleton_infill_density", "5%");
        config.set_deserialize_strict("filament_flow_ratio", "0.95,1.05");
        config.set_deserialize_strict("print_flow_ratio", "1.1");
        config.set_deserialize_strict("filament_diameter", "1.75,2.85");
        config.set_deserialize_strict("flush_volumes_matrix", "0,1000000,1000000,0");
        for (int index = 0; index < 2; ++index) {
            auto* object = model.add_object();
            object->name = "serialization-model-" + std::to_string(index);
            object->add_volume(make_cube(index == 0 ? 16. : 10., 12., 1.6))
                ->config.set_key_value("extruder", new ConfigOptionInt(index + 1));
            object->add_instance()->set_offset(Vec3d(30. + 70. * index, 30., 0.));
            if (index == 0) object->add_instance()->set_offset(Vec3d(65., 30., 0.));
        }
        print.apply(model, config);
        print.set_status_silent();
        print.process();
        REQUIRE(allocation_eligibility(print));
        for (const auto* object : print.objects()) REQUIRE(object->support_layers().empty());
    }
};

LockedZagSkeletonGroupsByRegion real_trial_groups(const DensityPlanningLayer& context, float density)
{
    LockedZagSkeletonGroupsByRegion result;
    for (const Layer* layer : context.model_layers()) {
        LockedZagSkeletonSimulation simulation(*layer, false);
        for (auto& entry : simulation.simulate_groups(density)) {
            auto& groups = result[entry.first];
            groups.insert(groups.end(), entry.second.begin(), entry.second.end());
        }
    }
    return result;
}
}

TEST_CASE("Growth forecast allowance uses real E5 bounds without changing nominal or native credit",
          "[FlushReceiver][TreeJointDensity][ModelSerializationGuard]")
{
    ModelSerializationGuardFixture fixture;
    const std::string stored = all_stored_plans(fixture.print);
    std::size_t checked = 0;
    for (const auto& context : density_planning_layers(fixture.print, fixture.print.tool_ordering())) {
        const auto groups = real_trial_groups(context, 35.f);
        const auto native = plan_identity(context.evaluate_current_model());
        const auto formal = context.evaluate(groups, DensityModelCreditGuard::FormalOnly);
        const auto guarded = context.evaluate(groups, DensityModelCreditGuard::OneAdditionalSerializationBound);
        REQUIRE(formal.transitions.size() == guarded.transitions.size());
        check_layer_budget_and_ownership(formal);
        check_layer_budget_and_ownership(guarded);
        for (std::size_t index = 0; index < formal.transitions.size(); ++index) {
            const auto& before = formal.transitions[index];
            const auto& after = guarded.transitions[index];
            REQUIRE(before.receivers.size() == after.receivers.size());
            CHECK(before.required_mm3 == after.required_mm3);
            CHECK(before.support_credit_mm3() == after.support_credit_mm3());
            const double diameter = fixture.print.config().filament_diameter.get_at(before.new_filament_id);
            const double physical_area = PI * diameter * diameter / 4.;
            double expected_margin = 0.;
            for (std::size_t root = 0; root < before.receivers.size(); ++root) {
                const auto& original = before.receivers[root];
                const auto& protected_trial = after.receivers[root];
                REQUIRE(original.kind == ReceiverKind::Skeleton);
                REQUIRE(original.region != nullptr);
                CHECK(original.entity == nullptr);
                CHECK(protected_trial.entity == nullptr);
                CHECK_FALSE(original.key() < protected_trial.key());
                CHECK_FALSE(protected_trial.key() < original.key());
                CHECK(original.expected_print_mm3 == protected_trial.expected_print_mm3);
                const auto found = groups.find(original.region);
                REQUIRE(found != groups.end());
                REQUIRE(original.source_entity_index < found->second.size());
                const auto& metrics = found->second[original.source_entity_index];
                REQUIRE(metrics.e_quantization_steps > 0);
                const double margin = double(metrics.e_quantization_steps) * 1e-5 * physical_area;
                // No extra print/filament flow multiplies physical E rounding.
                CHECK(original.credit_mm3 - protected_trial.credit_mm3 == Approx(margin).margin(1e-8));
                expected_margin += margin;
                ++checked;
            }
            CHECK(before.internal_credit_mm3 - after.internal_credit_mm3 == Approx(expected_margin).margin(1e-7));
            CHECK(after.external_mm3 - before.external_mm3 == Approx(expected_margin).margin(1e-7));
        }
        CHECK(plan_identity(context.evaluate_current_model()) == native);
    }
    REQUIRE(checked > 0);
    CHECK(all_stored_plans(fixture.print) == stored);
}

TEST_CASE("Real simulated groups do not call a sub-serialization deficit fully covered",
          "[FlushReceiver][TreeJointDensity][ModelSerializationGuard][TinyGap]")
{
    ModelSerializationGuardFixture fixture;
    LockedZagSkeletonGroupsByRegion groups;
    double selected_z = 0., edge_demand = 0., margin = 0.;
    unsigned old_tool = 0, new_tool = 0;
    {
        const auto contexts = density_planning_layers(fixture.print, fixture.print.tool_ordering());
        for (const auto& context : contexts) {
            auto actual_groups = real_trial_groups(context, 35.f);
            const auto formal = context.evaluate(actual_groups, DensityModelCreditGuard::FormalOnly);
            const auto guarded = context.evaluate(actual_groups, DensityModelCreditGuard::OneAdditionalSerializationBound);
            for (std::size_t index = 0; index < formal.transitions.size(); ++index) {
                const auto& before = formal.transitions[index];
                const auto& after = guarded.transitions[index];
                if (before.internal_credit_mm3 <= 0. || after.internal_credit_mm3 <= 0.) continue;
                margin = before.internal_credit_mm3 - after.internal_credit_mm3;
                if (margin <= 1e-6) continue;
                selected_z = context.print_z();
                edge_demand = before.internal_credit_mm3 - margin / 2.;
                old_tool = before.old_filament_id;
                new_tool = before.new_filament_id;
                groups = std::move(actual_groups);
                break;
            }
            if (!groups.empty()) break;
        }
    } // No immutable oracle remains alive across the demand-only edit.
    REQUIRE_FALSE(groups.empty());
    REQUIRE(edge_demand > 0.);
    auto& matrix = const_cast<PrintConfig&>(fixture.print.config()).flush_volumes_matrix.values;
    REQUIRE(matrix.size() == 4);
    matrix[old_tool * 2 + new_tool] = edge_demand;
    bool verified = false;
    for (const auto& context : density_planning_layers(fixture.print, fixture.print.tool_ordering())) {
        if (std::abs(context.print_z() - selected_z) > EPSILON) continue;
        const auto formal = context.evaluate(groups, DensityModelCreditGuard::FormalOnly);
        const auto guarded = context.evaluate(groups, DensityModelCreditGuard::OneAdditionalSerializationBound);
        const auto* plain = formal.find(old_tool, new_tool);
        const auto* protected_trial = guarded.find(old_tool, new_tool);
        REQUIRE(plain != nullptr);
        REQUIRE(protected_trial != nullptr);
        CHECK(plain->remaining_credit_mm3() == 0.);
        CHECK(plain->external_mm3 == 0.);
        CHECK(protected_trial->remaining_credit_mm3() > 0.);
        CHECK(protected_trial->external_mm3 > 0.);
        CHECK(protected_trial->remaining_credit_mm3() == Approx(margin / 2.).margin(1e-7));
        verified = true;
    }
    REQUIRE(verified);
}

TEST_CASE("Growth-only model allowance cannot discount fixed native tree programs",
          "[FlushReceiver][TreeJointDensity][ModelSerializationGuard]")
{
    NativeTreeJointFixture fixture("tree_strong");
    const std::string geometry = tree_geometry(fixture.print);
    std::size_t fixed = 0;
    for (const auto& context : density_planning_layers(fixture.print, fixture.print.tool_ordering())) {
        const auto formal = context.evaluate({}, DensityModelCreditGuard::FormalOnly);
        const auto guarded = context.evaluate({}, DensityModelCreditGuard::OneAdditionalSerializationBound);
        CHECK(plan_identity(guarded) == plan_identity(formal));
        for (const auto& transition : formal.transitions)
            for (const auto& receiver : transition.receivers) {
                CHECK(receiver.kind == ReceiverKind::SupportBody);
                ++fixed;
            }
    }
    REQUIRE(fixed > 0);
    CHECK(tree_geometry(fixture.print) == geometry);
}

TEST_CASE("Region-scoped skeleton simulation preserves complete groups and excludes foreign regions",
          "[FlushReceiver][MergeModelDensity][TreeJointDensity]")
{
    NativeTreeJointFixture fixture("tree_strong");
    const auto geometry = tree_geometry(fixture.print);
    const LayerRegion* foreign = fixture.print.objects().back()->layers().front()->regions().front();
    std::size_t checked = 0;
    for (const Layer* layer : fixture.print.objects().front()->layers()) {
        LockedZagSkeletonSimulation simulation(*layer, false);
        for (float density : {25.f, 100.f}) {
            const auto all = simulation.simulate_groups(density);
            CHECK(simulation.simulate_groups(density, foreign).empty());
            CHECK(simulation.simulate(density, foreign).empty());
            for (const auto& entry : all) {
                const auto selected = simulation.simulate_groups(density, entry.first);
                REQUIRE(selected.size() == 1);
                const auto& groups = selected.at(entry.first);
                REQUIRE(groups.size() == entry.second.size());
                for (std::size_t i = 0; i < groups.size(); ++i) {
                    CHECK(groups[i].extrusion_volume_mm3 == Approx(entry.second[i].extrusion_volume_mm3));
                    CHECK(groups[i].trajectory_length_mm == Approx(entry.second[i].trajectory_length_mm));
                    CHECK(groups[i].e_quantization_steps == entry.second[i].e_quantization_steps);
                }
                ++checked;
            }
        }
    }
    CHECK(checked > 0);
    CHECK(tree_geometry(fixture.print) == geometry);
}


TEST_CASE("Model density refinement leaves an unneeded same-layer region at its structural floor",
          "[FlushReceiver][MergeModelDensity][RegionalDensityRefinement][TreeJointDensity]")
{
    const auto resources = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources";
    REQUIRE(boost::filesystem::is_directory(resources));
    set_resources_dir(resources.string());
    Model model;
    Print print;
    auto config = native_tree_joint_config("tree_strong", true, true);
    config.set_deserialize_strict("flush_volumes_matrix", "0,1000000,0,0");
    // This fixture specifically exercises a host with a protective band.
    config.set_deserialize_strict("filament_colour", "#FFFFFF;#FFFF00");
    auto* object = model.add_object();
    object->name = "same-layer-independent-density";
    TriangleMesh stem = make_cube(4., 14., 3.);
    stem.translate(Vec3f(10.f, 0.f, 0.f));
    TriangleMesh roof = make_cube(24., 14., .8);
    roof.translate(Vec3f(0.f, 0.f, 3.f));
    stem.merge(roof);
    auto* protected_volume = object->add_volume(stem);
    protected_volume->config.set_key_value("extruder", new ConfigOptionInt(1));
    // The protected narrow stem has real sparse surfaces but no hidden receiver
    // area. Uniform growth cannot make its 3 mm skin band spendable capacity.
    protected_volume->config.set_key_value("skin_infill_depth", new ConfigOptionFloat(3.));
    TriangleMesh receiver = make_cube(30., 30., 3.8);
    receiver.translate(Vec3f(35.f, 0.f, 0.f));
    object->add_volume(receiver)->config.set_key_value("extruder", new ConfigOptionInt(2));
    object->add_instance()->set_offset(Vec3d(30., 30., 0.));
    object->ensure_on_bed();
    print.apply(model, config);
    print.set_status_silent();
    print.process();
    REQUIRE(allocation_eligibility(print));
    REQUIRE(print.objects().size() == 1);
    REQUIRE(print.objects().front()->num_printing_regions() == 2);
    REQUIRE(std::any_of(print.objects().front()->support_layers().begin(),
                        print.objects().front()->support_layers().end(),
                        [](const SupportLayer* layer) { return !layer->support_fills.empty(); }));
    const std::string native_support = tree_geometry(print);
    const std::string native_plans = all_stored_plans(print);

    // The initial unreachable demand leaves native geometry intact. Change only
    // the demand for a read-only trial, then restore it before normal apply().
    auto& matrix = const_cast<PrintConfig&>(print.config()).flush_volumes_matrix.values;
    REQUIRE(matrix.size() == 4);
    matrix[1] = 80.;
    const auto plan = FillTower::plan_model_density(print, print.tool_ordering());
    matrix[1] = 1000000.;
    CHECK(tree_geometry(print) == native_support);
    CHECK(all_stored_plans(print) == native_plans);
    // Full-or-zero execution retired unused protected regions when Q was
    // unreachable. A read-only demand edit must not resurrect them; normal
    // config invalidation below rebuilds the eligible geometry and density.
    CHECK_FALSE(plan.density_increased);
    config.set_deserialize_strict("flush_volumes_matrix", "0,80,0,0");
    print.apply(model, config);
    print.process();
    CHECK(tree_geometry(print) == native_support);
    std::set<coord_t> independently_refined_layers;
    for (const Layer* layer : print.objects().front()->layers()) {
        bool protected_at_floor = false, receiver_grew = false;
        for (const LayerRegion* region : layer->regions()) {
            const bool protected_region = region->region().config().skin_infill_depth.value == 3.;
            for (const Surface& surface : region->fill_surfaces.surfaces) {
                const auto* density = print.layer_filament_wipe_packing_sparse_infill_density(*region, surface);
                if (density == nullptr) {
                    if (protected_region && surface.surface_type == stInternal) {
                        // Unused bright hosts release their skin and leave the
                        // receiver pool. No override means the structural floor.
                        const float* skin = print.lockedzag_skin_infill_depth(*region);
                        REQUIRE(skin != nullptr);
                        CHECK(*skin == 0.f);
                        CHECK(region->region().config().sparse_infill_density.value == Approx(20.));
                        protected_at_floor = true;
                    }
                    continue;
                }
                CAPTURE(layer->print_z, protected_region, *density);
                if (protected_region) {
                    CHECK(*density == Approx(20.f));
                    protected_at_floor = true;
                } else if (*density > 20.f) {
                    receiver_grew = true;
                }
            }
        }
        if (protected_at_floor && receiver_grew)
            independently_refined_layers.insert(coord_t(make_density_event_key(layer->print_z, 0, 0, 0).print_z));
    }
    REQUIRE_FALSE(independently_refined_layers.empty());
    std::size_t predicted_covered = 0;
    for (const auto& target : print.flush_receiver_density_targets()) {
        if (!target.selected_target || !target.targeted_for_growth ||
            !independently_refined_layers.count(coord_t(target.key.print_z))) continue;
        CHECK(target.predicted_credit_mm3 == Approx(
            target.expected_required_mm3 - target.expected_floor_mm3).margin(1e-6));
        ++predicted_covered;
    }
    REQUIRE(predicted_covered > 0);

    std::size_t actually_covered = 0;
    for (const auto& target : print.flush_receiver_density_targets()) {
        if (!target.selected_target || !target.targeted_for_growth ||
            !independently_refined_layers.count(coord_t(target.key.print_z))) continue;
        CHECK(target.actual_matched);
        CHECK(target.actual_covered);
        ++actually_covered;
    }
    REQUIRE(actually_covered > 0);
    for (const LayerTools& tools : print.tool_ordering())
        check_layer_budget_and_ownership(tools.wiping_extrusions().flush_receiver_plan());
}
