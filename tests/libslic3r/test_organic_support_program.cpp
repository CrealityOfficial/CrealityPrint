#include <catch2/catch.hpp>
#include "libslic3r/Circle.hpp"

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/FDM/FlushReceiver/Plan.hpp"
#include "libslic3r/FDM/FlushReceiver/Program.hpp"
#include "libslic3r/FDM/FlushReceiver/ProgramInternal.hpp"
#include "libslic3r/FDM/FlushReceiver/Support.hpp"
#include "libslic3r/FDM/FlushReceiver/Motion.hpp"
#include "libslic3r/FDM/NoWipeTowerMaterialChange.hpp"
#include "libslic3r/GCode/ToolOrdering.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/support_new/SupportParameters.hpp"
#include "libslic3r/support_new/SupportCommon.hpp"

#include <boost/filesystem.hpp>
#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <tuple>
#include <utility>

using namespace Slic3r;
using namespace Slic3r::FlushReceiver;

namespace {
using Source = SupportFlushPathSource;

ExtrusionPath organic_test_path(ExtrusionRole role = erSupportMaterial, double y = 1.)
{
    ExtrusionPath path(role, .08, .44f, .2f);
    path.polyline = Polyline(Points{Point::new_scale(1., y), Point::new_scale(9., y),
        Point::new_scale(9., y + 1.)});
    return path;
}

ExtrusionPath* organic_first_path(ExtrusionEntity& entity)
{
    if (auto* path = dynamic_cast<ExtrusionPath*>(&entity)) return path;
    if (auto* collection = dynamic_cast<ExtrusionEntityCollection*>(&entity))
        for (auto* child : collection->entities)
            if (child != nullptr)
                if (auto* path = organic_first_path(*child)) return path;
    return nullptr;
}

// This fixture exercises the trusted producer MODULE boundary, not discovery
// of OrganicContour tags. Every eligible bucket is explicitly handed to the
// same record API used by the active post-modulation producer, before capture.
// Real organic generation/export is independently covered by integration tests.
// Guard events intentionally have no Organic metadata: the whole-stack source
// receipt must still distinguish their known-empty partition from unknown data.
struct OrganicProgramFixture {
    Model model;
    Print print;
    PrintObject* object = nullptr;
    SupportLayerPtrs layers;

    explicit OrganicProgramFixture(bool excluded = false, bool automatic = false,
                                   const char* style = "default", bool provenance = true,
                                   double minimum_section_area_mm2 = 16.)
    {
        auto config = DynamicPrintConfig::full_print_config();
        config.set_num_filaments(2);
        config.set_deserialize_strict("prime_tower_toolchange_at_start", "1");
        const std::pair<const char*, const char*> options[] = {
            {"filament_map", "1,1"}, {"filament_map_2", "0,0"}, {"filament_map_mode", "Manual"},
            {"single_extruder_multi_material", "1"}, {"multicolor_method", "0"},
            {"nozzle_diameter", "0.4"}, {"filament_diameter", "1.75,1.75"},
            {"filament_type", "PLA;PLA"}, {"filament_soluble", "0,0"}, {"filament_is_support", "0,0"},
            {"filament_flow_ratio", "1,1"}, {"print_flow_ratio", "1"},
            {"nozzle_temperature", "210,210"}, {"nozzle_temperature_initial_layer", "210,210"},
            {"printer_model", "OrganicProgramUnitTest"}, {"gcode_flavor", "marlin2"},
            {"print_sequence", "by layer"}, {"exclude_object", "0"}, {"flush_into_solid_skeleton", "0"},
            {"timelapse_type", "-1"}, {"time_lapse_gcode", ""},
            {"enable_support", "1"}, {"support_type", "tree(auto)"},
            {"overhang_optimization", "0"}, {"tree_support_organic_validate_repair", "0"},
            {"support_filament", "0"}, {"support_interface_filament", "0"},
            {"support_interface_not_for_body", "0"}, {"raft_layers", "0"},
            {"layer_height", "0.2"}, {"initial_layer_print_height", "0.2"},
            {"independent_support_layer_height", "0"}, {"sparse_infill_density", "0%"},
            {"top_shell_layers", "2"}, {"bottom_shell_layers", "2"},
            {"seam_gap", "0"}, {"enable_arc_fitting", "0"}, {"wipe", "0"},
            {"retraction_length", "0"}, {"retract_length_toolchange", "0"}, {"z_hop", "0"},
            {"brim_type", "no_brim"}, {"skirt_loops", "0"},
            {"flush_volumes_matrix", "0,5,5,0"}, {"flush_multiplier", "1"},
            {"transmittance_matrix", "0,0.8,0.8,0"},
            {"machine_start_gcode", "G90\nM82\nG92 E0\n"}, {"machine_end_gcode", "M400\n"},
            {"before_layer_change_gcode", "; organic program unit\n"}, {"layer_change_gcode", ""},
            {"change_filament_gcode", "T[next_extruder]\nM83\n; FLUSH_START\nG1 E[flush_length] F200\n; FLUSH_END\nG90\nM82\nG92 E0\n"}
        };
        for (const auto& option : options) config.set_deserialize_strict(option.first, option.second);
        config.set_deserialize_strict("support_style", style);
        config.set_deserialize_strict("enable_prime_tower", "0");
        for (int index = 0; index < 2; ++index) {
            auto* item = model.add_object();
            item->add_volume(make_cube(12., 12., 1.6))->config.set_key_value("extruder", new ConfigOptionInt(index + 1));
            item->add_instance()->set_offset(Vec3d(30. + 40. * index, 30., 0.));
        }
        print.apply(model, config);
        print.set_status_silent();
        object = print.get_object(std::size_t(0));
        if (automatic) {
            const auto resources = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources";
            REQUIRE(boost::filesystem::is_directory(resources));
            set_resources_dir(resources.string());
            print.process();
            REQUIRE(allocation_eligibility(print));
            REQUIRE(object->support_layer_count() == 0);
        } else object->slice();
        REQUIRE(SupportParameters(*object).support_style == smsTreeOrganic);

        for (unsigned index = 0; index < 7; ++index) {
            auto* layer = object->add_support_layer(index, index, .2, .2 * (index + 1));
            layers.push_back(layer);
            if (index < 2) {
                layer->support_fills.append(organic_test_path(index == 0 ? erSupportMaterial : erSupportMaterialInterface),
                    index == 0 ? Source::FirstLayerFlange : Source::Interface);
                continue;
            }
            ExtrusionEntityCollection ordered;
            ordered.no_sort = true;
            ordered.append(organic_test_path());
            ordered.append(organic_test_path(erSupportMaterial, 3.));
            layer->support_fills.append(ordered, Source::OrganicContour);
            layer->support_fills.append(organic_test_path(erSupportMaterial, 5.), Source::OrganicContour);
            if (provenance) record_organic_support_body_program(*layer, 0, layer->support_fills.size(), minimum_section_area_mm2,
                TreeReceiverRejection::None);
            if (excluded && index == 3) {
                ExtrusionEntityCollection mixed;
                mixed.no_sort = true;
                mixed.append(organic_test_path(erSupportMaterial, 8.));
                mixed.append(organic_test_path(erSupportMaterialInterface, 10.));
                const auto first = layer->support_fills.size();
                layer->support_fills.append(mixed, Source::Mixed);
                if (provenance) record_organic_support_excluded_roots(*layer, first, layer->support_fills.size());
            }
        }
    }

    void capture() { REQUIRE(capture_native_organic_support_programs(*object)); }

    void capture_tree_source()
    {
        // One source anchor suffices. The neighboring flange/interface events
        // deliberately retain neither Tree nor Organic family metadata.
        auto& anchor = *layers[5];
        anchor.tree_receiver_metadata = std::make_unique<TreeSupportReceiverMetadata>();
        anchor.tree_receiver_metadata->resolved_style = smsTreeOrganic;
        for (const auto* root : anchor.support_fills.entities) {
            TreeReceiverGeneratedEntity record;
            record.entity = root;
            record.source = Source::OrganicContour;
            anchor.tree_receiver_metadata->generated_entities.push_back(record);
        }
        REQUIRE(capture_native_tree_continuity(*object, TreeProgramAdmission::NativeResearch));
        finalize_tree_receiver_metadata(anchor, true);
        REQUIRE(native_tree_continuity_stack_valid(*object, anchor));
    }

    const OrganicSupportProgram& program(std::size_t index = 5) const
    {
        const auto* program = organic_support_program(*layers[index], 1);
        REQUIRE(program != nullptr);
        return *program;
    }

    PrintObjectConfig& config() { return const_cast<PrintObjectConfig&>(object->config()); }

    ReceiverReservation reservation(std::size_t index) const
    {
        const auto& program = this->program(index);
        ReceiverReservation receiver;
        receiver.kind = ReceiverKind::SupportBody;
        receiver.support_source = SupportReceiverSource::OrganicShellProgram;
        receiver.object = object;
        receiver.object_id = 0;
        receiver.instance_id = 0;
        receiver.source_layer = receiver.support_layer = layers[index];
        receiver.source_layer_id = layers[index]->id();
        receiver.source_generation = program.source_generation;
        receiver.support_program_id = program.program_id;
        receiver.support_program_fingerprint = program.geometry_fingerprint;
        receiver.entity = program.members.front().entity;
        receiver.source_entity_index = program.members.front().root_index;
        receiver.original_extruder = 0;
        const double diameter = print.config().filament_diameter.get_at(1);
        const double area = .25 * PI * diameter * diameter;
        double remaining = .5;
        for (const auto& root : program.members) {
            ReceiverRootMetrics metrics;
            REQUIRE(measure_receiver_root(*root.entity, 0., metrics));
            SupportProgramMemberReservation member;
            member.root_index = root.root_index;
            member.entity = root.entity;
            member.geometry_fingerprint = root.geometry_fingerprint;
            member.expected_print_mm3 = metrics.nominal_mm3;
            member.available_credit_mm3 = receiver_available_credit_after_clipping_mm3(metrics.nominal_mm3,
                metrics.seam_clip_loss_mm3, metrics.e_quantization_steps, area);
            REQUIRE(member.available_credit_mm3 > 0.);
            member.credit_mm3 = std::min(remaining, member.available_credit_mm3);
            remaining -= member.credit_mm3;
            receiver.expected_print_mm3 += member.expected_print_mm3;
            receiver.credit_mm3 += member.credit_mm3;
            receiver.support_members.push_back(member);
        }
        REQUIRE(receiver.credit_mm3 > 0.);
        return receiver;
    }
};
} // namespace

TEST_CASE("Organic Default and explicit Organic retain typed complete ordered native roots",
          "[OrganicSupportProgram][OrganicSupportProgramNative]")
{
    const auto* style = GENERATE("default", "organic");
    OrganicProgramFixture fixture(false, false, style);
    const double volume = fixture.layers[5]->support_fills.total_volume();
    fixture.capture();
    const auto& program = fixture.program();
    REQUIRE(program.members.size() == 2);
    CHECK(program.producer == NativeSupportProducer::OrganicTreeBase);
    CHECK(fixture.layers[5]->support_type == stInnerNormal);
    CHECK(fixture.layers[5]->support_fills.total_volume() == Approx(volume));
    const auto* ordered = dynamic_cast<const ExtrusionEntityCollection*>(program.members.front().entity);
    REQUIRE(ordered != nullptr);
    CHECK(ordered->no_sort);
    CHECK(ordered->size() == 2);
    for (std::size_t index = 0; index < program.members.size(); ++index) {
        const auto& member = program.members[index];
        CHECK(member.root_index == index);
        CHECK(member.entity == fixture.layers[5]->support_fills.entities[index]);
        CHECK(member.source == Source::OrganicContour);
        CHECK(member.geometry_fingerprint == support_receiver_entity_fingerprint(*member.entity));
    }
    CHECK(validate_organic_support_program(*fixture.object, *fixture.layers[5], 1,
        program.source_generation, program.geometry_fingerprint));
    CHECK(collect_organic_support_receiver_programs(*fixture.object, *fixture.layers[5]).size() == 1);
    CHECK(collect_ordinary_support_receiver_programs(*fixture.object, *fixture.layers[5]).empty());
    CHECK_FALSE(capture_native_organic_support_programs(*fixture.object));
}

TEST_CASE("Organic sealed configuration sources geometry and generation cannot be reauthorized",
          "[OrganicSupportProgram][OrganicSupportProgramIdentity]")
{
    const int damage = GENERATE(0, 1, 2, 3, 4, 5, 6, 7, 8);
    CAPTURE(damage);
    OrganicProgramFixture fixture;
    fixture.capture();
    const auto generation = fixture.program().source_generation;
    const auto fingerprint = fixture.program().geometry_fingerprint;
    auto& layer = *fixture.layers[5];
    auto& metadata = *layer.organic_receiver_metadata;
    if (damage == 0) fixture.config().support_style.value = smsTreeOrganic; // Same resolved style, different raw producer contract.
    else if (damage == 1) fixture.config().tree_support_organic_validate_repair.value = true;
    else if (damage == 2) layer.support_fills.set_support_flush_source(0, 1, Source::Unknown);
    else if (damage == 3) organic_first_path(*layer.support_fills.entities[0])->width += .01f;
    else if (damage == 4) ++metadata.source_generation;
    else if (damage == 5) metadata.producer = NativeSupportProducer::OrdinaryBase;
    else if (damage == 6) metadata.programs.front().members.pop_back();
    else if (damage == 7) {
        auto& seam = const_cast<PrintRegionConfig&>(fixture.object->all_regions().front().get().config()).seam_gap;
        seam.percent = !seam.percent; // Numerically equal zero still has a distinct unit contract.
    } else std::swap(layer.support_fills.entities[0], layer.support_fills.entities[1]);
    CHECK_FALSE(validate_organic_support_program(*fixture.object, layer, 1, generation, fingerprint));
    CHECK(collect_organic_support_receiver_programs(*fixture.object, layer).empty());
    CHECK_FALSE(capture_native_organic_support_programs(*fixture.object));
}

TEST_CASE("Organic pre-capture configuration drift fails irreversibly and tags confer no provenance",
          "[OrganicSupportProgram][OrganicSupportProgramProducer]")
{
    SECTION("Producer Default cannot be relabeled explicit Organic before capture") {
        OrganicProgramFixture fixture;
        fixture.config().support_style.value = smsTreeOrganic;
        CHECK_FALSE(capture_native_organic_support_programs(*fixture.object));
        REQUIRE(fixture.layers[5]->organic_receiver_metadata != nullptr);
        CHECK(fixture.layers[5]->organic_receiver_metadata->capture_attempted);
        fixture.config().support_style.value = smsDefault;
        CHECK_FALSE(capture_native_organic_support_programs(*fixture.object));
    }
    SECTION("Repair mode cannot inherit an unrepaired producer capability") {
        OrganicProgramFixture fixture;
        fixture.config().tree_support_organic_validate_repair.value = true;
        CHECK_FALSE(capture_native_organic_support_programs(*fixture.object));
        CHECK(collect_organic_support_receiver_programs(*fixture.object, *fixture.layers[5]).empty());
    }
    SECTION("Cache-like OrganicContour tags alone never mint membership") {
        OrganicProgramFixture fixture(false, false, "default", false);
        CHECK(fixture.layers[5]->support_fills.has_support_flush_source(Source::OrganicContour));
        CHECK_FALSE(capture_native_organic_support_programs(*fixture.object));
        CHECK(collect_organic_support_receiver_programs(*fixture.object, *fixture.layers[5]).empty());
    }
}

TEST_CASE("Organic explicit mixed partition protects its whole event without disabling distant events",
          "[OrganicSupportProgram][OrganicSupportProgramExclusions]")
{
    OrganicProgramFixture fixture(true);
    const auto* excluded = fixture.layers[3]->support_fills.entities.back();
    fixture.capture();
    CHECK(organic_support_program(*fixture.layers[3], 1) == nullptr);
    CHECK(collect_organic_support_receiver_programs(*fixture.object, *fixture.layers[3]).empty());
    std::vector<const ExtrusionEntity*> roots;
    REQUIRE(organic_support_excluded_roots(*fixture.object, *fixture.layers[3], roots));
    REQUIRE(roots.size() == 1);
    CHECK(roots.front() == excluded);
    CHECK(excluded->role() == erMixed);
    CHECK(fixture.layers[3]->support_fills.support_flush_source(2) == Source::Mixed);
    CHECK(collect_organic_support_receiver_programs(*fixture.object, *fixture.layers[2]).size() == 1);
    CHECK(collect_organic_support_receiver_programs(*fixture.object, *fixture.layers[5]).size() == 1);
    // A missing excluded-partition entry is a source identity failure, not an
    // opportunity to publish the remaining otherwise-pure roots on that event.
    fixture.layers[3]->organic_receiver_metadata->excluded_producer_roots.clear();
    CHECK_FALSE(organic_support_excluded_roots(*fixture.object, *fixture.layers[3], roots));
    CHECK(collect_organic_support_receiver_programs(*fixture.object, *fixture.layers[5]).empty());
    CHECK_FALSE(capture_native_organic_support_programs(*fixture.object));
}

TEST_CASE("Organic producer rejects bed interface and incomplete root ownership before sealing",
          "[OrganicSupportProgram][OrganicSupportProgramProducerBoundary]")
{
    const int boundary = GENERATE(0, 1, 2, 3);
    CAPTURE(boundary);
    OrganicProgramFixture fixture;
    if (boundary == 0) {
        // A positive source tag cannot turn the bed-touching flange into a
        // non-bed Base root; the trusted hook checks every terminal height.
        auto& layer = *fixture.layers[0];
        layer.support_fills.set_support_flush_source(0, 1, Source::OrganicContour);
        record_organic_support_body_program(layer, 0, 1, 16., TreeReceiverRejection::None);
        REQUIRE(layer.organic_receiver_metadata != nullptr);
        CHECK_FALSE(layer.organic_receiver_metadata->generation_complete);
    } else if (boundary == 1) {
        auto& layer = *fixture.layers[1];
        layer.support_fills.set_support_flush_source(0, 1, Source::OrganicContour);
        record_organic_support_body_program(layer, 0, 1, 16., TreeReceiverRejection::None);
        REQUIRE(layer.organic_receiver_metadata != nullptr);
        CHECK_FALSE(layer.organic_receiver_metadata->generation_complete);
    } else if (boundary == 2) {
        // The producer did not partition this extra root. Capture may check
        // tags for missing ownership, but may not enroll it automatically.
        fixture.layers[5]->support_fills.append(organic_test_path(erSupportMaterial, 12.), Source::OrganicContour);
    } else {
        // A whole-layer ordered ancestor is different from a self-contained
        // no_sort member. The program cannot borrow a subset of that ancestor.
        fixture.layers[5]->support_fills.no_sort = true;
    }
    CHECK_FALSE(capture_native_organic_support_programs(*fixture.object));
    CHECK(collect_organic_support_receiver_programs(*fixture.object, *fixture.layers[5]).empty());
    CHECK_FALSE(capture_native_organic_support_programs(*fixture.object));
}

TEST_CASE("Organic metadata-free flange and interface neighbors prove empty guards until any source mutation",
          "[OrganicSupportProgram][OrganicSupportProgramGuardIdentity]")
{
    OrganicProgramFixture fixture(true);
    fixture.capture();
    for (std::size_t index : {std::size_t(0), std::size_t(1)}) {
        CHECK(fixture.layers[index]->organic_receiver_metadata == nullptr);
        std::vector<const ExtrusionEntity*> roots{fixture.layers[3]->support_fills.entities.back()};
        REQUIRE(organic_support_excluded_roots(*fixture.object, *fixture.layers[index], roots));
        CHECK(roots.empty()); // Success replaces an existing nonempty output.
    }
    organic_first_path(*fixture.layers[1]->support_fills.entities.front())->width += .01f;
    std::vector<const ExtrusionEntity*> roots;
    CHECK_FALSE(organic_support_excluded_roots(*fixture.object, *fixture.layers[0], roots));
    CHECK_FALSE(organic_support_excluded_roots(*fixture.object, *fixture.layers[5], roots));
    CHECK(collect_organic_support_receiver_programs(*fixture.object, *fixture.layers[5]).empty());
    CHECK_FALSE(capture_native_organic_support_programs(*fixture.object));
}

TEST_CASE("Organic public reservation validation closes current and adjacent excluded events only",
          "[OrganicSupportProgram][OrganicSupportProgramWindow]")
{
    OrganicProgramFixture fixture(true, true);
    fixture.capture();
    ToolOrdering ordering(fixture.print, static_cast<unsigned>(-1), false);
    for (auto& tools : ordering.layer_tools()) {
        REQUIRE(tools.has_object);
        REQUIRE(tools.has_extruder(0));
        REQUIRE(tools.has_extruder(1));
        tools.extruders = {0, 1};
    }
    const auto tools_at = [&](std::size_t index) -> const LayerTools& {
        const auto found = std::find_if(ordering.layer_tools().begin(), ordering.layer_tools().end(),
            [&](const auto& tools) { return std::abs(tools.print_z - fixture.layers[index]->print_z) <= EPSILON; });
        REQUIRE(found != ordering.layer_tools().end());
        return *found;
    };
    // These source recipes are individually complete and identical in shape.
    // The exclusion at index3 (.8mm) must close both .6mm and 1.0mm regardless
    // of its original tool, whereas 1.2mm is outside the +/-1 event window.
    for (std::size_t index : {std::size_t(2), std::size_t(4)}) {
        const auto receiver = fixture.reservation(index);
        CHECK_FALSE(validate_organic_support_reservation(fixture.print, tools_at(index), receiver, 1));
    }
    const auto far_receiver = fixture.reservation(5);
    REQUIRE(validate_organic_support_reservation(fixture.print, tools_at(5), far_receiver, 1));
    auto forged = far_receiver;
    forged.support_members.pop_back();
    CHECK_FALSE(validate_organic_support_reservation(fixture.print, tools_at(5), forged, 1));
    // Current-event exclusion is tested without fabricating a new source
    // capability: this exact captured event intentionally publishes no recipe.
    CHECK(organic_support_program(*fixture.layers[3], 1) == nullptr);
}


TEST_CASE("Organic synchronous builders retain public parity and refresh source mutations",
          "[OrganicSupportProgram][OrganicCollectorScope]")
{
    const int damage = GENERATE(0, 1);
    OrganicProgramFixture fixture(true, true);
    fixture.capture();
    // This small native fixture must cover Q completely to become executable.
    auto& matrix = const_cast<PrintConfig&>(fixture.print.config()).flush_volumes_matrix.values;
    for (auto& value : matrix) if (value > 0.) value = .1;
    using Row = std::tuple<double, unsigned, unsigned, std::size_t, std::size_t, std::size_t, std::uint64_t, double, double>;
    const auto observe = [&](bool formal) {
        ToolOrdering ordering(fixture.print, static_cast<unsigned>(-1), false);
        for (auto& tools : ordering.layer_tools()) tools.extruders = {0, 1};
        std::vector<Row> rows;
        const auto append = [&](const LayerPlan& plan) {
            for (const auto& transition : plan.transitions)
                for (const auto& receiver : transition.receivers)
                    if (receiver.support_source == SupportReceiverSource::OrganicShellProgram) {
                        const auto tools = std::find_if(ordering.layer_tools().begin(), ordering.layer_tools().end(),
                            [&](const auto& value) { return std::abs(value.print_z - transition.print_z) <= EPSILON; });
                        REQUIRE(tools != ordering.layer_tools().end());
                        CHECK(validate_organic_support_reservation(fixture.print, *tools, receiver, 1));
                        CHECK(receiver.credit_mm3 > 0.);
                        for (const auto& member : receiver.support_members)
                            rows.emplace_back(transition.print_z, transition.old_filament_id,
                                transition.new_filament_id, receiver.source_layer_id, receiver.support_program_id,
                                member.root_index, member.geometry_fingerprint, receiver.expected_print_mm3, receiver.credit_mm3);
                    }
        };
        if (formal) {
            plan_receivers(fixture.print, ordering);
            for (auto& tools : ordering.layer_tools()) append(tools.wiping_extrusions().flush_receiver_plan());
        } else {
            const auto contexts = density_planning_layers(fixture.print, ordering);
            for (const auto& context : contexts) append(context.evaluate_current_model());
        }
        return rows; // All contexts and executable ledgers die here.
    };
    const auto fresh = observe(false);
    REQUIRE_FALSE(fresh.empty());
    CHECK(observe(true) == fresh);
    fixture.capture_tree_source();
    CHECK(observe(false) == fresh);
    CHECK(observe(true) == fresh);
    const auto has_layer = [](const auto& rows, std::size_t layer) {
        return std::any_of(rows.begin(), rows.end(), [&](const auto& row) { return std::get<3>(row) == layer; });
    };
    CHECK_FALSE(has_layer(fresh, fixture.layers[2]->id())); // Adjacent excluded producer event.
    CHECK_FALSE(has_layer(fresh, fixture.layers[4]->id()));
    REQUIRE(has_layer(fresh, fixture.layers[5]->id()));

    auto* guard = organic_first_path(*fixture.layers[1]->support_fills.entities.front());
    REQUIRE(guard != nullptr);
    const float width = guard->width;
    const auto producer_roots = fixture.layers[6]->organic_receiver_metadata->producer_roots;
    if (damage == 0) guard->width += .01f;
    else if (damage == 1) fixture.layers[6]->organic_receiver_metadata->producer_roots.pop_back();
    const auto changed = observe(false);
    CHECK(observe(true) == changed);
    CHECK(changed.empty());
    guard->width = width;
    fixture.layers[6]->organic_receiver_metadata->producer_roots = producer_roots;
    CHECK(observe(false) == fresh);
    CHECK(observe(true) == fresh);
}

TEST_CASE("Organic private collection capability checks current guards and foreign sources",
          "[OrganicSupportProgram][OrganicCollectorScope]")
{
    OrganicProgramFixture fixture;
    fixture.capture();
    fixture.capture_tree_source();
    const auto scope = detail::make_native_tree_stack_validation_scope(*fixture.object, *fixture.layers[5]);
    REQUIRE(scope);
    std::vector<const ExtrusionEntity*> roots;
    REQUIRE(detail::organic_support_excluded_roots_scoped(*fixture.object, *fixture.layers[1], roots, scope.get()));
    REQUIRE(roots.empty());
    auto* guard = organic_first_path(*fixture.layers[1]->support_fills.entities.front());
    REQUIRE(guard != nullptr);
    const float width = guard->width;
    guard->width += .01f;
    CHECK_FALSE(detail::organic_support_excluded_roots_scoped(*fixture.object, *fixture.layers[1], roots, scope.get()));
    guard->width = width;
    auto& records = fixture.layers[5]->tree_receiver_metadata->generated_entities;
    const auto source = records.front().source;
    records.front().source = Source::Unknown;
    CHECK(detail::collect_organic_support_receiver_programs_scoped(*fixture.object, *fixture.layers[5], scope.get()).empty());
    records.front().source = source;
    auto& partition = fixture.layers[6]->organic_receiver_metadata->producer_roots;
    const auto producer_roots = partition;
    partition.pop_back();
    CHECK_FALSE(detail::organic_support_excluded_roots_scoped(*fixture.object, *fixture.layers[6], roots, scope.get()));
    partition = producer_roots;
    OrganicProgramFixture foreign;
    foreign.capture();
    CHECK(detail::collect_organic_support_receiver_programs_scoped(*foreign.object, *foreign.layers[5], scope.get()).empty());
    auto& generation = fixture.layers[5]->tree_receiver_metadata->source_generation;
    ++generation;
    CHECK_FALSE(detail::organic_support_excluded_roots_scoped(*fixture.object, *fixture.layers[1], roots, scope.get()));
}

TEST_CASE("Original Organic snapshots provide one whole-stack collector scope without tree metadata",
          "[OrganicSupportProgram][OrganicNativeCollectorScope]")
{
    OrganicProgramFixture fixture(true);
    fixture.capture();
    for (const auto* layer : fixture.layers)
        REQUIRE(layer->tree_receiver_metadata == nullptr);
    const auto scope = detail::make_native_tree_stack_validation_scope(*fixture.object, *fixture.layers[5]);
    REQUIRE(scope != nullptr);
    std::size_t programs = 0, excluded = 0;
    for (const auto* layer : fixture.layers) {
        const auto public_programs = collect_organic_support_receiver_programs(*fixture.object, *layer);
        const auto scoped_programs = detail::collect_organic_support_receiver_programs_scoped(
            *fixture.object, *layer, scope.get());
        CHECK(scoped_programs == public_programs);
        programs += public_programs.size();
        for (const auto* program : public_programs)
            CHECK(detail::validate_organic_support_program_scoped(*fixture.object, *layer,
                program->program_id, program->source_generation, program->geometry_fingerprint, scope.get()));
        std::vector<const ExtrusionEntity*> public_roots{fixture.layers[3]->support_fills.entities.back()};
        auto scoped_roots = public_roots;
        REQUIRE(organic_support_excluded_roots(*fixture.object, *layer, public_roots));
        REQUIRE(detail::organic_support_excluded_roots_scoped(*fixture.object, *layer, scoped_roots, scope.get()));
        CHECK(scoped_roots == public_roots);
        excluded += public_roots.size();
    }
    CHECK(programs > 0);
    CHECK(excluded > 0);
}

TEST_CASE("Original Organic collector scopes reject foreign owners and stale source generations",
          "[OrganicSupportProgram][OrganicNativeCollectorScope]")
{
    OrganicProgramFixture fixture;
    fixture.capture();
    const auto scope = detail::make_native_tree_stack_validation_scope(*fixture.object, *fixture.layers[5]);
    REQUIRE(scope != nullptr);
    REQUIRE_FALSE(detail::collect_organic_support_receiver_programs_scoped(
        *fixture.object, *fixture.layers[5], scope.get()).empty());
    OrganicProgramFixture foreign;
    foreign.capture();
    REQUIRE_FALSE(collect_organic_support_receiver_programs(*foreign.object, *foreign.layers[5]).empty());
    CHECK(detail::collect_organic_support_receiver_programs_scoped(
        *foreign.object, *foreign.layers[5], scope.get()).empty());
    std::vector<const ExtrusionEntity*> roots;
    CHECK_FALSE(detail::organic_support_excluded_roots_scoped(
        *foreign.object, *foreign.layers[5], roots, scope.get()));
    auto& generation = fixture.layers[5]->organic_receiver_metadata->source_generation;
    ++generation;
    CHECK(detail::collect_organic_support_receiver_programs_scoped(
        *fixture.object, *fixture.layers[5], scope.get()).empty());
    CHECK_FALSE(detail::organic_support_excluded_roots_scoped(
        *fixture.object, *fixture.layers[5], roots, scope.get()));
}

TEST_CASE("Original Organic collector scopes recheck current layer geometry and producer membership",
          "[OrganicSupportProgram][OrganicNativeCollectorScope]")
{
    const unsigned mutation = GENERATE(0u, 1u, 2u);
    CAPTURE(mutation);
    OrganicProgramFixture fixture;
    fixture.capture();
    const auto scope = detail::make_native_tree_stack_validation_scope(*fixture.object, *fixture.layers[5]);
    REQUIRE(scope != nullptr);
    const auto& program = fixture.program();
    REQUIRE(detail::validate_organic_support_program_scoped(*fixture.object, *fixture.layers[5],
        program.program_id, program.source_generation, program.geometry_fingerprint, scope.get()));
    auto& layer = *fixture.layers[5];
    if (mutation == 0) {
        auto* path = organic_first_path(*layer.support_fills.entities.front());
        REQUIRE(path != nullptr);
        path->width += .01f;
    } else if (mutation == 1) {
        REQUIRE_FALSE(layer.organic_receiver_metadata->producer_roots.empty());
        layer.organic_receiver_metadata->producer_roots.pop_back();
    } else {
        layer.support_fills.set_support_flush_source(0, 1, Source::Unknown);
    }
    CHECK(collect_organic_support_receiver_programs(*fixture.object, layer).empty());
    CHECK(detail::collect_organic_support_receiver_programs_scoped(*fixture.object, layer, scope.get()).empty());
    std::vector<const ExtrusionEntity*> roots;
    CHECK_FALSE(organic_support_excluded_roots(*fixture.object, layer, roots));
    CHECK_FALSE(detail::organic_support_excluded_roots_scoped(*fixture.object, layer, roots, scope.get()));
    CHECK_FALSE(detail::validate_organic_support_program_scoped(*fixture.object, layer,
        program.program_id, program.source_generation, program.geometry_fingerprint, scope.get()));
}

TEST_CASE("Organic complete islands qualify independently and keep ordered children intact",
          "[OrganicSupportProgram][OrganicIslandReservation]")
{
    OrganicProgramFixture fixture(false, false, "default", false);
    for (std::size_t index = 2; index < fixture.layers.size(); ++index) {
        auto& layer = *fixture.layers[index];
        layer.support_fills.append(organic_test_path(erSupportMaterial, 8.), Source::OrganicContour);
        record_organic_support_body_program(layer, 0, 1, 16., TreeReceiverRejection::None);
        record_organic_support_body_program(layer, 1, 2, 16., TreeReceiverRejection::InsufficientBearing);
        record_organic_support_body_program(layer, 2, 3, 16., TreeReceiverRejection::None);
    }
    auto& layer = *fixture.layers[5];
    const auto roots = layer.support_fills.entities;
    const auto fingerprint = support_receiver_entity_fingerprint(*roots.front());
    fixture.capture();
    const auto programs = collect_organic_support_receiver_programs(*fixture.object, layer);
    REQUIRE(programs.size() == 2);
    CHECK(programs[0]->program_id == 1);
    CHECK(programs[1]->program_id == 3);
    REQUIRE(programs[0]->members.size() == 1);
    REQUIRE(programs[1]->members.size() == 1);
    CHECK(programs[0]->members[0].entity == roots[0]);
    CHECK(programs[1]->members[0].entity == roots[2]);
    CHECK(organic_support_program(layer, 2) == nullptr);
    CHECK(layer.support_fills.entities == roots);
    const auto* ordered = dynamic_cast<const ExtrusionEntityCollection*>(roots[0]);
    REQUIRE(ordered != nullptr);
    CHECK(ordered->no_sort);
    CHECK(ordered->entities.size() == 2);
    CHECK(support_receiver_entity_fingerprint(*roots[0]) == fingerprint);
    const auto scope = detail::make_native_tree_stack_validation_scope(*fixture.object, layer);
    REQUIRE(scope != nullptr);
    CHECK(detail::collect_organic_support_receiver_programs_scoped(*fixture.object, layer, scope.get()) == programs);
    std::vector<const ExtrusionEntity*> excluded;
    REQUIRE(organic_support_excluded_roots(*fixture.object, layer, excluded));
    CHECK(excluded.empty());
}

TEST_CASE("Organic island evidence and complete reservation membership are immutable",
          "[OrganicSupportProgram][OrganicIslandReservation]")
{
    const int damage = GENERATE(0, 1, 2, 3, 4);
    const auto changed_layer = GENERATE(std::size_t(5), std::size_t(6));
    OrganicProgramFixture fixture(false, true);
    fixture.capture();
    auto receiver = fixture.reservation(5);
    ToolOrdering ordering(fixture.print, static_cast<unsigned>(-1), false);
    for (auto& tools : ordering.layer_tools()) tools.extruders = {0, 1};
    const auto tools = std::find_if(ordering.layer_tools().begin(), ordering.layer_tools().end(),
        [&](const auto& t) { return std::abs(t.print_z - fixture.layers[5]->print_z) <= EPSILON; });
    REQUIRE(tools != ordering.layer_tools().end());
    REQUIRE(validate_organic_support_reservation(fixture.print, *tools, receiver, 1));
    auto partial = receiver;
    partial.expected_print_mm3 -= partial.support_members.back().expected_print_mm3;
    partial.support_members.pop_back();
    CHECK_FALSE(validate_organic_support_reservation(fixture.print, *tools, partial, 1));
    const auto scope = detail::make_native_tree_stack_validation_scope(*fixture.object, *fixture.layers[5]);
    REQUIRE(scope != nullptr);
    auto& islands = fixture.layers[changed_layer]->organic_receiver_metadata->organic_islands;
    if (damage == 0) islands.front().section_area_mm2 += 1.;
    if (damage == 1) islands.front().rejections = TreeReceiverRejection::InsufficientBearing;
    if (damage == 2) islands.front().roots.pop_back();
    if (damage == 3) std::reverse(islands.front().roots.begin(), islands.front().roots.end());
    if (damage == 4) islands.clear();
    CHECK(collect_organic_support_receiver_programs(*fixture.object, *fixture.layers[5]).empty());
    CHECK(detail::collect_organic_support_receiver_programs_scoped(
        *fixture.object, *fixture.layers[5], scope.get()).empty());
    CHECK_FALSE(validate_organic_support_reservation(fixture.print, *tools, receiver, 1));
}

TEST_CASE("Organic planning reserves a complete multi-root island and leaves a rejected island native",
          "[OrganicSupportProgram][OrganicIslandReservation]")
{
    OrganicProgramFixture fixture(false, true, "default", false);
    for (std::size_t index = 2; index < fixture.layers.size(); ++index) {
        auto& layer = *fixture.layers[index];
        layer.support_fills.append(organic_test_path(erSupportMaterial, 8.), Source::OrganicContour);
        record_organic_support_body_program(layer, 0, 2, 16., TreeReceiverRejection::None);
        record_organic_support_body_program(layer, 2, 3, 16., TreeReceiverRejection::InsufficientBearing);
    }
    fixture.capture();
    for (auto& value : const_cast<PrintConfig&>(fixture.print.config()).flush_volumes_matrix.values)
        if (value > 0.) value = .1;
    ToolOrdering ordering(fixture.print, static_cast<unsigned>(-1), false);
    for (auto& tools : ordering.layer_tools()) tools.extruders = {0, 1};
    plan_receivers(fixture.print, ordering);
    std::size_t checked = 0;
    for (const auto& tools : ordering.layer_tools())
        for (const auto& transition : tools.wiping_extrusions().flush_receiver_plan().transitions)
            for (const auto& receiver : transition.receivers) {
                if (receiver.support_source != SupportReceiverSource::OrganicShellProgram) continue;
                ++checked;
                CHECK(receiver.support_member_begin == 0);
                REQUIRE(receiver.support_members.size() == 2);
                CHECK(receiver.support_members[0].root_index == 0);
                CHECK(receiver.support_members[1].root_index == 1);
                CHECK(receiver.support_members[1].credit_mm3 == 0.);
                CHECK(receiver.credit_mm3 == Approx(.1));
                CHECK(validate_organic_support_reservation(fixture.print, tools, receiver, transition.new_filament_id));
            }
    CHECK(checked > 0);
}

TEST_CASE("Organic real producer keeps a large island eligible beside a small or unsupported island",
          "[OrganicSupportProgram][OrganicIslandReservation][OrganicSectionProducer]")
{
    const bool overhang = GENERATE(false, true);
    OrganicProgramFixture fixture;
    fixture.object->clear_support_layers(); fixture.layers.clear();
    const auto rectangle = [](double x, double side) {
        return Polygon(Points{Point::new_scale(x, 0.), Point::new_scale(x+side, 0.),
            Point::new_scale(x+side, side), Point::new_scale(x, side)});
    };
    SupportGeneratorLayersPtr raft, bottom, top, base, interface, base_interface;
    std::vector<std::unique_ptr<SupportGeneratorLayer>> storage;
    for (std::size_t i=0;i<3;++i) {
        auto source = std::make_unique<SupportGeneratorLayer>();
        source->layer_type = sltBase; source->height = .2;
        source->print_z = .2*(i+1); source->bottom_z = .2*i;
        source->polygons = {rectangle(0., 12.), rectangle(overhang && i==2 ? 25. : 20., overhang ? 5. : 2.)};
        base.push_back(source.get());
        fixture.layers.push_back(fixture.object->add_support_layer(i, i, .2, source->print_z));
        storage.push_back(std::move(source));
    }
    SupportParameters parameters(*fixture.object);
    generate_support_toolpaths(*fixture.object, fixture.layers, fixture.object->config(), parameters,
        fixture.object->slicing_parameters(), raft, bottom, top, base, interface, base_interface);
    auto& layer = *fixture.layers.back();
    REQUIRE(layer.organic_receiver_metadata != nullptr);
    REQUIRE(layer.organic_receiver_metadata->organic_islands.size() == 2);
    const auto roots = layer.support_fills.entities;
    fixture.capture();
    const auto programs = collect_organic_support_receiver_programs(*fixture.object, layer);
    REQUIRE(programs.size() == 1);
    const auto& good = layer.organic_receiver_metadata->organic_islands[programs.front()->program_id-1];
    CHECK(good.section_area_mm2 > 100.);
    CHECK(good.rejections == TreeReceiverRejection::None);
    CHECK(layer.support_fills.entities == roots);
    REQUIRE(programs.front()->members.size() == good.roots.size());
    for (std::size_t i=0;i<good.roots.size();++i) CHECK(programs.front()->members[i].entity == good.roots[i]);
}

TEST_CASE("Organic duplicate program IDs cannot return unvalidated island membership",
          "[OrganicSupportProgram][OrganicIslandReservation][OrganicIslandDuplicateId]")
{
    OrganicProgramFixture fixture(false, false, "default", false);
    for (std::size_t index = 2; index < fixture.layers.size(); ++index) {
        auto& layer = *fixture.layers[index];
        record_organic_support_body_program(layer, 0, 1, 16., TreeReceiverRejection::None);
        record_organic_support_body_program(layer, 1, 2, 16., TreeReceiverRejection::None);
    }
    fixture.capture();
    auto& layer = *fixture.layers[5];
    auto& programs = layer.organic_receiver_metadata->programs;
    REQUIRE(programs.size() == 2);
    const auto scope = detail::make_native_tree_stack_validation_scope(*fixture.object, layer);
    REQUIRE(scope != nullptr);
    programs[1].program_id = programs[0].program_id;
    programs[1].geometry_fingerprint = programs[0].geometry_fingerprint;
    // ID lookup must not validate program 0 while returning program 1's roots.
    const auto collected = collect_organic_support_receiver_programs(*fixture.object, layer);
    CHECK(std::find(collected.begin(), collected.end(), &programs[1]) == collected.end());
    const auto scoped = detail::collect_organic_support_receiver_programs_scoped(*fixture.object, layer, scope.get());
    CHECK(std::find(scoped.begin(), scoped.end(), &programs[1]) == scoped.end());
}

TEST_CASE("Organic programs without local section evidence remain native and cannot receive",
          "[OrganicSupportProgram][OrganicSmallSection]")
{
    OrganicProgramFixture fixture(false, false, "default", false);
    for (std::size_t index = 2; index < fixture.layers.size(); ++index)
        record_organic_support_body_program(*fixture.layers[index], 0, fixture.layers[index]->support_fills.size(), 0., TreeReceiverRejection::None);
    const auto roots = fixture.layers[5]->support_fills.entities;
    const double volume = fixture.layers[5]->support_fills.total_volume();
    std::vector<std::uint64_t> fingerprints;
    for (const auto* root : roots)
        fingerprints.push_back(support_receiver_entity_fingerprint(*root));

    fixture.capture();
    const auto scope = detail::make_native_tree_stack_validation_scope(*fixture.object, *fixture.layers[5]);
    REQUIRE(scope != nullptr);
    CHECK(organic_support_program(*fixture.layers[5], 1) == nullptr);
    CHECK(collect_organic_support_receiver_programs(*fixture.object, *fixture.layers[5]).empty());
    CHECK(detail::collect_organic_support_receiver_programs_scoped(
        *fixture.object, *fixture.layers[5], scope.get()).empty());
    // Section policy does not turn unchanged native paths into mixed guards.
    std::vector<const ExtrusionEntity*> excluded;
    REQUIRE(organic_support_excluded_roots(*fixture.object, *fixture.layers[5], excluded));
    CHECK(excluded.empty());
    CHECK(fixture.layers[5]->support_fills.entities == roots);
    CHECK(fixture.layers[5]->support_fills.total_volume() == Approx(volume));
    for (std::size_t index = 0; index < roots.size(); ++index)
        CHECK(support_receiver_entity_fingerprint(*roots[index]) == fingerprints[index]);
}

TEST_CASE("Organic real generation rejects a small final island beside a large island",
          "[OrganicSupportProgram][OrganicSmallSection][OrganicSectionProducer]")
{
    const bool small_island = GENERATE(false, true);
    const bool single_wall = GENERATE(false, true);
    CAPTURE(small_island, single_wall);
    OrganicProgramFixture fixture;
    fixture.config().tree_support_wall_count_tree.value = single_wall ? 1 : 0;
    fixture.object->clear_support_layers();
    fixture.layers.clear();
    const auto rectangle = [](double x1, double y1, double x2, double y2) {
        return Polygon(Points{Point::new_scale(x1, y1), Point::new_scale(x2, y1),
            Point::new_scale(x2, y2), Point::new_scale(x1, y2)});
    };
    SupportGeneratorLayersPtr raft, bottom, top, base, interface, base_interface;
    std::vector<std::unique_ptr<SupportGeneratorLayer>> storage;
    const auto source = [&](SupportGeneratorLayersPtr& bucket, SupporLayerType type,
                            double z, double height, Polygons polygons) {
        auto layer = std::make_unique<SupportGeneratorLayer>();
        layer->layer_type = type;
        layer->print_z = z;
        layer->height = height;
        layer->bottom_z = z - height;
        layer->polygons = std::move(polygons);
        bucket.push_back(layer.get());
        storage.push_back(std::move(layer));
        const auto index = fixture.layers.size();
        fixture.layers.push_back(fixture.object->add_support_layer(index, index, height, z));
    };
    Polygons region{rectangle(0., 0., 12., 12.),
        rectangle(20., 0., small_island ? 22. : 25., small_island ? 2. : 5.)};
    source(base, sltBase, .2, .2, region);
    source(top, sltTopContact, .4, .1, {rectangle(0., 0., 6., 12.)});
    source(base, sltBase, .6, .3, region);
    SupportParameters parameters(*fixture.object);
    generate_support_toolpaths(*fixture.object, fixture.layers, fixture.object->config(), parameters,
        fixture.object->slicing_parameters(), raft, bottom, top, base, interface, base_interface);
    auto& layer = *fixture.layers.back();
    REQUIRE(layer.organic_receiver_metadata != nullptr);
    REQUIRE(layer.organic_receiver_metadata->generation_complete);
    REQUIRE(layer.support_fills.size() > 1);
    if (single_wall) {
        bool modulated = false;
        for (const auto* root : layer.support_fills.entities)
            if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(root)) {
                std::set<float> heights;
                for (const auto& path : multi->paths) heights.insert(path.height);
                modulated = modulated || heights.size() > 1;
            }
        REQUIRE(modulated);
    }
    const double area = layer.organic_receiver_metadata->minimum_section_area_mm2;
    if (single_wall) {
        CHECK_FALSE(layer.organic_receiver_metadata->excluded_producer_roots.empty());
        CHECK(layer.organic_receiver_metadata->organic_islands.empty());
    } else if (small_island) CHECK((area > 0. && area < 4.));
    else CHECK((area > 4. && area < 25.));
    const auto roots = layer.support_fills.entities;
    const double volume = layer.support_fills.total_volume();
    fixture.capture();
    const auto collected = collect_organic_support_receiver_programs(*fixture.object, layer);
    // Missing lower-Z evidence stays a hard rejection even when modulation
    // also records a structural hint on a large section.
    CHECK(tree_receiver_has_rejection(layer.organic_receiver_metadata->organic_overhang_rejections,
        TreeReceiverRejection::UnknownDependency));
    CHECK(collected.empty());
    const auto scope = detail::make_native_tree_stack_validation_scope(*fixture.object, layer);
    REQUIRE(scope != nullptr);
    CHECK(detail::collect_organic_support_receiver_programs_scoped(*fixture.object, layer, scope.get()) == collected);
    CHECK(layer.support_fills.entities == roots);
    CHECK(layer.support_fills.total_volume() == Approx(volume));
}

TEST_CASE("Tree receiver section area subtracts holes and rejects invalid evidence",
          "[OrganicSupportProgram][OrganicSmallSection][TreeSectionArea]")
{
    const auto rectangle = [](double x1, double y1, double x2, double y2) {
        const auto coordinate = [](double value) { return static_cast<coord_t>(std::llround(scale_(value))); };
        return Polygon(Points{Point(coordinate(x1), coordinate(y1)), Point(coordinate(x2), coordinate(y1)),
            Point(coordinate(x2), coordinate(y2)), Point(coordinate(x1), coordinate(y2))});
    };
    ExPolygon section(rectangle(0., 0., 3., 3.));
    CHECK(tree_receiver_section_area_mm2(section) == Approx(9.));
    auto hole = rectangle(.5, .5, 2.5, 2.5);
    hole.reverse();
    section.holes.push_back(hole);
    CHECK(tree_receiver_section_area_mm2(section) == Approx(5.));
    CHECK(tree_receiver_section_eligible(tree_receiver_section_area_mm2(section)));
    section.holes.front() = rectangle(.1, .1, 2.9, 2.9);
    section.holes.front().reverse();
    CHECK(tree_receiver_section_area_mm2(section) == Approx(1.16));
    CHECK_FALSE(tree_receiver_section_eligible(tree_receiver_section_area_mm2(section)));
    section.holes.front().reverse();
    CHECK(tree_receiver_section_area_mm2(section) == 0.); // Wrong hole orientation.
    CHECK(tree_receiver_section_area_mm2(ExPolygon{}) == 0.);
    CHECK_FALSE(tree_receiver_section_eligible(0.));
    CHECK_FALSE(tree_receiver_section_eligible(-1.));
    CHECK_FALSE(tree_receiver_section_eligible(std::numeric_limits<double>::quiet_NaN()));
    CHECK_FALSE(tree_receiver_section_eligible(std::numeric_limits<double>::infinity()));
    CHECK_FALSE(tree_receiver_section_eligible(3.999));
    CHECK(tree_receiver_section_eligible(4.));
    CHECK(tree_receiver_section_eligible(4.001));
}

TEST_CASE("Organic small islands do not veto independently recorded large islands",
          "[OrganicSupportProgram][OrganicSmallSection]")
{
    const double section_area = GENERATE(0., -1., 3.999, 4., 16.,
        std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity());
    const bool small_first = GENERATE(false, true);
    CAPTURE(section_area, small_first);
    OrganicProgramFixture fixture(false, false, "default", false);
    for (std::size_t index = 2; index < fixture.layers.size(); ++index) {
        auto& layer = *fixture.layers[index];
        const double area = index == 5 ? section_area : 16.;
        const auto hints = TreeReceiverRejection::CoolingObligation | TreeReceiverRejection::StructuralObligation;
        record_organic_support_body_program(layer, 0, 1, small_first ? area : 16., hints);
        record_organic_support_body_program(layer, 1, 2, small_first ? 16. : area, hints);
    }
    const auto roots = fixture.layers[5]->support_fills.entities;
    fixture.capture();
    const bool eligible = section_area == 4. || section_area == 16.;
    CHECK(collect_organic_support_receiver_programs(*fixture.object, *fixture.layers[5]).size() == (eligible ? 2u : 1u));
    CHECK(collect_organic_support_receiver_programs(*fixture.object, *fixture.layers[4]).size() == 2);
    const auto scope = detail::make_native_tree_stack_validation_scope(*fixture.object, *fixture.layers[5]);
    REQUIRE(scope != nullptr);
    CHECK(detail::collect_organic_support_receiver_programs_scoped(
        *fixture.object, *fixture.layers[5], scope.get()).size() == (eligible ? 2u : 1u));
    CHECK(fixture.layers[5]->support_fills.entities == roots);
    const auto programs = collect_organic_support_receiver_programs(*fixture.object, *fixture.layers[5]);
    for (const auto* program : programs) {
        REQUIRE(program->members.size() == 1);
        const auto root = program->members.front().root_index;
        CHECK(program->members.front().entity == roots[root]);
        if (!eligible) CHECK(root == (small_first ? 1u : 0u));
    }
    std::vector<const ExtrusionEntity*> excluded;
    REQUIRE(organic_support_excluded_roots(*fixture.object, *fixture.layers[5], excluded));
    CHECK(excluded.empty());
}

TEST_CASE("Organic sealed section evidence cannot be rewritten for collection or reservation",
          "[OrganicSupportProgram][OrganicSmallSection][OrganicCollectorScope]")
{
    const double replacement_area = GENERATE(3.999, 32.);
    const auto changed_layer = GENERATE(std::size_t(5), std::size_t(6));
    CAPTURE(replacement_area, changed_layer);
    OrganicProgramFixture fixture(false, true);
    fixture.capture();
    const auto receiver = fixture.reservation(5);
    REQUIRE(receiver.support_members.back().credit_mm3 == 0.);
    ToolOrdering ordering(fixture.print, static_cast<unsigned>(-1), false);
    for (auto& tools : ordering.layer_tools()) tools.extruders = {0, 1};
    const auto tools = std::find_if(ordering.layer_tools().begin(), ordering.layer_tools().end(),
        [&](const auto& value) { return std::abs(value.print_z - fixture.layers[5]->print_z) <= EPSILON; });
    REQUIRE(tools != ordering.layer_tools().end());
    REQUIRE(validate_organic_support_reservation(fixture.print, *tools, receiver, 1));
    const auto scope = detail::make_native_tree_stack_validation_scope(*fixture.object, *fixture.layers[5]);
    REQUIRE(scope != nullptr);
    fixture.layers[changed_layer]->organic_receiver_metadata->minimum_section_area_mm2 = replacement_area;
    CHECK(collect_organic_support_receiver_programs(*fixture.object, *fixture.layers[5]).empty());
    CHECK(detail::collect_organic_support_receiver_programs_scoped(
        *fixture.object, *fixture.layers[5], scope.get()).empty());
    CHECK_FALSE(validate_organic_support_reservation(fixture.print, *tools, receiver, 1));
}

TEST_CASE("Organic island programs waive coarse hints and isolate hard risks",
          "[OrganicSupportProgram][TreeOverhangFilter][NativeResearchRecoveryOrganic]")
{
    const auto risk = GENERATE(TreeReceiverRejection::None, TreeReceiverRejection::UnknownDependency,
        TreeReceiverRejection::InsufficientBearing, TreeReceiverRejection::CoolingObligation,
        TreeReceiverRejection::StructuralObligation);
    const bool risk_first = GENERATE(false, true);
    OrganicProgramFixture fixture(false, false, "default", false);
    for (std::size_t index = 2; index < fixture.layers.size(); ++index) {
        auto& layer = *fixture.layers[index];
        const auto local_risk = index == 5 ? risk : TreeReceiverRejection::None;
        record_organic_support_body_program(layer, 0, 1, 16., risk_first ? local_risk : TreeReceiverRejection::None);
        record_organic_support_body_program(layer, 1, 2, 16., risk_first ? TreeReceiverRejection::None : local_risk);
    }
    auto& layer = *fixture.layers[5];
    const auto roots = layer.support_fills.entities;
    const double volume = layer.support_fills.total_volume();
    fixture.capture();
    const bool safe = risk == TreeReceiverRejection::None || risk == TreeReceiverRejection::CoolingObligation ||
        risk == TreeReceiverRejection::StructuralObligation;
    CHECK(layer.organic_receiver_metadata->organic_overhang_rejections == risk);
    CHECK(collect_organic_support_receiver_programs(*fixture.object, layer).size() == (safe ? 2u : 1u));
    CHECK(collect_organic_support_receiver_programs(*fixture.object, *fixture.layers[4]).size() == 2);
    const auto scope = detail::make_native_tree_stack_validation_scope(*fixture.object, layer);
    REQUIRE(scope != nullptr);
    CHECK(detail::collect_organic_support_receiver_programs_scoped(*fixture.object, layer, scope.get()).size() == (safe ? 2u : 1u));
    CHECK(layer.support_fills.entities == roots);
    CHECK(layer.support_fills.total_volume() == Approx(volume));
    if (!safe) {
        const auto programs = collect_organic_support_receiver_programs(*fixture.object, layer);
        REQUIRE(programs.size() == 1);
        CHECK(programs.front()->members.front().root_index == (risk_first ? 1u : 0u));
    }
}

TEST_CASE("Organic missing bearing evidence cannot qualify by section area alone",
          "[OrganicSupportProgram][TreeOverhangFilter]")
{
    OrganicProgramFixture fixture(false, false, "default", false);
    for (std::size_t index = 2; index < fixture.layers.size(); ++index)
        record_organic_support_body_program(*fixture.layers[index], 0, fixture.layers[index]->support_fills.size(), 16.);
    fixture.capture();
    CHECK(collect_organic_support_receiver_programs(*fixture.object, *fixture.layers[5]).empty());
}

TEST_CASE("Organic waived raw hints remain sealed for collection scoped validation and reservation",
          "[OrganicSupportProgram][TreeOverhangFilter][NativeResearchRecoveryOrganic]")
{
    const auto changed_layer = GENERATE(std::size_t(5), std::size_t(6));
    const auto replacement = GENERATE(TreeReceiverRejection::InsufficientBearing,
        TreeReceiverRejection::StructuralObligation, TreeReceiverRejection::None);
    OrganicProgramFixture fixture(false, true);
    for (std::size_t index = 2; index < fixture.layers.size(); ++index)
        fixture.layers[index]->organic_receiver_metadata->organic_overhang_rejections = TreeReceiverRejection::CoolingObligation;
    fixture.capture();
    const auto receiver = fixture.reservation(5);
    ToolOrdering ordering(fixture.print, static_cast<unsigned>(-1), false);
    for (auto& tools : ordering.layer_tools()) tools.extruders = {0, 1};
    const auto tools = std::find_if(ordering.layer_tools().begin(), ordering.layer_tools().end(),
        [&](const auto& value) { return std::abs(value.print_z - fixture.layers[5]->print_z) <= EPSILON; });
    REQUIRE(tools != ordering.layer_tools().end());
    REQUIRE(validate_organic_support_reservation(fixture.print, *tools, receiver, 1));
    REQUIRE(collect_organic_support_receiver_programs(*fixture.object, *fixture.layers[5]).size() == 1);
    CHECK(receiver.support_members.size() == 2);
    CHECK(receiver.support_members.back().credit_mm3 == 0.);
    const auto scope = detail::make_native_tree_stack_validation_scope(*fixture.object, *fixture.layers[5]);
    REQUIRE(scope != nullptr);
    REQUIRE(detail::collect_organic_support_receiver_programs_scoped(
        *fixture.object, *fixture.layers[5], scope.get()).size() == 1);
    fixture.layers[changed_layer]->organic_receiver_metadata->organic_overhang_rejections = replacement;
    CHECK(collect_organic_support_receiver_programs(*fixture.object, *fixture.layers[5]).empty());
    CHECK(detail::collect_organic_support_receiver_programs_scoped(
        *fixture.object, *fixture.layers[5], scope.get()).empty());
    CHECK_FALSE(validate_organic_support_reservation(fixture.print, *tools, receiver, 1));
}

TEST_CASE("Organic actual producer admits supported native modulation and rejects projection or missing evidence",
          "[OrganicSupportProgram][TreeOverhangFilter][OrganicBearingProducer][NativeResearchRecoveryOrganic]")
{
    // 0: stable sparse grid; 1: projecting island; 2: bridge flag;
    // 3: supported contact modulation; 4: unrelated contact; 5: missing bottom event.
    const unsigned scenario = GENERATE(0u, 1u, 2u, 3u, 4u, 5u);
    CAPTURE(scenario);
    OrganicProgramFixture fixture;
    fixture.object->clear_support_layers();
    fixture.layers.clear();
    const auto rectangle = [](double x1, double y1, double x2, double y2) {
        return Polygon(Points{Point::new_scale(x1, y1), Point::new_scale(x2, y1),
            Point::new_scale(x2, y2), Point::new_scale(x1, y2)});
    };
    SupportGeneratorLayersPtr raft, bottom, top, base, interface, base_interface;
    std::vector<std::unique_ptr<SupportGeneratorLayer>> storage;
    const auto source = [&](SupportGeneratorLayersPtr& bucket, SupporLayerType type,
                            double z, double height, Polygons polygons) {
        auto layer = std::make_unique<SupportGeneratorLayer>();
        layer->layer_type = type;
        layer->print_z = z;
        layer->height = height;
        layer->bottom_z = z - height;
        layer->polygons = std::move(polygons);
        bucket.push_back(layer.get());
        storage.push_back(std::move(layer));
        const auto index = fixture.layers.size();
        fixture.layers.push_back(fixture.object->add_support_layer(index, index, height, z));
    };
    source(base, sltBase, .2, .2, {rectangle(0., 0., 12., 12.)});
    if (scenario == 3 || scenario == 4)
        source(top, sltTopContact, .4, .1,
            {scenario == 3 ? rectangle(0., 0., 6., 12.) : rectangle(20., 0., 26., 12.)});
    const double offset = scenario == 1 ? 2. : 0.;
    source(base, sltBase, scenario >= 3 ? .6 : .4, scenario == 5 ? .3 : scenario >= 3 ? .4 : .2,
        {rectangle(offset, 0., 12. + offset, 12.)});
    base.back()->bridging = scenario == 2;
    SupportParameters parameters(*fixture.object);
    generate_support_toolpaths(*fixture.object, fixture.layers, fixture.object->config(), parameters,
        fixture.object->slicing_parameters(), raft, bottom, top, base, interface, base_interface);
    auto& layer = *fixture.layers.back();
    REQUIRE(layer.organic_receiver_metadata != nullptr);
    REQUIRE(layer.organic_receiver_metadata->generation_complete);
    REQUIRE(layer.organic_receiver_metadata->minimum_section_area_mm2 >= 4.);
    const auto risk = layer.organic_receiver_metadata->organic_overhang_rejections;
    const bool safe = scenario != 1 && scenario != 5;
    if (scenario == 2 || scenario == 3)
        CHECK(risk == TreeReceiverRejection::StructuralObligation);
    else if (scenario == 1) CHECK(risk == TreeReceiverRejection::InsufficientBearing);
    else if (scenario == 5) CHECK(risk == TreeReceiverRejection::UnknownDependency);
    else CHECK(risk == TreeReceiverRejection::None);
    const auto roots = layer.support_fills.entities;
    const auto volume = layer.support_fills.total_volume();
    fixture.capture();
    CHECK(collect_organic_support_receiver_programs(*fixture.object, layer).size() == (safe ? 1u : 0u));
    const auto scope = detail::make_native_tree_stack_validation_scope(*fixture.object, layer);
    REQUIRE(scope != nullptr);
    CHECK(detail::collect_organic_support_receiver_programs_scoped(*fixture.object, layer, scope.get()).size() == (safe ? 1u : 0u));
    CHECK(layer.organic_receiver_metadata->organic_overhang_rejections == risk);
    CHECK(layer.support_fills.entities == roots);
    CHECK(layer.support_fills.total_volume() == Approx(volume));
}


namespace {
ExtrusionPath receiver_test_quarter_arc(ExtrusionRole role = erSupportMaterial)
{
    ExtrusionPath path(role, .08, .44f, .2f);
    for (int i = 0; i <= 16; ++i) {
        const double angle = (M_PI * .5) * i / 16.;
        path.polyline.points.push_back(Point::new_scale(20. + 10. * std::cos(angle), 20. + 10. * std::sin(angle)));
    }
    ArcSegment arc(Point::new_scale(20., 20.), scale_(10.), path.first_point(), path.last_point(), ArcDirection::Arc_Dir_CCW);
    path.polyline.fitting_result.push_back({0, 16, EMovePathType::Arc_move_ccw, arc});
    return path;
}
}

TEST_CASE("Receiver metrics and identity accept exact planar arc motion", "[FlushReceiver][ReceiverArcMotion]")
{
    auto path = receiver_test_quarter_arc();
    ReceiverRootMetrics metrics;
    REQUIRE(measure_receiver_root(path, 0., metrics));
    CHECK(metrics.nominal_mm3 == Approx(1.2566370614359172).margin(1e-10));
    const auto identity = support_receiver_entity_fingerprint(path);
    REQUIRE(identity != 0);
    path.reverse();
    REQUIRE(measure_receiver_root(path, 0., metrics));
    CHECK(metrics.nominal_mm3 == Approx(1.2566370614359172).margin(1e-10));
    CHECK(support_receiver_entity_fingerprint(path) != identity);
    path.polyline.fitting_result.front().arc_data.length *= .9;
    CHECK(support_receiver_entity_fingerprint(path) == 0);
    CHECK_FALSE(measure_receiver_root(path, 0., metrics));
}

TEST_CASE("Accepted complementary fits keep their signed angle consistent with the circle",
          "[FlushReceiver][ReceiverArcMotion][ComplementArc]")
{
    const int sign = GENERATE(1, -1);
    // Middle samples initially suggest the short arc; the supplied path length
    // selects the complementary major arc, whose last samples agree.
    Points points = {Point(1000000, 0), Point(707107, 707107), Point(0, 1000000),
                     Point(707106, -707108), Point(707108, -707106), Point(-1000000, 0),
                     Point(-707107, -707107), Point(0, -1000000)};
    for (auto& point : points) point.y() *= sign;
    ArcSegment arc;
    REQUIRE(ArcSegment::try_create_arc(points, arc, scale_(15. * PI), scale_(20.), scale_(20.)));
    CHECK(arc.direction == (sign > 0 ? ArcDirection::Arc_Dir_CCW : ArcDirection::Arc_Dir_CW));
    CHECK(arc.angle_radians == Approx(sign * 1.5 * PI).margin(1e-5));
    CHECK(arc.length == Approx(std::abs(arc.angle_radians) * arc.radius).margin(1e-5));
    ExtrusionPath path(erSupportMaterial, .08, .44f, .2f);
    path.polyline.points = {arc.start_point, arc.end_point};
    path.polyline.fitting_result = {{0, 1, sign > 0 ? EMovePathType::Arc_move_ccw : EMovePathType::Arc_move_cw, arc}};
    ReceiverRootMetrics metrics;
    CHECK(measure_receiver_root(path, 0., metrics));
    CHECK(support_receiver_entity_fingerprint(path) != 0);
}

TEST_CASE("Skeleton volume intervals cut the circle at the requested arc length", "[FlushReceiver][ReceiverArcMotion]")
{
    auto path = receiver_test_quarter_arc(erInternalInfill);
    path.set_locked_zag_skeleton(true);
    const auto original_points = path.polyline.points;
    const double half_volume = .6283185307179586;
    const auto first = receiver_source_interval(path, 0., half_volume);
    const auto second = receiver_source_interval(path, half_volume, 2. * half_volume);
    REQUIRE(first != nullptr);
    REQUIRE(second != nullptr);
    const auto* a = dynamic_cast<const ExtrusionPath*>(first.get());
    const auto* b = dynamic_cast<const ExtrusionPath*>(second.get());
    REQUIRE(a != nullptr);
    REQUIRE(b != nullptr);
    CHECK(a->last_point() == b->first_point());
    CHECK(unscale<double>(a->last_point().x()) == Approx(27.0710678119).margin(2e-6));
    CHECK(unscale<double>(a->last_point().y()) == Approx(27.0710678119).margin(2e-6));
    ReceiverRootMetrics metrics;
    REQUIRE(measure_receiver_root(*a, 0., metrics));
    CHECK(metrics.nominal_mm3 == Approx(half_volume).margin(1e-6));
    REQUIRE(measure_receiver_root(*b, 0., metrics));
    CHECK(metrics.nominal_mm3 == Approx(half_volume).margin(1e-6));
    REQUIRE_FALSE(a->polyline.fitting_result.empty());
    REQUIRE_FALSE(b->polyline.fitting_result.empty());
    CHECK(a->polyline.fitting_result.front().path_type == EMovePathType::Arc_move_ccw);
    CHECK(b->polyline.fitting_result.front().path_type == EMovePathType::Arc_move_ccw);
    CHECK(path.polyline.points == original_points);
}

TEST_CASE("Organic source capture preserves fitted body and interface guards", "[OrganicSupportProgram][ReceiverArcMotion]")
{
    OrganicProgramFixture fixture;
    auto* body = organic_first_path(*fixture.layers[5]->support_fills.entities.front());
    REQUIRE(body != nullptr);
    *body = receiver_test_quarter_arc();
    auto* guard = organic_first_path(*fixture.layers[1]->support_fills.entities.front());
    REQUIRE(guard != nullptr);
    *guard = receiver_test_quarter_arc(erSupportMaterialInterface);
    REQUIRE(capture_native_organic_support_programs(*fixture.object));
    const auto& program = fixture.program();
    REQUIRE(validate_organic_support_program(*fixture.object, *fixture.layers[5], program.program_id,
        program.source_generation, program.geometry_fingerprint));
    guard->polyline.fitting_result.front().arc_data.center.x() += scale_(.1);
    CHECK_FALSE(validate_organic_support_program(*fixture.object, *fixture.layers[5], program.program_id,
        program.source_generation, program.geometry_fingerprint));
}


TEST_CASE("Arc intervals conserve mixed motion in both directions across zero", "[FlushReceiver][ReceiverArcMotion]")
{
    const bool clockwise = GENERATE(false, true);
    const double sweep = GENERATE(.1, M_PI * .5, M_PI * 1.5);
    const double radius = GENERATE(.1, 10., 1000.);
    const Point center = Point::new_scale(20., 20.);
    const auto at = [&](double theta) { return Point::new_scale(20. + radius * std::cos(theta), 20. + radius * std::sin(theta)); };
    const double start = 6.1, end = start + (clockwise ? -sweep : sweep);
    Polyline source;
    source.points = {at(start), at(end)};
    ArcSegment arc(center, scale_(radius), source.front(), source.back(),
        clockwise ? ArcDirection::Arc_Dir_CW : ArcDirection::Arc_Dir_CCW);
    source.fitting_result.push_back({0, 1, clockwise ? EMovePathType::Arc_move_cw : EMovePathType::Arc_move_ccw, arc});
    const double length = receiver_motion_length(source);
    REQUIRE(std::isfinite(length));
    CHECK(receiver_motion_point_count(source) == 2);
    double sum = 0.;
    Point previous = source.front();
    for (int i = 0; i < 5; ++i) {
        Polyline part;
        REQUIRE(receiver_motion_slice(source, length * i / 5., length * (i + 1) / 5., part));
        CHECK(part.front() == previous);
        CHECK(receiver_motion_has_arcs(part));
        CHECK(receiver_motion_point_count(part) == 2);
        sum += receiver_motion_length(part);
        previous = part.back();
    }
    CHECK(previous == source.back());
    CHECK(sum == Approx(length).margin(1e-8));
    Polyline too_small;
    CHECK_FALSE(receiver_motion_slice(source, 0., 1e-12, too_small));
    source.reverse();
    CHECK(receiver_motion_length(source) == Approx(length).margin(1e-8));
}

TEST_CASE("Mixed line arc intervals preserve joins and reject stale fits", "[FlushReceiver][ReceiverArcMotion]")
{
    auto path = receiver_test_quarter_arc();
    auto& poly = path.polyline;
    poly.points.insert(poly.points.begin(), Point::new_scale(30., 10.));
    poly.fitting_result.front().start_point_index++;
    poly.fitting_result.front().end_point_index++;
    poly.fitting_result.insert(poly.fitting_result.begin(), {0, 1, EMovePathType::Linear_move, {}});
    poly.points.push_back(Point::new_scale(10., 30.));
    poly.fitting_result.push_back({17, 18, EMovePathType::Linear_move, {}});
    const double length = receiver_motion_length(poly);
    REQUIRE(length == Approx(20. + 5. * M_PI));
    Polyline a, b;
    REQUIRE(receiver_motion_slice(poly, 3., 20., a));
    REQUIRE(receiver_motion_slice(poly, 20., length, b));
    CHECK(a.back() == b.front());
    CHECK(receiver_motion_length(a) + receiver_motion_length(b) == Approx(length - 3.).margin(1e-6));
    CHECK(receiver_motion_point_count(poly) == 4);
    const int corruption = GENERATE(0, 1, 2, 3, 4, 5);
    auto& fit = poly.fitting_result[1];
    if (corruption == 0) fit.start_point_index = 0;
    if (corruption == 1) fit.arc_data.radius *= 1.1;
    if (corruption == 2) fit.arc_data.end_point.x() += scale_(.1);
    if (corruption == 3) fit.arc_data.direction = ArcDirection::Arc_Dir_CW;
    if (corruption == 4) fit.arc_data.length = std::numeric_limits<double>::quiet_NaN();
    if (corruption == 5) fit.arc_data.polar_start_theta += .1;
    CHECK_FALSE(std::isfinite(receiver_motion_length(poly)));
    CHECK(support_receiver_entity_fingerprint(path) == 0);
}

TEST_CASE("Arc support seams retain fitted motion and account for the real clip length", "[FlushReceiver][ReceiverArcMotion]")
{
    ExtrusionLoop loop;
    for (int i = 0; i < 4; ++i) {
        auto path = receiver_test_quarter_arc();
        for (auto& point : path.polyline.points) point.rotate(i * M_PI * .5, Point::new_scale(20., 20.));
        const ArcSegment arc(Point::new_scale(20., 20.), scale_(10.), path.first_point(), path.last_point(), ArcDirection::Arc_Dir_CCW);
        path.polyline.fitting_result = {{0, path.polyline.size() - 1, EMovePathType::Arc_move_ccw, arc}};
        loop.paths.push_back(path);
    }
    const double volume = receiver_motion_volume(loop);
    REQUIRE(std::isfinite(volume));
    const double clip = GENERATE(0., .3, 17.);
    REQUIRE(receiver_motion_rotate_loop(loop, Point::new_scale(27., 27.)));
    CHECK(unscale<double>(loop.first_point().x()) == Approx(27.0710678).margin(2e-6));
    CHECK(receiver_motion_volume(loop) == Approx(volume).margin(1e-6));
    ExtrusionPaths clipped;
    REQUIRE(receiver_motion_clip_end(loop.paths, clip, clipped));
    REQUIRE_FALSE(clipped.empty());
    double actual = 0.;
    for (std::size_t i = 0; i < clipped.size(); ++i) {
        actual += receiver_motion_volume(clipped[i]);
        CHECK(receiver_motion_has_arcs(clipped[i].polyline));
        if (i) CHECK(clipped[i - 1].last_point() == clipped[i].first_point());
    }
    CHECK(actual == Approx(volume - clip * .08).margin(1e-6));
}

TEST_CASE("Curved footprint follows the arc instead of the mirror chord", "[FlushReceiver][ReceiverArcMotion]")
{
    auto path = receiver_test_quarter_arc();
    // Deliberately sparse mirror: admissible G2/G3 geometry is in the fit.
    const auto last = path.last_point();
    path.polyline.points.resize(1);
    path.polyline.points.push_back(last);
    path.polyline.fitting_result.front().end_point_index = 1;
    const auto outer = union_ex(receiver_motion_footprint(path, scale_(.22), MotionFootprintBound::Outer));
    const auto inner = union_ex(receiver_motion_footprint(path, scale_(.22), MotionFootprintBound::Inner));
    REQUIRE_FALSE(outer.empty());
    REQUIRE_FALSE(inner.empty());
    const auto contains = [](const ExPolygons& area, Point point) {
        return std::any_of(area.begin(), area.end(), [&](const ExPolygon& p) { return p.contains(point); });
    };
    CHECK(contains(outer, Point::new_scale(27.0710678, 27.0710678)));
    CHECK_FALSE(contains(outer, Point::new_scale(25., 25.)));
    CHECK_FALSE(contains(outer, Point::new_scale(20., 20.)));
    for (int i = 1; i < 100; ++i) {
        const double angle = M_PI * .5 * i / 100.;
        for (double radius : {9.78, 10.22})
            CHECK(contains(outer, Point::new_scale(20. + radius * std::cos(angle), 20. + radius * std::sin(angle))));
    }
    for (const auto& p : inner)
        for (const auto& point : p.contour.points) {
            const double r = unscale<double>((point.cast<double>() - Point::new_scale(20., 20.).cast<double>()).norm());
            CHECK(r >= 9.78);
            CHECK(r <= 10.22);
        }
}


TEST_CASE("Arc entrance and reverse wipe follow the true curve", "[FlushReceiver][ReceiverArcMotion]")
{
    auto path = receiver_test_quarter_arc(erInternalInfill);
    path.polyline.points = {path.first_point(), path.last_point()};
    path.polyline.fitting_result.front().end_point_index = 1;
    const auto entrance = no_wipe_tower_material_change_entrance(path, scale_(2.));
    REQUIRE(entrance.valid);
    CHECK(unscale<double>(entrance.toolchange.x()) == Approx(20. + 10. * std::cos(.2)).margin(2e-6));
    CHECK(unscale<double>(entrance.toolchange.y()) == Approx(20. + 10. * std::sin(.2)).margin(2e-6));
    REQUIRE(entrance.reverse_wipe.size() > 2);
    CHECK(entrance.reverse_wipe.front() == entrance.toolchange);
    CHECK(entrance.reverse_wipe.back() == path.first_point());
    for (const auto& point : entrance.reverse_wipe.points)
        CHECK(unscale<double>((point.cast<double>() - Point::new_scale(20., 20.).cast<double>()).norm()) == Approx(10.).margin(2e-6));
}

TEST_CASE("Tiny arc cuts cannot become serialized full-circle commands", "[FlushReceiver][ReceiverArcMotion]")
{
    const auto source = receiver_test_quarter_arc().polyline;
    Polyline prefix, suffix;
    REQUIRE(receiver_motion_slice(source, 0., .0002, prefix));
    REQUIRE(receiver_motion_slice(source, receiver_motion_length(source) - .0002, receiver_motion_length(source), suffix));
    CHECK_FALSE(receiver_motion_has_arcs(prefix));
    CHECK_FALSE(receiver_motion_has_arcs(suffix));
    CHECK(receiver_motion_length(prefix) == Approx(.0002).margin(2e-6));
    CHECK(receiver_motion_length(suffix) == Approx(.0002).margin(2e-6));
}

TEST_CASE("Curved lower supply stays behind the exact butt cap planes", "[FlushReceiver][ReceiverArcMotion]")
{
    const auto path = receiver_test_quarter_arc();
    const auto inner = union_ex(receiver_motion_footprint(path, scale_(.22), MotionFootprintBound::Inner));
    REQUIRE_FALSE(inner.empty());
    for (const auto& polygon : inner) {
        CHECK_FALSE(polygon.contains(Point::new_scale(29.79, 19.9981)));
        for (const auto& point : polygon.contour.points) {
            CHECK(point.y() >= scale_(20.));
            CHECK(point.x() >= scale_(20.));
        }
    }
}


TEST_CASE("Arc interval boundaries preserve native joins despite floating-point cancellation", "[FlushReceiver][ReceiverArcMotion]")
{
    auto path = receiver_test_quarter_arc(erInternalInfill);
    path.set_locked_zag_skeleton(true);
    // Fitting retains original endpoints although its center is rounded.
    path.polyline.points.back().y() += 2;
    auto& fit = path.polyline.fitting_result.front();
    fit.arc_data = ArcSegment(fit.arc_data.center, fit.arc_data.radius,
        path.first_point(), path.last_point(), ArcDirection::Arc_Dir_CCW);
    const Point join = path.last_point();
    const double arc_length = receiver_motion_length(path.polyline);
    path.polyline.points.push_back(Point::new_scale(10., 30.));
    path.polyline.fitting_result.push_back({16, 17, EMovePathType::Linear_move, {}});
    Polyline prefix, suffix;
    REQUIRE(receiver_motion_slice(path.polyline, 0., std::nextafter(arc_length, 0.), prefix));
    REQUIRE(receiver_motion_slice(path.polyline, std::nextafter(arc_length, 0.), receiver_motion_length(path.polyline), suffix));
    CHECK(prefix.back() == join);
    CHECK(suffix.front() == join);
    CHECK(receiver_motion_length(prefix) + receiver_motion_length(suffix) == Approx(receiver_motion_length(path.polyline)).margin(1e-9));
    const double volume = receiver_motion_volume(path);
    REQUIRE(receiver_source_interval(path, .053420180323042188, volume) != nullptr);
}


TEST_CASE("Short-radius cuts and XY rounding have an explicit cleaning loss bound", "[FlushReceiver][ReceiverArcMotion]")
{
    ExtrusionPath path(erInternalInfill, 1., .44f, .2f);
    path.set_locked_zag_skeleton(true);
    path.polyline.points = {Point::new_scale(.03, 0.), Point::new_scale(0., .03)};
    path.polyline.fitting_result = {{0, 1, EMovePathType::Arc_move_ccw,
        ArcSegment(Point(0, 0), scale_(.03), path.first_point(), path.last_point(), ArcDirection::Arc_Dir_CCW)}};
    REQUIRE(std::isfinite(receiver_motion_volume(path)));
    const auto part = receiver_source_interval(path, 0., .001);
    REQUIRE(part != nullptr);
    const auto* cut = dynamic_cast<const ExtrusionPath*>(part.get());
    REQUIRE(cut != nullptr);
    CHECK_FALSE(receiver_motion_has_arcs(cut->polyline));
    CHECK(receiver_motion_rounding_loss(*cut) == Approx(receiver_motion_volume(*cut)).margin(1e-12));
    ReceiverRootMetrics metrics;
    REQUIRE(measure_receiver_root(*cut, 0., metrics));
    CHECK(metrics.xy_rounding_loss_mm3 == Approx(metrics.nominal_mm3));
    CHECK(receiver_available_credit_after_clipping_mm3(metrics.nominal_mm3,
        metrics.xy_rounding_loss_mm3, metrics.e_quantization_steps, 2.405) == 0.);
}

TEST_CASE("Arc loop seam snaps to a native join before creating stationary output", "[FlushReceiver][ReceiverArcMotion]")
{
    ExtrusionLoop loop;
    for (int i = 0; i < 4; ++i) {
        ExtrusionPath path(erSupportMaterial, 1., .44f, .2f);
        const auto point = [](double angle) { return Point::new_scale(20. + 10. * std::cos(angle), 20. + 10. * std::sin(angle)); };
        path.polyline.points = {point(M_PI * .25 + i * M_PI * .5), point(M_PI * .25 + (i + 1) * M_PI * .5)};
        path.polyline.fitting_result = {{0, 1, EMovePathType::Arc_move_ccw,
            ArcSegment(Point::new_scale(20., 20.), scale_(10.), path.first_point(), path.last_point(), ArcDirection::Arc_Dir_CCW)}};
        loop.paths.push_back(path);
    }
    const auto first = loop.first_point();
    const double near_angle = M_PI * .25 + .0012 / 10.;
    REQUIRE(receiver_motion_rotate_loop(loop, Point::new_scale(20. + 10. * std::cos(near_angle), 20. + 10. * std::sin(near_angle))));
    CHECK(loop.first_point() == first);
    CHECK(loop.paths.size() == 4);
    CHECK(receiver_motion_rounding_loss(loop) == 0.);
}


namespace {
bool organic_batch_valid(const OrganicProgramFixture& fixture, std::size_t index = 5)
{
    const auto& program = fixture.program(index);
    return validate_organic_support_program(*fixture.object, *fixture.layers[index],
        program.program_id, program.source_generation, program.geometry_fingerprint);
}
}

TEST_CASE("Organic export batches reuse remote geometry and reject changes before publication",
          "[OrganicSupportProgram][NativeSupportValidationBatch]")
{
    const bool arcs = GENERATE(false, true);
    const auto remote_index = GENERATE(std::size_t(0), std::size_t(3));
    OrganicProgramFixture fixture;
    if (arcs) {
        *organic_first_path(*fixture.layers[5]->support_fills.entities[0]) = receiver_test_quarter_arc();
        *organic_first_path(*fixture.layers[remote_index]->support_fills.entities[0]) = receiver_test_quarter_arc();
    }
    fixture.capture();
    auto* remote = organic_first_path(*fixture.layers[remote_index]->support_fills.entities[0]);
    REQUIRE(remote != nullptr);
    {
        TreeValidationBatch batch;
        for (int i = 0; i < 4; ++i) REQUIRE(organic_batch_valid(fixture));
        if (arcs) remote->polyline.fitting_result.front().arc_data.radius += scale_(.01);
        else remote->width += .01f;
        // Deliberately violate immutable export input to exercise the closing fence.
        CHECK(organic_batch_valid(fixture));
        CHECK_THROWS_AS(batch.validate_before_publish(), std::logic_error);
        CHECK_FALSE(organic_batch_valid(fixture));
        CHECK_THROWS_AS(batch.validate_before_publish(), std::logic_error);
    }
    CHECK_FALSE(organic_batch_valid(fixture));
    TreeValidationBatch next;
    CHECK_FALSE(organic_batch_valid(fixture));
    CHECK_NOTHROW(next.validate_before_publish());
}

TEST_CASE("Organic reservation checks share roots only within a read-only template phase",
          "[OrganicSupportProgram][NativeSupportValidationBatch][OrganicReservationValidation]")
{
    OrganicProgramFixture fixture;
    fixture.capture();
    auto& layer = *fixture.layers[5];
    auto* path = organic_first_path(*layer.support_fills.entities[0]);
    REQUIRE(path != nullptr);
    std::vector<const ExtrusionEntity*> excluded;
    const auto valid = [&] { return organic_support_excluded_roots(*fixture.object, layer, excluded); };
    enum class Case { NoBatch, Geometry, Provenance };
    const auto scenario = GENERATE(Case::NoBatch, Case::Geometry, Case::Provenance);
    CAPTURE(scenario);
    if (scenario == Case::NoBatch) {
        FlushReceiver::detail::OrganicReservationValidation phase;
        REQUIRE(valid());
        path->width += .01f;
        CHECK_FALSE(valid());
        return;
    }
    TreeValidationBatch batch;
    if (scenario == Case::Geometry) {
        FlushReceiver::detail::OrganicReservationValidation phase;
        REQUIRE(valid());
        // Deliberately violate immutable input to exercise reuse and the closing check.
        path->width += .01f;
        CHECK(valid());
    } else {
        // Root provenance stays live even within the same phase.
        FlushReceiver::detail::OrganicReservationValidation phase;
        REQUIRE(valid());
        layer.support_fills.set_support_flush_source(0, 1, Source::Unknown);
        CHECK_FALSE(valid());
    }
    CHECK_FALSE(valid());
    {
        FlushReceiver::detail::OrganicReservationValidation next;
        CHECK_FALSE(valid());
    }
    CHECK_THROWS_AS(batch.validate_before_publish(), std::logic_error);
}

TEST_CASE("Organic export batches keep local geometry contracts and source identity fresh",
          "[OrganicSupportProgram][NativeSupportValidationBatch]")
{
    const int damage = GENERATE(0, 1, 2, 3, 4, 5, 6, 7, 8);
    CAPTURE(damage);
    OrganicProgramFixture fixture;
    auto& layer = *fixture.layers[5];
    auto* path = organic_first_path(*layer.support_fills.entities[0]);
    *path = receiver_test_quarter_arc();
    fixture.capture();
    const auto program = fixture.program();
    const auto valid = [&] {
        return validate_organic_support_program(*fixture.object, layer, program.program_id,
            program.source_generation, program.geometry_fingerprint);
    };
    TreeValidationBatch batch;
    REQUIRE(valid());
    if (damage == 0) path->polyline.fitting_result.front().arc_data.radius += scale_(.01);
    else if (damage == 1) ++layer.organic_receiver_metadata->source_generation;
    else if (damage == 2) layer.support_fills.set_support_flush_source(0, 1, Source::Unknown);
    else if (damage == 3) fixture.config().support_style.value = smsTreeOrganic;
    else if (damage == 4) layer.organic_receiver_metadata->native_snapshot.reset();
    else if (damage == 5) std::swap(layer.support_fills.entities[0], layer.support_fills.entities[1]);
    else if (damage == 6) {
        auto& seam = const_cast<PrintRegionConfig&>(fixture.object->all_regions().front().get().config()).seam_gap;
        seam.percent = !seam.percent;
    } else if (damage == 7) layer.organic_receiver_metadata.reset();
    else fixture.object->clear_support_layers();
    if (damage != 8) CHECK_FALSE(valid());
    CHECK_THROWS_AS(batch.validate_before_publish(), std::logic_error);
}

TEST_CASE("Organic export batches never share failed or foreign validation results",
          "[OrganicSupportProgram][NativeSupportValidationBatch]")
{
    OrganicProgramFixture first, second;
    first.capture();
    second.capture();
    auto* remote = organic_first_path(*second.layers[0]->support_fills.entities[0]);
    const float width = remote->width;
    TreeValidationBatch batch;
    REQUIRE(organic_batch_valid(first));
    remote->width += .01f;
    CHECK_FALSE(organic_batch_valid(second));
    remote->width = width;
    REQUIRE(organic_batch_valid(second));
    const auto& program = first.program();
    CHECK_FALSE(validate_organic_support_program(*second.object, *first.layers[5],
        program.program_id, program.source_generation, program.geometry_fingerprint));
    batch.validate_before_publish();
    remote->width += .01f;
    CHECK_FALSE(organic_batch_valid(second));
}

TEST_CASE("Organic export batch state expires on cancellation nesting and publication",
          "[OrganicSupportProgram][NativeSupportValidationBatch]")
{
    OrganicProgramFixture fixture;
    fixture.capture();
    for (int i = 0; i < 2; ++i) {
        TreeValidationBatch batch;
        REQUIRE(organic_batch_valid(fixture));
        REQUIRE(organic_batch_valid(fixture, 3));
        CHECK_NOTHROW(batch.validate_before_publish());
    }
    CHECK_THROWS_AS(([&] {
        TreeValidationBatch outer;
        REQUIRE(organic_batch_valid(fixture));
        CHECK_THROWS_AS(([&] {
            TreeValidationBatch inner;
            REQUIRE(organic_batch_valid(fixture));
            throw std::runtime_error("cancel inner export");
        }()), std::runtime_error);
        REQUIRE(organic_batch_valid(fixture));
        throw std::runtime_error("cancel export");
    }()), std::runtime_error);
    organic_first_path(*fixture.layers[0]->support_fills.entities[0])->width += .01f;
    CHECK_FALSE(organic_batch_valid(fixture));
    TreeValidationBatch next;
    CHECK_FALSE(organic_batch_valid(fixture));
    CHECK_NOTHROW(next.validate_before_publish());
}


TEST_CASE("Organic guard window and program queries share the same export snapshot",
          "[OrganicSupportProgram][NativeSupportValidationBatch]")
{
    OrganicProgramFixture fixture;
    fixture.capture();
    REQUIRE_FALSE(fixture.layers[0]->organic_receiver_metadata);
    std::vector<const ExtrusionEntity*> excluded;
    TreeValidationBatch batch;
    REQUIRE(organic_support_excluded_roots(*fixture.object, *fixture.layers[0], excluded));
    REQUIRE(excluded.empty());
    organic_first_path(*fixture.layers[3]->support_fills.entities[0])->width += .01f;
    CHECK(organic_support_excluded_roots(*fixture.object, *fixture.layers[0], excluded));
    CHECK(organic_batch_valid(fixture));
    // A metadata-free guard remains a freshly checked current query.
    organic_first_path(*fixture.layers[0]->support_fills.entities[0])->width += .01f;
    CHECK_FALSE(organic_support_excluded_roots(*fixture.object, *fixture.layers[0], excluded));
    CHECK_THROWS_AS(batch.validate_before_publish(), std::logic_error);
}


TEST_CASE("Native export reuse distinguishes shared aliases of the same snapshot",
          "[OrganicSupportProgram][NativeSupportValidationBatch][NativeBatchIdentity]")
{
    OrganicProgramFixture fixture(false, true);
    fixture.capture();
    auto* alias = fixture.print.get_object(std::size_t(1));
    alias->set_shared_support_object(fixture.object);
    alias->copy_support_layers_from_shared_object();
    REQUIRE(alias->support_layers() == fixture.object->support_layers());
    const auto program = fixture.program();
    const auto valid_alias = [&] {
        return validate_organic_support_program(*alias, *fixture.layers[5], program.program_id,
            program.source_generation, program.geometry_fingerprint);
    };
    REQUIRE(valid_alias());
    auto* remote = organic_first_path(*fixture.layers[0]->support_fills.entities[0]);
    const float width = remote->width;
    TreeValidationBatch batch;
    REQUIRE(organic_batch_valid(fixture));
    remote->width += .01f;
    // An owner entry must not hide corruption on an alias's FIRST query.
    CHECK_FALSE(valid_alias());
    remote->width = width;
    REQUIRE(valid_alias());
    CHECK_NOTHROW(batch.validate_before_publish());
}

TEST_CASE("Native export reuse distinguishes replacement snapshots of the same object",
          "[OrganicSupportProgram][NativeSupportValidationBatch][NativeBatchIdentity]")
{
    OrganicProgramFixture fixture;
    fixture.capture();
    const auto original = fixture.layers[5]->organic_receiver_metadata->native_snapshot;
    TreeValidationBatch batch;
    REQUIRE(organic_batch_valid(fixture));
    // Re-run the trusted producer boundary to create a distinct, valid source
    // generation. This deliberately violates export's frozen-source contract.
    for (std::size_t index = 2; index < fixture.layers.size(); ++index) {
        auto& layer = *fixture.layers[index];
        layer.organic_receiver_metadata.reset();
        record_organic_support_body_program(layer, 0, layer.support_fills.size(), 16., TreeReceiverRejection::None);
    }
    fixture.capture();
    REQUIRE(fixture.layers[5]->organic_receiver_metadata->native_snapshot != original);
    organic_first_path(*fixture.layers[0]->support_fills.entities[0])->width += .01f;
    CHECK_FALSE(organic_batch_valid(fixture));
    CHECK_THROWS_AS(batch.validate_before_publish(), std::logic_error);
}


TEST_CASE("Organic native interface protects its connected island without blocking a separate island",
          "[OrganicSupportProgram][OrganicLocalWindowProducer]")
{
    OrganicProgramFixture fixture(false, true);
    fixture.object->clear_support_layers(); fixture.layers.clear();
    fixture.config().support_interface_not_for_body.value = true;
    fixture.config().support_interface_filament.value = 1;
    const auto rectangle = [](double x1, double y1, double x2, double y2) {
        return Polygon(Points{Point::new_scale(x1,y1),Point::new_scale(x2,y1),
            Point::new_scale(x2,y2),Point::new_scale(x1,y2)});
    };
    SupportGeneratorLayersPtr raft, bottom, top, base, interfaces, base_interfaces;
    std::vector<std::unique_ptr<SupportGeneratorLayer>> storage;
    const auto add = [&](SupportGeneratorLayersPtr& bucket, SupporLayerType type, double z, Polygons polygons) {
        auto source = std::make_unique<SupportGeneratorLayer>();
        source->layer_type = type; source->height = .2; source->print_z = z; source->bottom_z = z-.2;
        source->polygons = std::move(polygons); bucket.push_back(source.get()); storage.push_back(std::move(source));
    };
    for (unsigned i=0;i<6;++i) {
        const double z=.2*(i+1);
        fixture.layers.push_back(fixture.object->add_support_layer(i,i,.2,z));
        add(base,sltBase,z,{rectangle(0.,0.,12.,12.),rectangle(20.,0.,32.,12.)});
        if(i>0) add(interfaces,sltTopInterface,z,{rectangle(10.,2.,12.,10.)});
    }
    SupportParameters parameters(*fixture.object);
    generate_support_toolpaths(*fixture.object, fixture.layers,fixture.object->config(),parameters,
        fixture.object->slicing_parameters(),raft,bottom,top,base,interfaces,base_interfaces);
    fixture.capture();
    REQUIRE(collect_organic_support_receiver_programs(*fixture.object,*fixture.layers[3]).size()==2);
    for(auto& value: const_cast<PrintConfig&>(fixture.print.config()).flush_volumes_matrix.values)
        if(value>0.) value=.1;
    ToolOrdering ordering(fixture.print,static_cast<unsigned>(-1),false);
    for(auto& tools:ordering.layer_tools()) tools.extruders={0,1};
    plan_receivers(fixture.print,ordering);
    std::size_t reserved=0;
    for(const auto& tools:ordering.layer_tools())
        for(const auto& transition:tools.wiping_extrusions().flush_receiver_plan().transitions)
            for(const auto& receiver:transition.receivers) {
                if(receiver.support_source!=SupportReceiverSource::OrganicShellProgram) continue;
                ++reserved;
                for(const auto& member:receiver.support_members) {
                    Polylines paths; member.entity->collect_polylines(paths);
                    for(const auto& path:paths) for(const auto& point:path.points) CHECK(unscale<double>(point.x())>19.);
                }
                CHECK(validate_organic_support_reservation(fixture.print,tools,receiver,transition.new_filament_id));
            }
    CHECK(reserved>0);
}

namespace {
void organic_local_test_domains(OrganicProgramFixture& fixture, int incomplete = 0, bool one_island = false)
{
    const auto box = [](double low, double high) {
        return Polygon(Points{Point::new_scale(0.,low),Point::new_scale(10.,low),
            Point::new_scale(10.,high),Point::new_scale(0.,high)});
    };
    for (std::size_t i=2;i<fixture.layers.size();++i) {
        auto& layer=*fixture.layers[i];
        layer.organic_receiver_metadata.reset();
        layer.support_fills.append(organic_test_path(erSupportMaterial,10.),Source::OrganicContour);
        layer.support_fills.append(organic_test_path(erSupportMaterial,12.),Source::OrganicContour);
        layer.support_fills.append(organic_test_path(erSupportMaterialInterface,2.),
            incomplete==3 ? Source::Mixed : Source::Interface);
        if(one_island) record_organic_support_body_program(layer,0,4,32.,TreeReceiverRejection::None);
        else {
            record_organic_support_body_program(layer,0,2,16.,TreeReceiverRejection::None);
            record_organic_support_body_program(layer,2,4,16.,TreeReceiverRejection::None);
        }
        record_organic_support_dependencies(layer,0,2,{box(0.,7.)});
        record_organic_support_dependencies(layer,2,4,{box(9.,14.)});
        if(incomplete!=1) record_organic_support_dependencies(layer,4,5,{box(1.,4.)},false);
        if(incomplete==2) record_organic_support_dependencies(layer,0,1,{box(0.,7.)});
    }
}
}

TEST_CASE("Organic complete island windows preserve unknown and shared dependencies",
          "[OrganicSupportProgram][OrganicLocalWindow]")
{
    const int incomplete=GENERATE(0,1,2,3);
    const bool one_island=GENERATE(false,true);
    CAPTURE(incomplete,one_island);
    OrganicProgramFixture fixture(false,true);
    organic_local_test_domains(fixture,incomplete,one_island);
    fixture.capture();
    const auto* dependencies=organic_support_dependencies(*fixture.object,*fixture.layers[5]);
    REQUIRE(dependencies);
    CHECK(dependencies->region_scoped==(incomplete==0));
    for(auto& v: const_cast<PrintConfig&>(fixture.print.config()).flush_volumes_matrix.values) if(v>0.)v=.1;
    // Keep demand on the later tool: otherwise the earlier transition can
    // consume the only remote program before this deadline regression sees it.
    const_cast<PrintConfig&>(fixture.print.config()).flush_volumes_matrix.values[2] = 0.;
    ToolOrdering ordering(fixture.print,static_cast<unsigned>(-1),false);
    for(auto& tools:ordering.layer_tools())tools.extruders={0,1};
    plan_receivers(fixture.print,ordering);
    std::size_t count=0;
    for(const auto& tools:ordering.layer_tools())
        for(const auto& transition:tools.wiping_extrusions().flush_receiver_plan().transitions)
            if (transition.new_filament_id == 1)
            for(const auto& receiver:transition.receivers) {
                if(receiver.support_source!=SupportReceiverSource::OrganicShellProgram)continue;
                ++count;
                REQUIRE(receiver.support_members.size()==2);
                CHECK(receiver.support_members[0].root_index==2);
                CHECK(receiver.support_members[1].root_index==3);
                CHECK(receiver.support_members[1].credit_mm3==0.);
                CHECK(receiver.support_dependency_generation==receiver.source_generation);
                CHECK(validate_organic_support_reservation(fixture.print,tools,receiver,transition.new_filament_id));
                auto damaged=receiver;
                ++damaged.support_dependency_generation;
                CHECK_FALSE(validate_organic_support_reservation(fixture.print,tools,damaged,transition.new_filament_id));
                damaged=receiver;damaged.support_dependency_generation=0;
                CHECK_FALSE(validate_organic_support_reservation(fixture.print,tools,damaged,transition.new_filament_id));
                auto wrong_order=tools;wrong_order.extruders={1,0};
                CHECK_FALSE(validate_organic_support_reservation(fixture.print,wrong_order,receiver,transition.new_filament_id));
            }
    CHECK((count>0)==(incomplete==0 && !one_island));
}

TEST_CASE("Organic interface neighborhoods protect whole disjoint programs but retain remote receivers",
          "[OrganicSupportProgram][OrganicLocalWindow][SupportInterfaceNeighborhood]")
{
    const auto source = GENERATE(Source::TopContact, Source::BottomContact, Source::Interface,
        Source::InterfaceAsBase, Source::BaseInterface, Source::Transition);
    const bool remote_beyond_body = GENERATE(false, true);
    CAPTURE(static_cast<int>(source), remote_beyond_body);
    OrganicProgramFixture fixture(false, true);
    const auto box = [](double low, double high) {
        return Polygon(Points{Point::new_scale(0., low), Point::new_scale(10., low),
            Point::new_scale(10., high), Point::new_scale(0., high)});
    };
    for (std::size_t i = 2; i < fixture.layers.size(); ++i) {
        auto& layer = *fixture.layers[i];
        layer.organic_receiver_metadata.reset();
        layer.support_fills.append(organic_test_path(erSupportMaterial, remote_beyond_body ? -4. : 10.), Source::OrganicContour);
        layer.support_fills.append(organic_test_path(erSupportMaterial, remote_beyond_body ? -2. : 12.), Source::OrganicContour);
        const auto role = source == Source::BaseInterface || source == Source::Transition ?
            erSupportTransition : erSupportMaterialInterface;
        layer.support_fills.append(organic_test_path(role, 6.9), source);
        record_organic_support_body_program(layer, 0, 2, 16., TreeReceiverRejection::None);
        record_organic_support_body_program(layer, 2, 4, 16., TreeReceiverRejection::None);
        // The near body ends at Y=6.3, the interface starts at Y=6.7.
        // Disjoint, but these groups must stay in the normal printing phase together.
        record_organic_support_dependencies(layer, 0, 2, {box(0., 6.3)});
        // The alternative remote group is only 0.5 mm from the protected
        // body, but far from the interface: protection must not cascade.
        record_organic_support_dependencies(layer, 2, 4,
            {remote_beyond_body ? box(-4.5, -.5) : box(9.5, 14.)});
        record_organic_support_dependencies(layer, 4, 5, {box(6.7, 8.2)}, false);
    }
    fixture.capture();
    const auto before = fixture.program().geometry_fingerprint;
    for (auto& volume : const_cast<PrintConfig&>(fixture.print.config()).flush_volumes_matrix.values)
        if (volume > 0.) volume = .1;
    ToolOrdering ordering(fixture.print, static_cast<unsigned>(-1), false);
    for (auto& tools : ordering.layer_tools()) tools.extruders = {0, 1};
    plan_receivers(fixture.print, ordering);
    std::size_t remote_receivers = 0;
    for (const auto& tools : ordering.layer_tools())
        for (const auto& transition : tools.wiping_extrusions().flush_receiver_plan().transitions)
            for (const auto& receiver : transition.receivers) {
                if (receiver.support_source != SupportReceiverSource::OrganicShellProgram) continue;
                REQUIRE(receiver.support_members.size() == 2);
                CHECK(receiver.support_members[0].root_index == 2);
                CHECK(receiver.support_members[1].root_index == 3);
                ++remote_receivers;
                CHECK(validate_organic_support_reservation(fixture.print, tools, receiver, transition.new_filament_id));
            }
    CHECK(remote_receivers > 0);
    CHECK(fixture.program().geometry_fingerprint == before);

    // Execution-time validation must also reject a near program, even when the
    // previous tool deadline would allow this otherwise valid receipt.
    auto near_receiver = fixture.reservation(5);
    const auto* dependencies = organic_support_dependencies(*fixture.object, *fixture.layers[5]);
    REQUIRE(dependencies);
    near_receiver.support_dependency_generation = dependencies->generation;
    LayerTools tools(fixture.layers[5]->print_z);
    tools.extruders = {0, 1};
    CHECK_FALSE(validate_organic_support_reservation(fixture.print, tools, near_receiver, 1));
}

TEST_CASE("Organic local dependency evidence cannot change after capture or inside a scoped query",
          "[OrganicSupportProgram][OrganicLocalWindow][Identity]")
{
    const int damage=GENERATE(0,1,2,3,4);
    const bool remote=GENERATE(false,true);
    CAPTURE(damage,remote);
    OrganicProgramFixture fixture;
    organic_local_test_domains(fixture);
    fixture.capture();
    const auto& layer=*fixture.layers[5];
    const auto scope=detail::make_native_tree_stack_validation_scope(*fixture.object,layer);
    REQUIRE(scope);
    REQUIRE(organic_support_dependencies(*fixture.object,layer)->region_scoped);
    REQUIRE(detail::organic_support_dependencies_scoped(*fixture.object,layer,scope.get()));
    auto& metadata=*fixture.layers[remote ? 3 : 5]->organic_receiver_metadata;
    auto changed=std::make_shared<std::vector<NativeSupportDependencyDomain>>(*metadata.frozen_dependency_domains);
    auto& domains=*changed;
    if(damage==0) domains.front().regions.front().contour.points.front().x()+=scale_(.1);
    if(damage==1) domains.front().roots.pop_back();
    if(damage==2) domains.back().interface_only=!domains.back().interface_only;
    if(damage==3) domains.clear();
    if(damage==4) metadata.dependency_domains.push_back(metadata.frozen_dependency_domains->front());
    else metadata.frozen_dependency_domains=changed;
    CHECK_FALSE(organic_support_dependencies(*fixture.object,layer));
    CHECK_FALSE(detail::organic_support_dependencies_scoped(*fixture.object,layer,scope.get()));
    CHECK(collect_organic_support_receiver_programs(*fixture.object,layer).empty());
    CHECK(detail::collect_organic_support_receiver_programs_scoped(*fixture.object,layer,scope.get()).empty());
}

namespace {
void generate_repaired_organic_islands(OrganicProgramFixture& fixture, bool grow_right_island,
                                      bool repair = true)
{
    fixture.object->clear_support_layers();
    fixture.layers.clear();
    fixture.config().tree_support_organic_validate_repair.value = repair;
    fixture.config().max_bridge_length.value = 2.;
    const auto rectangle = [](double x1, double x2) {
        return Polygon(Points{Point::new_scale(x1, 0.), Point::new_scale(x2, 0.),
            Point::new_scale(x2, 12.), Point::new_scale(x1, 12.)});
    };
    SupportGeneratorLayersPtr raft, bottom, top, base, interfaces, base_interfaces;
    std::vector<std::unique_ptr<SupportGeneratorLayer>> storage;
    for (unsigned index = 0; index < 6; ++index) {
        auto source = std::make_unique<SupportGeneratorLayer>();
        source->layer_type = sltBase;
        source->height = .2;
        source->print_z = .2 * (index + 1);
        source->bottom_z = .2 * index;
        source->polygons = {rectangle(0., 12.), rectangle(30., grow_right_island && index >= 3 ? 42.7 : 42.)};
        fixture.layers.push_back(fixture.object->add_support_layer(index, index, .2, source->print_z));
        base.push_back(source.get());
        storage.push_back(std::move(source));
    }
    const SupportParameters parameters(*fixture.object);
    generate_support_toolpaths(*fixture.object, fixture.layers, fixture.object->config(), parameters,
        fixture.object->slicing_parameters(), raft, bottom, top, base, interfaces, base_interfaces);
}

std::vector<std::uint64_t> organic_native_geometry(const OrganicProgramFixture& fixture)
{
    std::vector<std::uint64_t> result;
    for (const auto* layer : fixture.layers)
        for (const auto* root : layer->support_fills.entities)
            result.push_back(support_receiver_entity_fingerprint(*root));
    return result;
}
}

TEST_CASE("Organic repair retains independent whole islands across a propagated repair",
          "[OrganicSupportProgram][OrganicRepairCompatibility]")
{
    const bool growing = GENERATE(false, true);
    CAPTURE(growing);
    OrganicProgramFixture fixture(false, true);
    generate_repaired_organic_islands(fixture, growing);
    const auto geometry = organic_native_geometry(fixture);
    REQUIRE_FALSE(geometry.empty());
    std::size_t patches = 0;
    for (const auto* layer : fixture.layers)
        for (std::size_t root = 0; root < layer->support_fills.size(); ++root)
            patches += layer->support_fills.support_flush_source(root) == Source::TreeRepair;
    REQUIRE((patches > 0) == growing);
    fixture.capture();
    // The right island grows by 0.7 mm on event 3, within the repair attachment
    // neighborhood of the original right contour. Repair propagates through events 2
    // and 1; the complete left island remains independent on all three events.
    for (std::size_t index = 1; index <= 3; ++index) {
        CAPTURE(index);
        const auto& layer = *fixture.layers[index];
        const auto programs = collect_organic_support_receiver_programs(*fixture.object, layer);
        REQUIRE(programs.size() == (growing ? 1u : 2u));
        const auto& protected_roots = layer.organic_receiver_metadata->repair_protected_roots;
        CHECK(protected_roots.empty() == !growing);
        for (const auto* program : programs) {
            REQUIRE_FALSE(program->members.empty());
            for (const auto& member : program->members) {
                CHECK(member.source == Source::OrganicContour);
                if (growing) {
                    Polylines paths;
                    member.entity->collect_polylines(paths);
                    for (const auto& path : paths)
                        for (const auto& point : path.points) CHECK(unscale<double>(point.x()) < 13.);
                }
            }
        }
    }
    ToolOrdering ordering(fixture.print, static_cast<unsigned>(-1), false);
    for (auto& tools : ordering.layer_tools()) tools.extruders = {0, 1};
    plan_receivers(fixture.print, ordering);
    std::size_t reserved = 0;
    for (const auto& tools : ordering.layer_tools())
        for (const auto& transition : tools.wiping_extrusions().flush_receiver_plan().transitions)
            for (const auto& receiver : transition.receivers) {
                if (receiver.support_source != SupportReceiverSource::OrganicShellProgram) continue;
                ++reserved;
                const auto* program = organic_support_program(*receiver.support_layer, receiver.support_program_id,
                    receiver.source_generation);
                REQUIRE(program != nullptr);
                CHECK(receiver.support_member_begin == 0);
                CHECK(receiver.support_members.size() == program->members.size());
                CHECK(validate_organic_support_reservation(fixture.print, tools, receiver, transition.new_filament_id));
            }
    CHECK(reserved > 0);
    CHECK(organic_native_geometry(fixture) == geometry);
}
TEST_CASE("Organic repair protection cannot be removed after capture or inside a scoped query",
          "[OrganicSupportProgram][OrganicRepairCompatibility][Identity]")
{
    const bool remote = GENERATE(false, true);
    OrganicProgramFixture fixture;
    generate_repaired_organic_islands(fixture, true);
    fixture.capture();
    const auto& layer = *fixture.layers[3];
    const auto scope = detail::make_native_tree_stack_validation_scope(*fixture.object, layer);
    REQUIRE(scope);
    REQUIRE(collect_organic_support_receiver_programs(*fixture.object, layer).size() == 1);
    auto& guards = fixture.layers[remote ? 1 : 3]->organic_receiver_metadata->repair_protected_roots;
    REQUIRE_FALSE(guards.empty());
    guards.pop_back();
    CHECK(collect_organic_support_receiver_programs(*fixture.object, layer).empty());
    CHECK(detail::collect_organic_support_receiver_programs_scoped(*fixture.object, layer, scope.get()).empty());
}

TEST_CASE("Organic repair without complete local dependency evidence stays protected",
          "[OrganicSupportProgram][OrganicRepairCompatibility]")
{
    OrganicProgramFixture fixture;
    generate_repaired_organic_islands(fixture, true);
    auto& layer = *fixture.layers[2];
    REQUIRE_FALSE(layer.organic_receiver_metadata->repair_protected_roots.empty());
    layer.organic_receiver_metadata->dependency_domains.clear();
    fixture.capture();
    REQUIRE(organic_support_dependencies(*fixture.object, layer));
    CHECK_FALSE(organic_support_dependencies(*fixture.object, layer)->region_scoped);
    CHECK(collect_organic_support_receiver_programs(*fixture.object, layer).empty());
}

TEST_CASE("Organic repair guard geometry remains part of the complete source receipt",
          "[OrganicSupportProgram][OrganicRepairCompatibility][Identity]")
{
    OrganicProgramFixture fixture;
    generate_repaired_organic_islands(fixture, true);
    fixture.capture();
    const auto& layer = *fixture.layers[3];
    REQUIRE(collect_organic_support_receiver_programs(*fixture.object, layer).size() == 1);
    auto& guards = fixture.layers[1]->organic_receiver_metadata->repair_protected_roots;
    REQUIRE_FALSE(guards.empty());
    auto* path = organic_first_path(*const_cast<ExtrusionEntity*>(guards.front()));
    REQUIRE(path != nullptr);
    path->polyline.points.front().x() += scale_(.1);
    CHECK(collect_organic_support_receiver_programs(*fixture.object, layer).empty());
}

namespace {
std::vector<ContourSupportLayerInput> repair_endpoint_layers(bool remote_discarded_candidate = false)
{
    std::vector<ContourSupportLayerInput> layers(2);
    for (std::size_t i = 0; i < layers.size(); ++i) {
        layers[i].valid = true;
        layers[i].line_width = scale_(.4);
        layers[i].print_z = .2 * (i + 1);
    }
    layers[0].layer_contours = {Polyline{Points{Point::new_scale(9.5, 10.), Point::new_scale(9.7, 10.)}}};
    layers[1].layer_contours = {Polyline{Points{Point::new_scale(10., 10.), Point::new_scale(15., 10.)}}};
    if (remote_discarded_candidate)
        // Long enough for initial demand (>2 widths), but too short to be an
        // independent unanchored patch (<=4 widths). It never enters a trail.
        layers[1].layer_contours.push_back(Polyline{Points{Point::new_scale(30., 10.), Point::new_scale(31.2, 10.)}});
    return layers;
}
}

TEST_CASE("Organic repair protection covers an end-on attachment beyond an open patch endpoint",
          "[OrganicRepairCompatibility][OrganicRepairReview]")
{
    const auto plan = plan_tree_contour_repair_paths(repair_endpoint_layers(), 0, scale_(2.), false, true);
    REQUIRE_FALSE(plan.patch_paths_by_layer[0].empty());
    const auto influence = union_ex(plan.repair_influence_by_layer[0]);
    const auto anchor = Point::new_scale(9.6, 10.);
    CHECK(std::any_of(influence.begin(), influence.end(), [&](const ExPolygon& region) { return region.contains(anchor); }));
}

TEST_CASE("A discarded remote repair candidate does not guard an unrelated original island",
          "[OrganicRepairCompatibility][OrganicRepairReview]")
{
    const auto plan = plan_tree_contour_repair_paths(repair_endpoint_layers(true), 0, scale_(2.), false, true);
    REQUIRE_FALSE(plan.patch_paths_by_layer[0].empty());
    for (const auto& path : plan.patch_paths_by_layer[0])
        for (const auto& point : path.points) REQUIRE(unscale<double>(point.x()) < 20.);
    const auto influence = union_ex(plan.repair_influence_by_layer[1]);
    const auto remote = Point::new_scale(30.6, 10.);
    CHECK(std::none_of(influence.begin(), influence.end(), [&](const ExPolygon& region) { return region.contains(remote); }));
}

TEST_CASE("Repair callers not requesting receiver evidence do not build influence geometry",
          "[OrganicRepairCompatibility][OrganicRepairReview]")
{
    const auto plan = plan_tree_contour_repair_paths(repair_endpoint_layers(), 0, scale_(2.), false);
    REQUIRE_FALSE(plan.patch_paths_by_layer[0].empty());
    CHECK(plan.repair_influence_by_layer.empty());
    const auto recorded = plan_tree_contour_repair_paths(repair_endpoint_layers(), 0, scale_(2.), false, true);
    REQUIRE(recorded.patch_paths_by_layer.size() == plan.patch_paths_by_layer.size());
    for (std::size_t layer = 0; layer < plan.patch_paths_by_layer.size(); ++layer) {
        REQUIRE(recorded.patch_paths_by_layer[layer].size() == plan.patch_paths_by_layer[layer].size());
        for (std::size_t path = 0; path < plan.patch_paths_by_layer[layer].size(); ++path)
            CHECK(recorded.patch_paths_by_layer[layer][path].points == plan.patch_paths_by_layer[layer][path].points);
    }
}

TEST_CASE("Organic repair provenance seals bridge length and effective width for owners and shared aliases",
          "[OrganicSupportProgram][OrganicRepairCompatibility][OrganicRepairReview][Identity]")
{
    const bool width = GENERATE(false, true);
    const int phase = GENERATE(0, 1, 2); // before capture, after capture, shared alias
    CAPTURE(width, phase);
    OrganicProgramFixture fixture;
    generate_repaired_organic_islands(fixture, true);
    const auto mutate = [&](PrintObject& object) {
        auto& config = const_cast<PrintObjectConfig&>(object.config());
        if (width) config.set_deserialize_strict("support_line_width", "0.6");
        else config.max_bridge_length.value = 8.;
    };
    if (phase == 0) {
        mutate(*fixture.object);
        CHECK_FALSE(capture_native_organic_support_programs(*fixture.object));
        return;
    }
    fixture.capture();
    auto* query = fixture.object;
    if (phase == 2) {
        query = fixture.print.get_object(std::size_t(1));
        const_cast<PrintObjectConfig&>(query->config()) = fixture.config();
        query->set_shared_support_object(fixture.object);
        query->copy_support_layers_from_shared_object();
    }
    const auto& layer = *fixture.layers[3];
    const auto programs = collect_organic_support_receiver_programs(*query, layer);
    REQUIRE(programs.size() == 1);
    const auto program = *programs.front();
    mutate(*query);
    CHECK(collect_organic_support_receiver_programs(*query, layer).empty());
    CHECK_FALSE(validate_organic_support_program(*query, layer, program.program_id,
        program.source_generation, program.geometry_fingerprint));
}
