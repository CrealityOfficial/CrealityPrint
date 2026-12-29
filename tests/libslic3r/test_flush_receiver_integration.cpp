#include <chrono>
#include <catch2/catch.hpp>

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Exception.hpp"
#include "libslic3r/FDM/FlushReceiver/Diagnostics.hpp"
#include "libslic3r/FDM/FlushReceiver/Plan.hpp"
#include "libslic3r/FDM/NoWipeTowerMaterialChange.hpp"
#include "libslic3r/FDM/FlushReceiver/Support.hpp"
#include "libslic3r/FDM/FlushReceiver/Motion.hpp"
#include "libslic3r/FDM/FlushReceiver/Program.hpp"
#include "libslic3r/Fill/Fill.hpp"
#include "libslic3r/Flow.hpp"
#include "libslic3r/Format/STL.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/GCode.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/support_new/SupportParameters.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Utils.hpp"

#include <boost/filesystem.hpp>
#include <algorithm>
#include <cmath>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <initializer_list>
#include <iterator>
#include <map>
#include <limits>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace Slic3r;

namespace {
constexpr double fixture_filament_area = PI * 1.75 * 1.75 / 4.;
const char* receiver_change_template =
    "T[next_extruder]\nM221 S100\nM200 D0\nG17\nM83\n; FLUSH_START\nG1 E[flush_length] F200\n"
    "; FLUSH_END\nG90\nM82\nG92 E0\n";

DynamicPrintConfig receiver_project_defaults()
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    // The single-filament defaults are not constraints supplied by a 3MF.
    // Leave these absent so the importer validates only the archive's arrays.
    for (const auto& key : filament_constraint_keys())
        config.erase(key);
    return config;
}

DynamicPrintConfig receiver_config()
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict("prime_tower_toolchange_at_start", "1");
    config.set_num_filaments(2);
    const std::initializer_list<std::pair<const char*, const char*>> settings = {
        {"enable_prime_tower", "0"},
        {"flush_into_solid_skeleton", "0"}, {"single_extruder_multi_material", "1"},
        {"multicolor_method", "1"},
        {"nozzle_diameter", "0.4"}, {"filament_diameter", "1.75,1.75"},
        {"filament_map", "1,1"}, {"filament_map_2", "0,0"}, {"filament_map_mode", "Manual"},
        {"filament_type", "PLA;PLA"}, {"filament_soluble", "0,0"},
        {"filament_is_support", "0,0"}, {"filament_flow_ratio", "1,1"},
        {"nozzle_temperature", "210,210"}, {"nozzle_temperature_initial_layer", "210,210"},
        {"print_flow_ratio", "1"}, {"printer_model", "ReceiverTest"},
        {"gcode_flavor", "marlin2"}, {"print_sequence", "by layer"},
        {"timelapse_type", "-1"}, {"time_lapse_gcode", ""}, {"exclude_object", "0"},
        {"layer_height", "0.2"}, {"initial_layer_print_height", "0.2"},
        {"top_shell_layers", "2"}, {"bottom_shell_layers", "2"},
        {"sparse_infill_density", "0%"}, {"flush_into_skeleton", "1"}, {"prime_volume", "0"},
        {"flush_into_objects", "0"}, {"flush_into_infill", "0"}, {"flush_into_support", "1"},
        {"enable_support", "1"}, {"support_type", "normal(auto)"}, {"support_style", "grid"},
        {"support_filament", "0"}, {"support_interface_filament", "0"},
        {"support_interface_top_layers", "2"}, {"support_interface_bottom_layers", "2"},
        {"support_top_z_distance", "0.2"}, {"support_bottom_z_distance", "0.2"},
        {"independent_support_layer_height", "0"},
        {"support_base_pattern_spacing", "2"}, {"support_threshold_angle", "45"},
        {"support_critical_regions_only", "0"}, {"tree_support_wall_count", "0"},
        {"raft_layers", "0"}, {"brim_type", "no_brim"}, {"skirt_loops", "0"},
        {"enable_arc_fitting", "0"}, {"wipe", "0"}, {"retraction_length", "0"},
        {"retract_length_toolchange", "0"}, {"z_hop", "0"},
        {"flush_volumes_matrix", "0,20,20,0"}, {"flush_multiplier", "1"},
        {"transmittance_matrix", "0,0.8,0.8,0"},
        {"filament_minimal_purge_on_wipe_tower", "5,5"},
        {"machine_start_gcode", "G90\nM82\nG92 E0\n"}, {"machine_end_gcode", "M400\n"},
        {"before_layer_change_gcode", "; fixture layer hook\n"},
        {"layer_change_gcode", "  ; another safe comment\n"},
        {"change_filament_gcode", receiver_change_template}
    };
    for (const auto& setting : settings) {
        INFO("fixture config key: " << setting.first);
        REQUIRE(print_config_def.get(setting.first) != nullptr);
        config.set_deserialize_strict(setting.first, setting.second);
    }
    return config;
}

void add_partition_third_model(Model& model)
{
    auto* third = model.add_object();
    third->name = "partition-third-material";
    third->add_volume(make_cube(8., 8., 3.8))->config.set_key_value("extruder", new ConfigOptionInt(3));
    third->add_instance()->set_offset(Vec3d(150., 30., 0.));
    third->ensure_on_bed();
}

// The cantilever has 3 mm of real support below its roof. A second material's
// cube guarantees actual SEMM changes on the same object/support Z events. Two
// prototype instances exercise independent capacity and execution identities.
struct ReceiverPrintFixture {
    Model model;
    Print print;

    explicit ReceiverPrintFixture(DynamicPrintConfig config, bool cantilever = true,
                                  bool expected_mode = true, bool custom_event = false, bool branch_fixture = false,
                                  bool regional_fixture = false, std::size_t support_copies = 2,
                                  double support_height = 3., double support_depth = 14.,
                                  bool single_overhang = false, double support_stem_width = 4.)
    {
        const auto resources = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources";
        REQUIRE(boost::filesystem::is_directory(resources));
        set_resources_dir(resources.string());
        ModelObject* first = model.add_object();
        first->name = "receiver-cantilever";
        TriangleMesh mesh = branch_fixture ? make_cube(3., 8., 6.) :
            cantilever ? make_cube(support_stem_width, support_depth, support_height) : make_cube(24., 14., 3.8);
        if (cantilever) {
            mesh.translate(Vec3f(branch_fixture ? 3.f : single_overhang ? 0.f : 10.f, 0.f, 0.f));
            TriangleMesh roof = branch_fixture ? make_cube(9., 8., 0.8) : make_cube(24., support_depth, 0.8);
            roof.translate(Vec3f(0.f, 0.f, branch_fixture ? 6.f : float(support_height)));
            mesh.merge(roof);
            if (regional_fixture) {
                // A separate, shorter island has interface paths while the tall
                // island still has real branch interiors at the SAME canonical Z.
                // Native generation supplies all domains and provenance; no test
                // tags, paths or region relationships are injected here.
                TriangleMesh low_stem = make_cube(3., 8., 1.4);
                low_stem.translate(Vec3f(23.f, 0.f, 0.f));
                TriangleMesh low_roof = make_cube(9., 8., 0.8);
                low_roof.translate(Vec3f(20.f, 0.f, 1.4f));
                mesh.merge(low_stem);
                mesh.merge(low_roof);
            }
        }
        first->add_volume(mesh)->config.set_key_value("extruder", new ConfigOptionInt(1));
        REQUIRE(support_copies > 0);
        for (std::size_t copy = 0; copy < support_copies; ++copy)
            first->add_instance()->set_offset(Vec3d(30. + 40. * double(copy), 30., 0.));
        first->ensure_on_bed();
        ModelObject* second = model.add_object();
        second->name = "receiver-second-filament";
        second->add_volume(make_cube(10., 10., branch_fixture ? 6.8 : support_height + .8))->config.set_key_value("extruder", new ConfigOptionInt(2));
        second->add_instance()->set_offset(Vec3d(120., 30., 0.));
        second->ensure_on_bed();
        if (custom_event) {
            auto& events = model.plates_custom_gcodes[model.curr_plate_index];
            events.mode = CustomGCode::MultiExtruder;
            events.gcodes.push_back({1., CustomGCode::Custom, 1, "", "; fixture custom event\n"});
        }
        const bool third_material = config.option<ConfigOptionFloats>("filament_diameter")->size() == 3;
        if (third_material) add_partition_third_model(model);
        print.apply(model, config);
        print.set_status_silent();
        print.process();
        REQUIRE(FlushReceiver::global_eligibility(print) == expected_mode);
        REQUIRE(print.used_physical_extruders().size() == (third_material ? 3 : 2));
        REQUIRE(print.objects().size() == (third_material ? 3 : 2));
    }

    size_t body_groups() const
    {
        size_t count = 0;
        for (const PrintObject* object : print.objects())
            for (const SupportLayer* layer : object->support_layers())
                for (size_t i = 0; i < layer->support_fills.size(); ++i)
                    if (layer->support_fills.support_flush_source(i) == SupportFlushPathSource::BodyInfill)
                        ++count;
        return count;
    }

    void forget_support_sources()
    {
        for (const PrintObject* object : print.objects())
            for (SupportLayer* layer : object->support_layers())
                layer->support_fills.set_support_flush_source(0, layer->support_fills.size(), SupportFlushPathSource::Unknown);
    }
};

struct Budget {
    double required = 0., external = 0., credit = 0., support = 0., skeleton = 0.;
    double receiver_print = 0.;
    size_t transitions = 0, receivers = 0;
    std::set<std::pair<size_t, size_t>> support_instances;
};

Budget check_budget(const Print& print, bool require_positive_demand = true)
{
    Budget budget;
    for (const LayerTools& layer : print.tool_ordering()) {
        std::set<FlushReceiver::ReceiverKey> reserved;
        for (const auto& transition : layer.wiping_extrusions().flush_receiver_plan().transitions) {
            ++budget.transitions;
            CHECK(transition.old_filament_id != transition.new_filament_id);
            CHECK(transition.external_mm3 >= transition.external_min_mm3);
            CHECK(transition.required_mm3 == Approx(transition.external_mm3 + transition.internal_credit_mm3).margin(1e-6));
            CHECK(transition.internal_credit_mm3 == Approx(transition.support_credit_mm3() + transition.skeleton_credit_mm3()).margin(1e-6));
            budget.required += transition.required_mm3;
            budget.external += transition.external_mm3;
            budget.credit += transition.internal_credit_mm3;
            budget.support += transition.support_credit_mm3();
            budget.skeleton += transition.skeleton_credit_mm3();
            for (const auto& receiver : transition.receivers) {
                REQUIRE(receiver.entity != nullptr);
                // A program's anchor is not its entire physical claim. Every
                // native member belongs to one object/copy/source container.
                for (const auto& key : receiver.physical_keys())
                    CHECK(reserved.insert(key).second);
                CHECK(receiver.credit_mm3 > 0.);
                CHECK(receiver.credit_mm3 <= receiver.expected_print_mm3);
                const double print_flow = receiver.kind == FlushReceiver::ReceiverKind::SupportBody ?
                    print.default_region_config().print_flow_ratio.value : receiver.region->region().config().print_flow_ratio.value;
                const double target_flow = print.config().filament_flow_ratio.get_at(transition.new_filament_id);
                double nominal = FlushReceiver::receiver_motion_volume(*receiver.output_entity());
                if (FlushReceiver::is_support_program_source(receiver.support_source)) {
                    REQUIRE_FALSE(receiver.support_members.empty());
                    nominal = 0.;
                    double member_credit = 0.;
                    for (const auto& member : receiver.support_members) {
                        REQUIRE(member.entity != nullptr);
                        CHECK(member.expected_print_mm3 ==
                              Approx(FlushReceiver::receiver_motion_volume(*member.entity) * print_flow * target_flow).margin(1e-5));
                        CHECK(member.expected_print_mm3 > 0.);
                        CHECK(member.available_credit_mm3 >= 0.);
                        CHECK(member.credit_mm3 >= 0.);
                        CHECK(member.credit_mm3 <= member.available_credit_mm3);
                        nominal += FlushReceiver::receiver_motion_volume(*member.entity);
                        member_credit += member.credit_mm3;
                    }
                    CHECK(member_credit == Approx(receiver.credit_mm3).margin(1e-6));
                }
                CHECK(receiver.expected_print_mm3 == Approx(nominal * print_flow * target_flow).margin(1e-5));
                budget.receiver_print += receiver.expected_print_mm3;
                ++budget.receivers;
                if (receiver.kind == FlushReceiver::ReceiverKind::SupportBody)
                    budget.support_instances.emplace(receiver.object_id, receiver.instance_id);
            }
        }
    }
    REQUIRE(budget.transitions > 0);
    if (require_positive_demand) CHECK(budget.required > 0.);
    return budget;
}

template<class Map> double sum_volumes(const Map& volumes)
{
    double sum = 0.;
    for (const auto& item : volumes)
        sum += item.second;
    return sum;
}

struct ExportedGCode {
    boost::filesystem::path path = boost::filesystem::temp_directory_path() /
        boost::filesystem::unique_path("support-receiver-%%%%-%%%%.gcode");
    GCodeProcessorResult result;
    GCodeFlavor flavor = gcfMarlinFirmware;
    std::string text;
    ~ExportedGCode()
    {
        boost::system::error_code error;
        boost::filesystem::remove(path, error);
        boost::filesystem::remove(boost::filesystem::path(path.string() + ".tmp"), error);
    }
    void run(Print& print)
    {
        flavor = print.config().gcode_flavor.value;
        print.export_gcode(path.string(), &result);
        print.wait_for_gcode_write();
        std::ifstream input(path.string(), std::ios::binary);
        REQUIRE(input.good());
        text.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
        REQUIRE_FALSE(text.empty());
    }
    size_t receiver_markers() const
    {
        size_t count = 0, offset = 0;
        while ((offset = text.find("; FLUSH_RECEIVER_START ", offset)) != std::string::npos) {
            ++count;
            ++offset;
        }
        return count;
    }
    double external_mm3() const
    {
        // Integrate executed extrusion independently of the production parser.
        // A tail retract does not retrieve already expelled cleaning material;
        // subsequent recovery must pay its debt before any positive E is purge.
        // This also covers the unmodified i8 template's multiple flush blocks,
        // different old/new retract lengths, and both generated E modes.
        bool in_flush = false, relative_e = false;
        double e_position = 0., retracted = 0., deposited = 0.;
        std::istringstream lines(text);
        std::string line;
        while (std::getline(lines, line)) {
            if (line.find("; FLUSH_START") == 0) { in_flush = true; continue; }
            if (line.find("; FLUSH_END") == 0) { in_flush = false; continue; }
            std::istringstream words(line.substr(0, line.find(';')));
            std::string word;
            words >> word;
            if (word == "M82") relative_e = false;
            if (word == "M83") relative_e = true;
            // Marlin clears the E-mode override on G90/G91; Klipper keeps its
            // independent extrusion mode. Count the firmware's actual deltas.
            if (flavor == gcfMarlinLegacy || flavor == gcfMarlinFirmware) {
                if (word == "G90") relative_e = false;
                if (word == "G91") relative_e = true;
            }
            if (word.size() > 1 && word.front() == 'T' && std::isdigit(static_cast<unsigned char>(word[1])))
                retracted = 0.; // Tool-loading commands own incoming recovery.
            if (word != "G1" && word != "G0" && word != "G2" && word != "G3" && word != "G92")
                continue;
            const bool reset = word == "G92";
            while (words >> word)
                if (word.size() > 1 && word.front() == 'E') {
                    const double e = std::stod(word.substr(1));
                    if (reset) {
                        e_position = e;
                        continue;
                    }
                    const double delta = relative_e ? e : e - e_position;
                    e_position = relative_e ? e_position + e : e;
                    if (delta < 0.)
                        retracted -= delta;
                    else {
                        if (in_flush)
                            deposited += std::max(0., delta - retracted);
                        retracted = std::max(0., retracted - delta);
                    }
                }
        }
        return deposited * fixture_filament_area;
    }

};

// Compare executable commands rather than presentation comments or LF/CRLF.
std::string executable_gcode_lines(const std::string& text)
{
    std::string commands = "\n";
    std::istringstream lines(text);
    std::string line;
    while (std::getline(lines, line)) {
        line.erase(line.find(';') == std::string::npos ? line.size() : line.find(';'));
        const size_t first = line.find_first_not_of(" \t\r");
        const size_t last = line.find_last_not_of(" \t\r");
        if (first != std::string::npos)
            commands += line.substr(first, last - first + 1) + "\n";
    }
    return commands;
}

void check_persisted_diagnostics(const ExportedGCode& output, const FlushReceiver::EligibilityIssues& issues,
                                 FlushReceiver::PreviewStatus expected)
{
    std::vector<std::string> messages;
    for (const auto& issue : issues) {
        messages.push_back(issue.message);
        CHECK(output.text.find("; flush_receiver_diagnostic = " + issue.message + "\n") != std::string::npos);
    }
    CHECK(output.result.flush_receiver_diagnostics == messages);
    GCodeProcessor reopened;
    reopened.process_file(output.path.string(), nullptr, false);
    CHECK(reopened.result().flush_receiver_diagnostics == messages);
    const auto status = [](const GCodeProcessorResult& result) {
        const auto& stats = result.print_statistics;
        const bool allocated = sum_volumes(stats.support_receiver_volumes_per_extruder) > 0. ||
                               sum_volumes(stats.skeleton_receiver_volumes_per_extruder) > 0.;
        return FlushReceiver::preview_status(allocated, stats.total_filamentchanges, result.flush_receiver_diagnostics);
    };
    CHECK(status(output.result) == expected);
    CHECK(status(reopened.result()) == expected);
}
} // namespace

TEST_CASE("Flush purpose legend shows only applicable user-facing status", "[FlushReceiver][FlushPurposeLegend]")
{
    using FlushReceiver::PreviewStatus;
    using FlushReceiver::preview_status;
    const std::vector<std::string> legacy_exclusion = {"Disable Exclude objects to reuse support."};
    CHECK(preview_status(false, 2, {}) == PreviewStatus::Inactive);
    CHECK(preview_status(false, 2, {"Unknown diagnostic from another slicer"}) == PreviewStatus::Inactive);
    CHECK(preview_status(false, 2, {"The tool changes have no transferable flushing demand."}) == PreviewStatus::Inactive);
    CHECK(preview_status(false, 0, legacy_exclusion) == PreviewStatus::Inactive);
    CHECK(preview_status(false, 2, legacy_exclusion) == PreviewStatus::ObjectExclusion);
    CHECK(preview_status(true, 2, legacy_exclusion) == PreviewStatus::Allocated);
    CHECK(preview_status(true, 2, {}) == PreviewStatus::Allocated);
    CHECK(preview_status(false, 2, {"No receiver credit was allocated; no recorded qualification rejection explains this result."})
          == PreviewStatus::NoPaths);

    const char* audit = FlushReceiver::DiagnosticMessage::qualification_audit;
    const char* zaa = "Objects using ZAA compensation cannot supply receivers (1020 object checks).";
    CHECK(preview_status(false, 2, {audit, zaa}) == PreviewStatus::NoPathsZaa);
    CHECK(preview_status(false, 2, {zaa, audit}) == PreviewStatus::NoPathsZaa);
    CHECK(preview_status(false, 2, {audit, "Objects using ZAA compensation cannot supply receivers (0 object checks)."}) == PreviewStatus::NoPaths);
    CHECK(preview_status(false, 2, {audit, "Objects using ZAA compensation cannot supply receivers ("}) == PreviewStatus::NoPaths);
    CHECK(preview_status(false, 2, {audit, "The first support layer is protected (2 layer checks)."}) == PreviewStatus::NoPaths);
    CHECK(preview_status(true, 2, {audit, zaa}) == PreviewStatus::Allocated);
    CHECK(preview_status(false, 0, {audit, zaa}) == PreviewStatus::Inactive);
    CHECK(preview_status(false, 2, {zaa, FlushReceiver::DiagnosticMessage::object_exclusion}) == PreviewStatus::ObjectExclusion);
}

TEST_CASE("Automatic model receivers and other paths retain arc fitting",
          "[FlushReceiver][Integration][ReceiverArcFitting]")
{
    const bool automatic_mode = GENERATE(false, true);
    const int entity_type = GENERATE(0, 1, 2);
    const bool existing_fit = GENERATE(false, true);
    INFO("automatic=" << automatic_mode << " entity=" << entity_type << " existing_fit=" << existing_fit);
    auto config = receiver_config();
    config.set_deserialize_strict("resolution", "0.05");
    config.set_deserialize_strict("enable_support", "0");
    config.set_deserialize_strict("enable_arc_fitting", "1");
    config.set_deserialize_strict("prime_tower_toolchange_at_start", automatic_mode ? "1" : "0");
    ReceiverPrintFixture fixture(config, false, automatic_mode);
    REQUIRE(automatic_no_wipe_tower_mode_enabled(fixture.print) == automatic_mode);
    LayerRegion* region = fixture.print.objects().front()->layers().front()->regions().front();
    region->fills.clear();
    region->perimeters.clear();

    const auto has_arc = [](const ExtrusionPath& path) {
        return std::any_of(path.polyline.fitting_result.begin(), path.polyline.fitting_result.end(),
            [](const PathFittingData& fitting) {
                return fitting.path_type == EMovePathType::Arc_move_cw ||
                       fitting.path_type == EMovePathType::Arc_move_ccw;
            });
    };
    auto curve = [&](ExtrusionRole role, bool skeleton, int quadrant) {
        ExtrusionPath path(role, .08, .4f, .2f);
        path.set_locked_zag_skeleton(skeleton);
        for (int index = 0; index <= 16; ++index) {
            const double angle = (quadrant + double(index) / 16.) * PI / 2.;
            path.polyline.append(Point::new_scale(40. + 10. * std::cos(angle), 40. + 10. * std::sin(angle)));
        }
        if (existing_fit) {
            ArcFitter::do_arc_fitting(path.polyline.points, path.polyline.fitting_result, scale_(.05));
            REQUIRE(has_arc(path));
        }
        return path;
    };
    auto add_group = [&](ExtrusionEntityCollection& destination, ExtrusionRole role, bool skeleton) {
        ExtrusionEntity* entity = nullptr;
        if (entity_type == 0) {
            entity = new ExtrusionPath(curve(role, skeleton, 0));
        } else if (entity_type == 1) {
            auto* multi = new ExtrusionMultiPath();
            multi->paths.push_back(curve(role, skeleton, 0));
            multi->paths.push_back(curve(role, skeleton, 1));
            entity = multi;
        } else {
            auto* loop = new ExtrusionLoop();
            for (int quadrant = 0; quadrant < 4; ++quadrant)
                loop->paths.push_back(curve(role, skeleton, quadrant));
            entity = loop;
        }
        auto* nested = new ExtrusionEntityCollection();
        nested->entities.push_back(entity);
        destination.entities.push_back(nested);
    };
    add_group(region->fills, erInternalInfill, true);
    add_group(region->fills, erInternalInfill, false);
    add_group(region->fills, erSkinInfill, true);
    add_group(region->perimeters, erExternalPerimeter, false);

    region->simplify_infill_extrusion_entity();
    region->simplify_wall_extrusion_entity();
    size_t curved_receivers = 0, curved_controls = 0;
    const auto verify = [&](const auto& self, const ExtrusionEntity& entity) -> void {
        if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&entity)) {
            for (const auto* child : collection->entities) self(self, *child);
        } else if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(&entity)) {
            for (const auto& path : multi->paths) self(self, path);
        } else if (const auto* loop = dynamic_cast<const ExtrusionLoop*>(&entity)) {
            for (const auto& path : loop->paths) self(self, path);
        } else {
            const auto* path = dynamic_cast<const ExtrusionPath*>(&entity);
            REQUIRE(path != nullptr);
            CHECK(path->total_volume() > 0.);
            CHECK(path->zaa_path_policy() == ZaaPathPolicy::Conventional);
            if (automatic_mode && path->role() == erInternalInfill && path->is_locked_zag_skeleton()) {
                ++curved_receivers;
                CHECK(has_arc(*path));
                CHECK(std::isfinite(FlushReceiver::receiver_motion_volume(*path)));
                CHECK(path->mm3_per_mm == Approx(.08));
            } else {
                ++curved_controls;
                CHECK(has_arc(*path));
            }
        }
    };
    verify(verify, region->fills);
    verify(verify, region->perimeters);
    CHECK(curved_receivers == (automatic_mode ? (entity_type == 0 ? 1u : entity_type == 1 ? 2u : 4u) : 0u));
    CHECK(curved_controls > 0);
}

TEST_CASE("Inactive timelapse templates preserve support receiving and are not emitted",
          "[FlushReceiver][Integration][InactiveTimelapse]")
{
    auto config = receiver_config();
    config.set_deserialize_strict("time_lapse_gcode", "M5001 P15\nG92 E0\n");
    ReceiverPrintFixture fixture(config);
    REQUIRE(automatic_no_wipe_tower_mode_enabled(fixture.print));
    const Budget budget = check_budget(fixture.print);
    REQUIRE(budget.support > 0.);
    ExportedGCode with_template;
    with_template.run(fixture.print);
    CHECK(with_template.receiver_markers() == budget.receivers);
    CHECK(sum_volumes(with_template.result.print_statistics.support_receiver_volumes_per_extruder) > 0.);
    CHECK(executable_gcode_lines(with_template.text).find("M5001 P15") == std::string::npos);

    config.set_deserialize_strict("time_lapse_gcode", "");
    fixture.print.apply(fixture.model, config);
    fixture.print.process();
    ExportedGCode without_template;
    without_template.run(fixture.print);
    CHECK(executable_gcode_lines(with_template.text) == executable_gcode_lines(without_template.text));

    for (const auto mode : {TimelapseType::tlTraditional, TimelapseType::tlSmooth}) {
        for (const char* script : {"", "M5001 P15\nG92 E0\n"}) {
            config.set_key_value("timelapse_type", new ConfigOptionEnum<TimelapseType>(mode));
            config.set_deserialize_strict("time_lapse_gcode", script);
            fixture.print.apply(fixture.model, config);
            CHECK_FALSE(automatic_no_wipe_tower_mode_enabled(fixture.print));
            CHECK_FALSE(FlushReceiver::global_eligibility(fixture.print));
        }
    }
}

TEST_CASE("Real ordinary support is reserved per copy and printed once", "[FlushReceiver][Integration]")
{
    const bool legacy_multicolor = GENERATE(false, true);
    auto config = receiver_config();
    config.set_deserialize_strict("multicolor_method", legacy_multicolor ? "1" : "0");
    config.set_deserialize_strict("change_filament_gcode",
        std::string("{if multicolor_method}\n") + receiver_change_template + "{endif}\n");
    ReceiverPrintFixture fixture(config);
    REQUIRE(fixture.body_groups() > 0);
    const Budget budget = check_budget(fixture.print);
    REQUIRE(budget.support > 0.);
    CHECK(budget.skeleton == 0.);
    CHECK(budget.support_instances.size() >= 2);
    ExportedGCode receiver;
    receiver.run(fixture.print);
    CHECK(receiver.receiver_markers() == budget.receivers);
    CHECK(receiver.external_mm3() + .001 * budget.transitions >= budget.external);
    CHECK(receiver.external_mm3() < budget.required);
    const auto& actual = receiver.result.print_statistics;
    CHECK(sum_volumes(actual.support_receiver_volumes_per_extruder) == Approx(budget.receiver_print).margin(0.15));
    CHECK(sum_volumes(actual.support_receiver_volumes_per_extruder) <= sum_volumes(actual.support_volumes_per_extruder) + 1e-5);
    CHECK(sum_volumes(actual.skeleton_receiver_volumes_per_extruder) == 0.);

    // Keep the immutable discounted plan, but remove its authorization. Export
    // must return its credit before executing any tool-change template. Comparing
    // the two real exports also catches printing a reserved support group twice.
    fixture.forget_support_sources();
    ExportedGCode fallback;
    fallback.run(fixture.print);
    CHECK(fallback.receiver_markers() == 0);
    CHECK(fallback.external_mm3() + .001 * budget.transitions >= budget.required);
    // The simple external template prints the matrix demand, subject to
    // its normal placeholder serialization precision.
    CHECK(fallback.external_mm3() - receiver.external_mm3() == Approx(budget.credit).margin(0.5));
    CHECK(sum_volumes(fallback.result.print_statistics.support_receiver_volumes_per_extruder) == 0.);
    CHECK(sum_volumes(actual.support_volumes_per_extruder) ==
          Approx(sum_volumes(fallback.result.print_statistics.support_volumes_per_extruder)).margin(0.15));
    CHECK(sum_volumes(actual.model_volumes_per_extruder) ==
          Approx(sum_volumes(fallback.result.print_statistics.model_volumes_per_extruder)).margin(0.15));
}

// Test-only provenance edits keep the finalized tool sequence intact. Print's
// public accessor intentionally exposes a const ordering; this non-const fixture
// owns the underlying ordering, so rebuild only its receiver ledger in place.
static void replan_probe_fixture(Print& print)
{
    FlushReceiver::plan_receivers(print, const_cast<ToolOrdering&>(print.tool_ordering()));
}


// Native-geometry tests need an attainable demand large enough to exercise late
// members and copies. Measure real fixed support; never inject qualifying paths.
static void demand_most_native_capacity(Print& print)
{
    auto& matrix = const_cast<PrintConfig&>(print.config()).flush_volumes_matrix.values;
    const auto original = matrix;
    for (auto& value : matrix) if (value > 0.) value = 1000000.;
    std::vector<double> capacity(matrix.size(), 0.);
    const auto count = std::size_t(std::sqrt(double(matrix.size())));
    {
        const auto contexts = FlushReceiver::density_planning_layers(print, print.tool_ordering());
        for (const auto& context : contexts)
            for (const auto& event : context.evaluate({}).transitions) {
                const auto index = event.old_filament_id * count + event.new_filament_id;
                capacity[index] = std::max(capacity[index], event.internal_credit_mm3);
            }
    }
    for (std::size_t i = 0; i < matrix.size(); ++i)
        matrix[i] = capacity[i] > 0. ? capacity[i] * .99 : original[i];
    replan_probe_fixture(print);
}

TEST_CASE("Ordinary support above the earliest body layer remains a real receiver",
          "[FlushReceiver][Integration][Foundation]")
{
    ReceiverPrintFixture fixture(receiver_config());
    double earliest_body_z = std::numeric_limits<double>::max();
    size_t masked_groups = 0;
    for (const PrintObject* object : fixture.print.objects()) {
        for (SupportLayer* layer : object->support_layers()) {
            if (layer->id() == 0)
                continue;
            bool masked_this_layer = false;
            for (size_t index = 0; index < layer->support_fills.entities.size(); ++index)
                if (layer->support_fills.support_flush_source(index) == SupportFlushPathSource::BodyInfill) {
                    layer->support_fills.set_support_flush_source(index, index + 1, SupportFlushPathSource::Unknown);
                    ++masked_groups;
                    masked_this_layer = true;
                }
            if (masked_this_layer) {
                earliest_body_z = std::min(earliest_body_z, layer->print_z);
                break;
            }
        }
    }
    REQUIRE(masked_groups > 0);
    replan_probe_fixture(fixture.print);
    const Budget budget = check_budget(fixture.print);
    // Previously the fixture only proved capacity in its first 0.4 mm body
    // layer, whose foundation was a flange. Native later support containers
    // can have height=0 while their actual extrusion paths have real height.
    REQUIRE(budget.support > 0.);
    size_t higher_body_receivers = 0;
    for (const LayerTools& layer : fixture.print.tool_ordering())
        for (const auto& transition : layer.wiping_extrusions().flush_receiver_plan().transitions)
            for (const auto& receiver : transition.receivers)
                if (receiver.kind == FlushReceiver::ReceiverKind::SupportBody) {
                    REQUIRE(receiver.source_layer != nullptr);
                    CHECK(receiver.source_layer->print_z > earliest_body_z + EPSILON);
                    ++higher_body_receivers;
                }
    REQUIRE(higher_body_receivers > 0);
    ExportedGCode received;
    received.run(fixture.print);
    CHECK(received.receiver_markers() == budget.receivers);
    CHECK(received.external_mm3() < budget.required);
    const double support_total = sum_volumes(received.result.print_statistics.support_volumes_per_extruder);
    // Replan after revoking all provenance, then compare the same ordinary
    // paths with no receivers. This catches omitted and double-emitted groups.
    fixture.forget_support_sources();
    replan_probe_fixture(fixture.print);
    ExportedGCode fallback;
    fallback.run(fixture.print);
    CHECK(fallback.receiver_markers() == 0);
    CHECK(fallback.external_mm3() - received.external_mm3() == Approx(budget.credit).margin(0.5));
    CHECK(sum_volumes(fallback.result.print_statistics.support_volumes_per_extruder) == Approx(support_total).margin(0.15));
    CHECK(sum_volumes(fallback.result.print_statistics.model_volumes_per_extruder) ==
          Approx(sum_volumes(received.result.print_statistics.model_volumes_per_extruder)).margin(0.15));
}

TEST_CASE("Unknown support body provenance explains zero credit on export and reload",
          "[FlushReceiver][Integration][Diagnostics]")
{
    ReceiverPrintFixture fixture(receiver_config());
    size_t revoked = 0;
    for (const PrintObject* object : fixture.print.objects())
        for (SupportLayer* layer : object->support_layers())
            for (size_t index = 0; index < layer->support_fills.entities.size(); ++index)
                if (layer->support_fills.support_flush_source(index) == SupportFlushPathSource::BodyInfill) {
                    layer->support_fills.set_support_flush_source(index, index + 1, SupportFlushPathSource::Unknown);
                    ++revoked;
                }
    REQUIRE(revoked > 0);
    replan_probe_fixture(fixture.print);
    const Budget budget = check_budget(fixture.print);
    CHECK(budget.support == 0.);
    CHECK(budget.receivers == 0);
    const auto issues = FlushReceiver::diagnose(fixture.print, fixture.print.tool_ordering());
    CHECK(std::any_of(issues.begin(), issues.end(), [](const FlushReceiver::EligibilityIssue& issue) {
        return issue.option_key == "support_receiver_protected_source";
    }));
    ExportedGCode output;
    output.run(fixture.print);
    CHECK(output.receiver_markers() == 0);
    CHECK(output.external_mm3() + .001 * budget.transitions >= budget.required);
    check_persisted_diagnostics(output, issues, FlushReceiver::PreviewStatus::NoPaths);
}

TEST_CASE("No support or model infill leaves the complete demand external", "[FlushReceiver][Integration]")
{
    ReceiverPrintFixture fixture(receiver_config(), false);
    REQUIRE(fixture.body_groups() == 0);
    const Budget budget = check_budget(fixture.print);
    CHECK(budget.credit == 0.);
    CHECK(budget.receivers == 0);
    const auto issues = FlushReceiver::diagnose(fixture.print, fixture.print.tool_ordering());
    REQUIRE_FALSE(issues.empty());
    CHECK(std::any_of(issues.begin(), issues.end(), [](const FlushReceiver::EligibilityIssue& issue) {
        return issue.option_key == "support_receiver_layer_missing";
    }));
    ExportedGCode output;
    output.run(fixture.print);
    check_persisted_diagnostics(output, issues, FlushReceiver::PreviewStatus::NoPaths);
    CHECK(output.receiver_markers() == 0);
    CHECK(output.external_mm3() + .001 * budget.transitions >= budget.required);
    CHECK(sum_volumes(output.result.print_statistics.support_receiver_volumes_per_extruder) == 0.);
    CHECK(sum_volumes(output.result.print_statistics.support_volumes_per_extruder) == 0.);
    CHECK(fixture.print.print_statistics().no_tower_external_flush_count == budget.transitions);
}

TEST_CASE("Runtime object exclusion never receives support purge credit", "[FlushReceiver][Integration]")
{
    auto config = receiver_config();
    config.set_deserialize_strict("exclude_object", "1");
    ReceiverPrintFixture fixture(config);
    REQUIRE(fixture.body_groups() > 0);
    const Budget budget = check_budget(fixture.print);
    CHECK(budget.credit == 0.);
    ExportedGCode output;
    output.run(fixture.print);
    CHECK(output.receiver_markers() == 0);
    CHECK(output.external_mm3() + .001 * budget.transitions >= budget.required);
    CHECK(sum_volumes(output.result.print_statistics.support_receiver_volumes_per_extruder) == 0.);
}

TEST_CASE("External custom purge is emitted without an internal budget override", "[FlushReceiver][Integration]")
{
    auto config = receiver_config();
    config.set_deserialize_strict("change_filament_gcode",
        "T[next_extruder]\nM83\n; FLUSH_START\nG1 E0 F200\n; FLUSH_END\nG90\nM82\nG92 E0\n");
    ReceiverPrintFixture fixture(config, false);
    const Budget budget = check_budget(fixture.print);
    REQUIRE(budget.external > 0.);
    ExportedGCode output;
    REQUIRE_FALSE(boost::filesystem::exists(output.path));
    REQUIRE_NOTHROW(output.run(fixture.print));
    CHECK(output.receiver_markers() == 0);
    CHECK(output.external_mm3() == 0.);
    CHECK(output.text.find("G1 E0 F200") != std::string::npos);
    CHECK(fixture.print.print_statistics().no_tower_external_flush_count == 0);
}

TEST_CASE("Real support and skeleton share one transition budget", "[FlushReceiver][Integration][18853]")
{
    auto config = receiver_config();
    config.set_deserialize_strict("flush_volumes_matrix", "0,35,35,0");
    config.set_deserialize_strict("sparse_infill_density", "20%");
    config.set_deserialize_strict("locked_skeleton_infill_pattern", "grid");
    config.set_deserialize_strict("skin_infill_depth", "0.8");
    ReceiverPrintFixture fixture(config);
    REQUIRE(fixture.body_groups() > 0);
    const Budget budget = check_budget(fixture.print);
    REQUIRE(budget.support > 0.);
    REQUIRE(budget.skeleton > 0.);
    ExportedGCode output;
    output.run(fixture.print);
    CHECK(output.receiver_markers() == budget.receivers);
    CHECK(output.external_mm3() + .001 * budget.transitions >= budget.external);
    CHECK(sum_volumes(output.result.print_statistics.support_receiver_volumes_per_extruder) > 0.);
    CHECK(sum_volumes(output.result.print_statistics.skeleton_receiver_volumes_per_extruder) > 0.);
    CHECK(sum_volumes(output.result.print_statistics.support_receiver_volumes_per_extruder) +
          sum_volumes(output.result.print_statistics.skeleton_receiver_volumes_per_extruder) ==
          Approx(budget.receiver_print).margin(0.25));

    // Reuse the sliced print to catch stale receiver plans when the user changes only exclusion.
    config.set_deserialize_strict("exclude_object", "1");
    fixture.print.apply(fixture.model, config);
    fixture.print.process();
    const Budget excluded = check_budget(fixture.print);
    CHECK(excluded.transitions == budget.transitions);
    CHECK(excluded.required == Approx(budget.required));
    CHECK(excluded.credit == 0.);
    CHECK(excluded.receivers == 0);
    CHECK(excluded.external == Approx(budget.required));
    ExportedGCode external;
    external.run(fixture.print);
    CHECK(external.receiver_markers() == 0);
    CHECK(external.external_mm3() + .001 * budget.transitions >= budget.required);
    CHECK(sum_volumes(external.result.print_statistics.support_receiver_volumes_per_extruder) == 0.);
    CHECK(sum_volumes(external.result.print_statistics.skeleton_receiver_volumes_per_extruder) == 0.);

    config.set_deserialize_strict("exclude_object", "0");
    fixture.print.apply(fixture.model, config);
    fixture.print.process();
    const Budget restored = check_budget(fixture.print);
    CHECK(restored.support > 0.);
    CHECK(restored.skeleton > 0.);
}


TEST_CASE("Independent support-only Z events have no receiver capacity", "[FlushReceiver][Integration][18850]")
{
    const bool automatic_support_material = GENERATE(false, true);
    auto config = receiver_config();
    config.set_deserialize_strict("independent_support_layer_height", "1");
    config.set_deserialize_strict("support_top_z_distance", "0.17");
    if (!automatic_support_material) {
        config.set_deserialize_strict("support_filament", "1");
        config.set_deserialize_strict("support_interface_filament", "1");
    }
    ReceiverPrintFixture fixture(config);
    REQUIRE(fixture.body_groups() > 0);
    REQUIRE(fixture.print.config().independent_support_layer_height.value);
    const Budget budget = check_budget(fixture.print);
    size_t support_only_events = 0, support_only_changes = 0;
    for (const LayerTools& layer : fixture.print.tool_ordering()) {
        if (layer.has_object || !layer.has_support)
            continue;
        ++support_only_events;
        for (const auto& transition : layer.wiping_extrusions().flush_receiver_plan().transitions) {
            ++support_only_changes;
            CHECK(transition.receivers.empty());
            CHECK(transition.internal_credit_mm3 == 0.);
            CHECK(transition.external_mm3 == Approx(transition.required_mm3).margin(1e-6));
        }
    }
    REQUIRE(support_only_events > 0);
    // Automatic material can keep the current tool; fixed material forces a change.
    if (!automatic_support_material)
        REQUIRE(support_only_changes > 0);
    ExportedGCode output;
    output.run(fixture.print);
    CHECK(output.external_mm3() + .001 * budget.transitions >= budget.external);
    CHECK(output.receiver_markers() == budget.receivers);
}


TEST_CASE("Unsupported scripts and custom events retain ordinary tool changes", "[FlushReceiver][Integration][Eligibility]")
{
    const bool legacy_multicolor = GENERATE(false, true);
    const int boundary = GENERATE(0, 1, 2, 3, 4, 5, 6, 7);
    INFO("eligibility boundary " << boundary << ", legacy multicolor " << legacy_multicolor);
    auto config = receiver_config();
    config.set_deserialize_strict("multicolor_method", legacy_multicolor ? "1" : "0");
    config.set_deserialize_strict("change_filament_gcode",
        std::string("{if multicolor_method}\n") + receiver_change_template + "{endif}\n");
    if (boundary == 0)
        config.set_deserialize_strict("before_layer_change_gcode", "G92 X0\n");
    else if (boundary == 1)
        config.set_deserialize_strict("layer_change_gcode", "G92 E1\n");
    else if (boundary == 2)
        config.set_deserialize_strict("use_firmware_retraction", "1");
    else if (boundary >= 4) {
        const char* commands[] = {"M221 S150\n", "M200 D1\n", "M92 E400\n", "M218 X1\n"};
        config.set_deserialize_strict("machine_start_gcode",
            std::string("G90\nM82\nG92 E0\n") + commands[boundary - 4]);
    }
    ReceiverPrintFixture fixture(config, true, false, boundary == 3);
    REQUIRE(fixture.body_groups() > 0);
    // The automatic timeline retains real demand even when execution-state
    // qualification fails. No source is claimed; ordinary complete tool changes
    // remain available rather than invoking receiver-only hook synchronization.
    for (const LayerTools& layer : fixture.print.tool_ordering())
        for (const auto& transition : layer.wiping_extrusions().flush_receiver_plan().transitions) {
            CHECK(transition.receivers.empty());
            CHECK(transition.internal_credit_mm3 == 0.);
            CHECK(transition.external_mm3 >= transition.required_mm3);
        }
    ExportedGCode output;
    output.run(fixture.print);
    CHECK(output.receiver_markers() == 0);
    CHECK(sum_volumes(output.result.print_statistics.support_receiver_volumes_per_extruder) == 0.);
    CHECK(sum_volumes(output.result.print_statistics.skeleton_receiver_volumes_per_extruder) == 0.);
    CHECK(output.text.find("; FLUSH_START") != std::string::npos);
    CHECK(fixture.print.print_statistics().no_tower_external_flush_count == check_budget(fixture.print).transitions);
    CHECK(output.external_mm3() > 0.);
    CHECK(sum_volumes(output.result.print_statistics.flush_per_filament) ==
          Approx(output.external_mm3()).margin(0.15));
}


TEST_CASE("Unsupported tool-change commands fail before publishing output", "[FlushReceiver][Integration][Template]")
{
    const char* unsupported = GENERATE("G91.1\n", "M92 E400\n", "M84 E\n");
    INFO("unsupported template command: " << unsupported);
    auto config = receiver_config();
    std::string script = receiver_change_template;
    const size_t after_tool_command = script.find('\n') + 1;
    script.insert(after_tool_command, unsupported);
    config.set_deserialize_strict("change_filament_gcode", script);
    ReceiverPrintFixture fixture(config);
    const Budget budget = check_budget(fixture.print);
    REQUIRE(budget.support > 0.);
    ExportedGCode output;
    REQUIRE_FALSE(boost::filesystem::exists(output.path));
    CHECK_THROWS_AS(fixture.print.export_gcode(output.path.string(), &output.result), SlicingError);
    CHECK_FALSE(boost::filesystem::exists(output.path));
}


TEST_CASE("Explicit support-body filament remains outside the first receiver adapter", "[FlushReceiver][Integration][Eligibility]")
{
    const char* fixed_filament = GENERATE("1", "2");
    INFO("fixed support body filament " << fixed_filament);
    auto config = receiver_config();
    config.set_deserialize_strict("support_filament", fixed_filament);
    ReceiverPrintFixture fixture(config);
    REQUIRE(fixture.body_groups() > 0);
    const Budget budget = check_budget(fixture.print);
    CHECK(budget.support == 0.);
    CHECK(budget.receivers == 0);
    ExportedGCode output;
    output.run(fixture.print);
    CHECK(output.receiver_markers() == 0);
    CHECK(output.external_mm3() + .001 * budget.transitions >= budget.required);
    CHECK(sum_volumes(output.result.print_statistics.support_receiver_volumes_per_extruder) == 0.);
    CHECK(sum_volumes(output.result.print_statistics.support_volumes_per_extruder) > 0.);
}


TEST_CASE("Receiver capacity uses incoming filament and effective support flow", "[FlushReceiver][Integration][Flow]")
{
    auto config = receiver_config();
    config.set_deserialize_strict("print_flow_ratio", "1.1");
    config.set_deserialize_strict("filament_flow_ratio", "0.9,1.05");
    ReceiverPrintFixture fixture(config);
    const Budget budget = check_budget(fixture.print);
    REQUIRE(budget.support > 0.);
    ExportedGCode output;
    output.run(fixture.print);
    CHECK(output.receiver_markers() == budget.receivers);
    CHECK(sum_volumes(output.result.print_statistics.support_receiver_volumes_per_extruder) ==
          Approx(budget.receiver_print).margin(0.15));
    CHECK(output.external_mm3() + .001 * budget.transitions >= budget.external);
}


TEST_CASE("Layer hooks admit only literal E zero resets", "[FlushReceiver][Integration][LayerHook]")
{
    const char* supported[] = {"", "  ; comment\n\t\n", "G92 E0\n", "g92 e-0.000 ; reset only\r\n",
        "; before\nG92 E+0.0\nG92 E.0\n; after\n"};
    for (const char* script : supported) {
        INFO("supported layer hook: " << script);
        bool resets_e = false;
        CHECK(support_flush_receiver_layer_hook_is_supported(script, &resets_e));
        CHECK(resets_e == (std::string(script).find_first_of("Gg") != std::string::npos));
    }
    const char* unsupported[] = {"G92 E1\n", "G92 E0 X0\n", "G92 X0\n", "M83\n", "START_PRINT\n",
        "G92 E{0}\n", "G92 E[zero]\n", "G92 E0e0\n", "G92 E0x0\n", "G92 Enan\n", "G92 Einf\n",
        "G92 E0 E0\n", "G92 E0 G1 X1\n", "G92 E0\nM221 S50\n", "G92 E.\n", "G92E0\n"};
    for (const char* script : unsupported) {
        INFO("unsupported layer hook: " << script);
        bool resets_e = true;
        CHECK_FALSE(support_flush_receiver_layer_hook_is_supported(script, &resets_e));
        CHECK_FALSE(resets_e);
    }
}

TEST_CASE("Literal layer E resets preserve extrusion and retraction recovery",
          "[FlushReceiver][Integration][LayerHook]")
{
    const bool relative_e = GENERATE(false, true);
    const int hook_placement = GENERATE(0, 1, 2);
    INFO("relative E " << relative_e << ", hook placement " << hook_placement);
    auto config = receiver_config();
    config.set_deserialize_strict("use_relative_e_distances", relative_e ? "1" : "0");
    config.set_deserialize_strict("retraction_length", "0.6,0.9");
    config.set_deserialize_strict("retract_length_toolchange", "1,1.5");
    config.set_deserialize_strict("retract_when_changing_layer", "1,1");
    ReceiverPrintFixture baseline_fixture(config);
    const Budget baseline_budget = check_budget(baseline_fixture.print);
    REQUIRE(baseline_budget.support > 0.);
    ExportedGCode baseline;
    for (const PrintObject* object : baseline_fixture.print.objects())
        for (SupportLayer* layer : object->support_layers())
            layer->tree_receiver_metadata.reset();
    baseline.run(baseline_fixture.print);

    if (hook_placement != 1)
        config.set_deserialize_strict("before_layer_change_gcode", ";BEFORE_LAYER_CHANGE\n;[layer_z]\nG92 E0\n");
    if (hook_placement != 0)
        config.set_deserialize_strict("layer_change_gcode", ";AFTER_LAYER_CHANGE\nG92 E0 ; reset E coordinate only\n");
    ReceiverPrintFixture reset_fixture(config);
    const Budget reset_budget = check_budget(reset_fixture.print);
    CHECK(reset_budget.credit == Approx(baseline_budget.credit).margin(1e-6));
    ExportedGCode reset;
    reset.run(reset_fixture.print);
    CHECK(reset.receiver_markers() == reset_budget.receivers);
    CHECK(reset.external_mm3() + .001 * reset_budget.transitions >= reset_budget.external);
    CHECK(reset.external_mm3() == Approx(baseline.external_mm3()).margin(0.01));
    // This compares firmware-interpreted extrusion across all paths, including
    // moves after a layer hook with pending recovery. Resetting the writer's
    // debt or failing to reset its absolute E would change these real volumes.
    const auto& before = baseline.result.print_statistics;
    const auto& after = reset.result.print_statistics;
    CHECK(sum_volumes(after.support_receiver_volumes_per_extruder) ==
          Approx(reset_budget.receiver_print).margin(0.15));
    CHECK(sum_volumes(after.support_volumes_per_extruder) ==
          Approx(sum_volumes(before.support_volumes_per_extruder)).margin(0.15));
    CHECK(sum_volumes(after.model_volumes_per_extruder) ==
          Approx(sum_volumes(before.model_volumes_per_extruder)).margin(0.15));
}

TEST_CASE("Unmodified i8 change template receives support after literal layer E resets",
          "[FlushReceiver][Integration][LayerHook][I8]")
{
    const bool multiple_segments = GENERATE(false, true);
    const char* startup_macro = GENERATE("START_PRINT", "VENDOR_BEGIN_JOB");
    INFO("i8 multiple flush segments " << multiple_segments << ", startup macro " << startup_macro);
    const auto path = boost::filesystem::path(TEST_DATA_DIR) / "flush_receiver" / "i8_change_filament.gcode";
    std::ifstream input(path.string(), std::ios::binary);
    REQUIRE(input.good());
    const std::string i8_template((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    REQUIRE_FALSE(i8_template.empty());
    const auto startup_path = boost::filesystem::path(TEST_DATA_DIR) / "flush_receiver" / "i8_start.gcode";
    std::ifstream startup_input(startup_path.string(), std::ios::binary);
    REQUIRE(startup_input.good());
    std::string startup_template((std::istreambuf_iterator<char>(startup_input)), std::istreambuf_iterator<char>());
    const size_t macro_name = startup_template.find("START_PRINT");
    REQUIRE(macro_name != std::string::npos);
    startup_template.replace(macro_name, std::string("START_PRINT").size(), startup_macro);
    auto config = receiver_config();
    config.set_deserialize_strict("gcode_flavor", "klipper");
    config.set_deserialize_strict("use_relative_e_distances", "1");
    // Preserve the complete supplied i8 startup, including its initial tool,
    // priming moves and final G91. The renamed macro must follow the same normal
    // firmware ABI without a printer/macro name whitelist. This verifies the
    // explicit state boundary after startup, without emulating a macro's body.
    config.set_deserialize_strict("machine_start_gcode", startup_template);
    config.set_deserialize_strict("before_layer_change_gcode", ";BEFORE_LAYER_CHANGE\n;[layer_z]\nG92 E0\n");
    config.set_deserialize_strict("layer_change_gcode", ";AFTER_LAYER_CHANGE\nG92 E0\n");
    config.set_deserialize_strict("change_filament_gcode", i8_template);
    config.set_deserialize_strict("retraction_length", "0.6,0.9");
    config.set_deserialize_strict("retract_length_toolchange", "1,1.5");
    config.set_deserialize_strict("retract_when_changing_layer", "1,1");
    config.set_deserialize_strict("flush_volumes_matrix", multiple_segments ? "0,360,360,0" : "0,20,20,0");
    ReceiverPrintFixture fixture(config);
    const Budget budget = check_budget(fixture.print);
    if (multiple_segments) CHECK(budget.support == 0.);
    else { REQUIRE(budget.support > 0.); REQUIRE(budget.receivers > 0); }
    ExportedGCode output;
    output.run(fixture.print);
    const size_t startup = output.text.find(std::string("\n") + startup_macro + " EXTRUDER_TEMP=210 BED_TEMP=");
    REQUIRE(startup != std::string::npos);
    const size_t boundary = output.text.find("\n; FLUSH_RECEIVER_STATE_BOUNDARY\n", startup);
    REQUIRE(boundary != std::string::npos);
    // The supplied change template retains CRLF while generated headers use
    // LF. Match the marker without prescribing its line-ending convention.
    const size_t first_flush = output.text.find("\n; FLUSH_START", boundary);
    REQUIRE(first_flush != std::string::npos);
    // The writer annotates M83/M82 in its preamble. Assert actual commands
    // independently of presentation comments and fixture line-ending style.
    const std::string generated_start = executable_gcode_lines(output.text.substr(startup, boundary - startup));
    const size_t relative_xyz = generated_start.find("\nG91\n");
    REQUIRE(relative_xyz != std::string::npos);
    const size_t absolute_xyz = generated_start.rfind("\nG90\n");
    const size_t millimetres = generated_start.rfind("\nG21\n");
    const size_t relative_extrusion = generated_start.rfind("\nM83\n");
    REQUIRE(absolute_xyz != std::string::npos);
    REQUIRE(millimetres != std::string::npos);
    REQUIRE(relative_extrusion != std::string::npos);
    CHECK(absolute_xyz > relative_xyz);
    CHECK(millimetres > relative_xyz);
    CHECK(relative_extrusion > relative_xyz);
    CHECK(generated_start.find("\nG1 X-4\nG92 E0\n") != std::string::npos);
    const std::string state_boundary = output.text.substr(boundary, first_flush - boundary);
    CHECK(state_boundary.find("\nG17\n") != std::string::npos);
    CHECK(state_boundary.find("\nM221 S100\n") != std::string::npos);
    CHECK(state_boundary.find("\nG92 E0\n") != std::string::npos);
    CHECK(output.text.find("\nM200 D0\n") == std::string::npos);
    CHECK(output.receiver_markers() == budget.receivers);
    CHECK(output.external_mm3() + .001 * budget.transitions >= budget.external);
    CHECK(sum_volumes(output.result.print_statistics.support_receiver_volumes_per_extruder) ==
          Approx(budget.receiver_print).margin(0.15));
    bool saw_second_segment = false;
    std::istringstream lines(output.text);
    std::string line;
    const std::string second_segment = ";flush_length_2=";
    while (std::getline(lines, line))
        if (line.compare(0, second_segment.size(), second_segment) == 0)
            saw_second_segment = saw_second_segment || std::stod(line.substr(second_segment.size())) > 1.;
    CHECK(saw_second_segment == multiple_segments);

    // Changing only source authorization preserves the same geometry and i8
    // recovery commands. All internal credit must return to external cleaning,
    // without printing support twice or counting tail recovery as cleaning.
    fixture.forget_support_sources();
    ExportedGCode fallback;
    fallback.run(fixture.print);
    INFO("i8 ledger required_mm3=" << budget.required << " external_mm3=" << budget.external
         << " credit_mm3=" << budget.credit << " receivers=" << budget.receivers
         << " actual_external_mm3=" << output.external_mm3() << " fallback_external_mm3=" << fallback.external_mm3()
         << " support_mm3=" << sum_volumes(output.result.print_statistics.support_volumes_per_extruder)
         << " model_mm3=" << sum_volumes(output.result.print_statistics.model_volumes_per_extruder));
    CHECK(fallback.receiver_markers() == 0);
    CHECK(fallback.external_mm3() + .001 * budget.transitions >= budget.required);
    // Skipping the complete template also skips its normal segment minimums,
    // so actual outside savings can exceed the matrix-sized internal credit.
    CHECK(fallback.external_mm3() - output.external_mm3() + .001 * budget.transitions >= budget.credit);
    CHECK(sum_volumes(fallback.result.print_statistics.support_volumes_per_extruder) ==
          Approx(sum_volumes(output.result.print_statistics.support_volumes_per_extruder)).margin(0.15));
    CHECK(sum_volumes(fallback.result.print_statistics.model_volumes_per_extruder) ==
          Approx(sum_volumes(output.result.print_statistics.model_volumes_per_extruder)).margin(0.15));
}


TEST_CASE("Receiver diagnostics preserve every independent blocker on export and reload",
          "[FlushReceiver][Integration][Diagnostics]")
{
    auto config = receiver_config();
    config.set_deserialize_strict("exclude_object", "1");
    config.set_deserialize_strict("before_layer_change_gcode", "G92 X0\n");
    config.set_deserialize_strict("machine_start_gcode", "G90\nM82\nG92 E0\nM221 S150\n");
    ReceiverPrintFixture fixture(config, true, false);
    FlushReceiver::EligibilityIssues global_issues, allocation_issues;
    CHECK_FALSE(FlushReceiver::global_eligibility(fixture.print, &global_issues));
    CHECK_FALSE(FlushReceiver::allocation_eligibility(fixture.print, &allocation_issues));
    std::set<std::string> global_keys, allocation_keys;
    for (const auto& issue : global_issues)
        global_keys.insert(issue.option_key);
    for (const auto& issue : allocation_issues)
        allocation_keys.insert(issue.option_key);
    CHECK(global_keys.count("before_layer_change_gcode") == 1);
    CHECK(global_keys.count("machine_start_gcode") == 1);
    CHECK(allocation_keys.count("before_layer_change_gcode") == 1);
    CHECK(allocation_keys.count("machine_start_gcode") == 1);
    CHECK(allocation_keys.count("exclude_object") == 1);
    const auto issues = FlushReceiver::diagnose(fixture.print, fixture.print.tool_ordering());
    REQUIRE(issues.size() == 3);
    std::set<std::string> diagnostic_keys;
    for (const auto& issue : issues)
        diagnostic_keys.insert(issue.option_key);
    CHECK(diagnostic_keys == allocation_keys);
    ExportedGCode output;
    output.run(fixture.print);
    CHECK(output.receiver_markers() == 0);
    CHECK(sum_volumes(output.result.print_statistics.support_receiver_volumes_per_extruder) == 0.);
    CHECK(sum_volumes(output.result.print_statistics.skeleton_receiver_volumes_per_extruder) == 0.);
    check_persisted_diagnostics(output, issues, FlushReceiver::PreviewStatus::ObjectExclusion);
}


TEST_CASE("Initial tool-change modes are restored before receiver and model features",
          "[FlushReceiver][Integration][InitialState]")
{
    const bool relative_e = GENERATE(false, true);
    auto config = receiver_config();
    config.set_deserialize_strict("use_relative_e_distances", relative_e ? "1" : "0");
    config.set_deserialize_strict("retraction_length", "0.6,0.9");
    config.set_deserialize_strict("retract_length_toolchange", "1,1.5");
    const std::string later_changes = std::string("{else}\n") + receiver_change_template + "{endif}\n";
    config.set_deserialize_strict("change_filament_gcode",
        std::string("{if previous_extruder < 0}\n; INITIAL_CHANGE_MODES\n") + later_changes);
    ReceiverPrintFixture baseline_fixture(config);
    ExportedGCode baseline;
    for (const PrintObject* object : baseline_fixture.print.objects())
        for (SupportLayer* layer : object->support_layers())
            layer->tree_receiver_metadata.reset();
    baseline.run(baseline_fixture.print);
    // Only the initial branch leaves XYZ relative. The raw template still has
    // valid later T/FLUSH commands and must qualify for ordinary receiver plans.
    config.set_deserialize_strict("change_filament_gcode",
        std::string("{if previous_extruder < 0}\n; INITIAL_CHANGE_MODES\nG91\n") + later_changes);
    ReceiverPrintFixture fixture(config);
    REQUIRE(FlushReceiver::allocation_eligibility(fixture.print));
    const Budget budget = check_budget(fixture.print);
    REQUIRE(budget.support > 0.);
    ExportedGCode output;
    output.run(fixture.print);
    const size_t initial = output.text.find("; INITIAL_CHANGE_MODES\n");
    REQUIRE(initial != std::string::npos);
    const size_t first_layer = output.text.find(";LAYER_CHANGE", initial);
    REQUIRE(first_layer != std::string::npos);
    const std::string commands = executable_gcode_lines(output.text.substr(initial, first_layer - initial));
    const size_t relative_xyz = commands.find("\nG91\n");
    REQUIRE(relative_xyz != std::string::npos);
    for (const std::string& restore : {std::string("\nG90\n"), std::string("\nG21\n"),
            std::string(relative_e ? "\nM83\n" : "\nM82\n")}) {
        const size_t restored = commands.rfind(restore);
        REQUIRE(restored != std::string::npos);
        CHECK(restored > relative_xyz);
    }
    CHECK(output.receiver_markers() == budget.receivers);
    CHECK(output.external_mm3() + .001 * budget.transitions >= budget.external);
    CHECK(sum_volumes(output.result.print_statistics.support_volumes_per_extruder) ==
          Approx(sum_volumes(baseline.result.print_statistics.support_volumes_per_extruder)).margin(0.15));
    CHECK(sum_volumes(output.result.print_statistics.model_volumes_per_extruder) ==
          Approx(sum_volumes(baseline.result.print_statistics.model_volumes_per_extruder)).margin(0.15));
}

TEST_CASE("Unsupported initial tool-change commands abort before publishing output",
          "[FlushReceiver][Integration][InitialState]")
{
    const char* unsupported = GENERATE("M221 S50\n", "M92 E400\n", "VENDOR_LOAD_FILAMENT\n", "G92 X0\n");
    INFO("unsupported initial command " << unsupported);
    auto config = receiver_config();
    // The initial writer intentionally has unknown XYZ. A literal G92 X0 is
    // still a physical offset change even if that placeholder happens to be 0.
    config.set_deserialize_strict("machine_start_gcode", "G90\nM82\nG92 E0\nG1 X100 F600\n");
    config.set_deserialize_strict("change_filament_gcode",
        std::string("{if previous_extruder < 0}\n") + unsupported + "{else}\n" +
        receiver_change_template + "{endif}\n");
    ReceiverPrintFixture fixture(config);
    REQUIRE(FlushReceiver::allocation_eligibility(fixture.print));
    const Budget budget = check_budget(fixture.print);
    REQUIRE(budget.support > 0.);
    ExportedGCode output;
    REQUIRE_FALSE(boost::filesystem::exists(output.path));
    CHECK_THROWS_AS(fixture.print.export_gcode(output.path.string(), &output.result), SlicingError);
    CHECK_FALSE(boost::filesystem::exists(output.path));
}

TEST_CASE("Initial filament scripts preserve active-tool retraction debt across E resets",
          "[FlushReceiver][Integration][InitialState]")
{
    const bool relative_e = GENERATE(false, true);
    const bool startup_selects_tool = GENERATE(false, true);
    INFO("initial relative E " << relative_e << ", startup selects tool " << startup_selects_tool);
    auto config = receiver_config();
    config.set_deserialize_strict("use_relative_e_distances", relative_e ? "1" : "0");
    config.set_deserialize_strict("retraction_length", "0.6,0.9");
    config.set_deserialize_strict("retract_length_toolchange", "1,1.5");
    if (startup_selects_tool)
        config.set_deserialize_strict("machine_start_gcode", "G90\nM82\nG92 E0\nT[initial_no_support_extruder]\n");
    const std::string baseline_start = "{if layer_num < 0}\n; INITIAL_FILAMENT_STATE\n{endif}\n";
    config.set_key_value("filament_start_gcode", new ConfigOptionStrings{baseline_start, baseline_start});
    ReceiverPrintFixture baseline_fixture(config);
    ExportedGCode baseline;
    for (const PrintObject* object : baseline_fixture.print.objects())
        for (SupportLayer* layer : object->support_layers())
            layer->tree_receiver_metadata.reset();
    baseline.run(baseline_fixture.print);
    // With startup T already active, set_extruder can emit no new T at all.
    // The initial strict parser must nevertheless track the following E debt.
    // G92 changes only its coordinate, and G91 must not leak to normal paths.
    const std::string active_start =
        "{if layer_num < 0}\n; INITIAL_FILAMENT_STATE\nM83\nG1 E-1 F1800\nG92 E0\nG91\n{endif}\n";
    config.set_key_value("filament_start_gcode", new ConfigOptionStrings{active_start, active_start});
    ReceiverPrintFixture fixture(config);
    const Budget budget = check_budget(fixture.print);
    REQUIRE(budget.support > 0.);
    ExportedGCode output;
    output.run(fixture.print);
    const size_t initial = output.text.find("; INITIAL_FILAMENT_STATE\n");
    REQUIRE(initial != std::string::npos);
    const size_t first_layer = output.text.find(";LAYER_CHANGE", initial);
    REQUIRE(first_layer != std::string::npos);
    const std::string commands = executable_gcode_lines(output.text.substr(initial, first_layer - initial));
    REQUIRE(commands.find("\nG1 E-1 F1800\nG92 E0\nG91\n") != std::string::npos);
    const size_t relative_xyz = commands.find("\nG91\n");
    const size_t absolute_xyz = commands.rfind("\nG90\n");
    REQUIRE(absolute_xyz != std::string::npos);
    CHECK(absolute_xyz > relative_xyz);
    CHECK(output.receiver_markers() == budget.receivers);
    CHECK(output.external_mm3() + .001 * budget.transitions >= budget.external);
    CHECK(sum_volumes(output.result.print_statistics.support_receiver_volumes_per_extruder) ==
          Approx(budget.receiver_print).margin(0.15));
    CHECK(sum_volumes(output.result.print_statistics.support_volumes_per_extruder) ==
          Approx(sum_volumes(baseline.result.print_statistics.support_volumes_per_extruder)).margin(0.15));
    CHECK(sum_volumes(output.result.print_statistics.model_volumes_per_extruder) ==
          Approx(sum_volumes(baseline.result.print_statistics.model_volumes_per_extruder)).margin(0.15));
}


TEST_CASE("Tool-change extrusion modes follow Marlin and Klipper addressing rules",
          "[FlushReceiver][Integration][Template][ExtrusionMode]")
{
    const char* flavor = GENERATE("marlin2", "klipper");
    const bool relative_config = GENERATE(false, true);
    const bool marlin = std::string(flavor) == "marlin2";
    const bool enough_purge = marlin != relative_config;
    INFO("firmware " << flavor << ", configured relative E " << relative_config);
    auto config = receiver_config();
    config.set_deserialize_strict("gcode_flavor", flavor);
    config.set_deserialize_strict("use_relative_e_distances", relative_config ? "1" : "0");
    // The initial branch uses the normal total-length protocol (zero demand).
    // Later changes issue the same half-length E coordinate twice: only the
    // effective RELATIVE mode expels two halves. Configuration alone cannot
    // tell whether a G90/G91 after M82/M83 changed that physical interpretation.
    const std::string script = std::string("T[next_extruder]\n{if previous_extruder < 0}\nM83\n") +
        "; FLUSH_START\nG1 E[flush_length] F200\n; FLUSH_END\n{else}\n" +
        (relative_config ? "M83\nG90\n" : "M82\nG91\n") +
        "G92 E0\n; FLUSH_START\nG1 E{flush_length / 2} F200\n" +
        "G1 E{flush_length / 2} F200\n; FLUSH_END\n{endif}\n";
    config.set_deserialize_strict("change_filament_gcode", script);
    ReceiverPrintFixture fixture(config);
    REQUIRE(FlushReceiver::allocation_eligibility(fixture.print));
    const Budget budget = check_budget(fixture.print);
    REQUIRE(budget.support > 0.);
    ExportedGCode output;
    output.run(fixture.print);
    CHECK(output.receiver_markers() == budget.receivers);
    // The original template's effective extrusion mode determines outside output.
    // Internal routes still prove full Q independently of that outside policy.
    const double expected_external = budget.external * (enough_purge ? 1. : .5);
    CHECK(output.external_mm3() == Approx(expected_external).margin(.001 * budget.transitions));
}


namespace {
const char* probe_source_name(SupportFlushPathSource source)
{
    switch (source) {
    case SupportFlushPathSource::Unknown: return "Unknown";
    case SupportFlushPathSource::BodyInfill: return "BodyInfill";
    case SupportFlushPathSource::BodyShell: return "BodyShell";
    case SupportFlushPathSource::TopContact: return "TopContact";
    case SupportFlushPathSource::BottomContact: return "BottomContact";
    case SupportFlushPathSource::Interface: return "Interface";
    case SupportFlushPathSource::InterfaceAsBase: return "InterfaceAsBase";
    case SupportFlushPathSource::BaseInterface: return "BaseInterface";
    case SupportFlushPathSource::Raft: return "Raft";
    case SupportFlushPathSource::FirstLayerFlange: return "FirstLayerFlange";
    case SupportFlushPathSource::TreeBranch: return "TreeBranch";
    case SupportFlushPathSource::OrganicContour: return "OrganicContour";
    case SupportFlushPathSource::Transition: return "Transition";
    case SupportFlushPathSource::Ironing: return "Ironing";
    case SupportFlushPathSource::Mixed: return "Mixed";
    case SupportFlushPathSource::TreeBodyInfill: return "TreeBodyInfill";
    case SupportFlushPathSource::TreeBranchShell: return "TreeBranchShell";
    case SupportFlushPathSource::TreeRepair: return "TreeRepair";
    }
    return "Invalid";
}

// This only observes generated paths. It neither changes provenance nor makes
// an alternative eligibility decision for the production allocator.
void probe_leaf_paths(const ExtrusionEntity& entity, const std::function<void(const ExtrusionPath&)>& visit)
{
    if (const auto* path = dynamic_cast<const ExtrusionPath*>(&entity))
        visit(*path);
    else if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&entity)) {
        for (const ExtrusionEntity* child : collection->entities)
            if (child != nullptr)
                probe_leaf_paths(*child, visit);
    } else if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(&entity)) {
        for (const ExtrusionPath& path : multi->paths)
            visit(path);
    } else if (const auto* loop = dynamic_cast<const ExtrusionLoop*>(&entity)) {
        for (const ExtrusionPath& path : loop->paths)
            visit(path);
    }
}
}

namespace {
const char* probe_foundation_name(FlushReceiver::FoundationResult result)
{
    switch (result) {
    case FlushReceiver::FoundationResult::Supported: return "Supported";
    case FlushReceiver::FoundationResult::MissingLayer: return "MissingLayer";
    case FlushReceiver::FoundationResult::VerticalGap: return "VerticalGap";
    case FlushReceiver::FoundationResult::OutsideRegion: return "OutsideRegion";
    case FlushReceiver::FoundationResult::UnsupportedGeometry: return "UnsupportedGeometry";
    }
    return "Invalid";
}

std::string probe_bbox(const BoundingBox& bbox)
{
    std::ostringstream text;
    text << std::setprecision(12) << '[' << bbox.min.x() * SCALING_FACTOR << ',' << bbox.min.y() * SCALING_FACTOR
         << ";" << bbox.max.x() * SCALING_FACTOR << ',' << bbox.max.y() * SCALING_FACTOR << ']';
    return text.str();
}
}

// Opt-in local investigation of a supplied configuration and matching mesh:
// FLUSH_RECEIVER_PROBE_GCODE=<exported G-code with embedded configuration>
// FLUSH_RECEIVER_PROBE_STL=<matching STL>; run the [flush-receiver-probe] tag.
// FLUSH_RECEIVER_PROBE_3MF=<one-plate project> instead loads the exact project.
// Supplying GCODE with 3MF uses its historical global footer; local model facts
// remain those of the 3MF. Without GCODE, project and plate settings are used.
// Optional FLUSH_RECEIVER_PROBE_OUTPUT=<destination G-code> also runs export.
// Rebuilding two explicitly positioned objects is not a reconstruction of the
// original project's placements, modifiers, painting or object overrides.
namespace { std::string ordinary_support_geometry(const Print& print); }

TEST_CASE("Inspect supplied support receiver configuration and geometry",
          "[.][FlushReceiver][Integration][flush-receiver-probe]")
{
    const char* gcode_path = std::getenv("FLUSH_RECEIVER_PROBE_GCODE");
    const char* stl_path = std::getenv("FLUSH_RECEIVER_PROBE_STL");
    const char* project_path = std::getenv("FLUSH_RECEIVER_PROBE_3MF");
    const bool from_project = project_path != nullptr && *project_path != '\0';
    if (!from_project && (gcode_path == nullptr || *gcode_path == '\0' || stl_path == nullptr || *stl_path == '\0')) {
        SUCCEED("Set FLUSH_RECEIVER_PROBE_3MF or both FLUSH_RECEIVER_PROBE_GCODE and FLUSH_RECEIVER_PROBE_STL.");
        return;
    }
    struct ProbeLogScope {
        unsigned previous = get_logging_level();
        ~ProbeLogScope() { set_logging_level(previous); }
    } log_scope;
    if (std::getenv("SLIC3R_TREE_PROGRAM_TRACE")) set_logging_level(3);
    const auto resources = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources";
    REQUIRE(boost::filesystem::is_directory(resources));
    set_resources_dir(resources.string());
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    Model model;
    std::size_t configuration_substitutions = 0, mesh_triangles = 0;
    std::ostringstream reconstruction;
    if (from_project) {
        REQUIRE(boost::filesystem::is_regular_file(project_path));
        // Keep exact component/volume and instance matrices, object overrides,
        // painting and plate membership. Flattening an STL and re-centering it
        // loses producer inputs even when the visible shape looks identical.
        struct LoadedProjectData {
            PlateDataPtrs plates;
            std::vector<Preset*> presets;
            ~LoadedProjectData() {
                release_PlateData_list(plates);
                for (Preset* preset : presets) delete preset;
            }
        } project_data;
        ConfigSubstitutionContext substitutions(ForwardCompatibilitySubstitutionRule::EnableSilent);
        bool native_project = false;
        Semver version;
        REQUIRE(load_bbs_3mf(project_path, &config, &substitutions, &model, &project_data.plates,
            &project_data.presets, &native_project, &version, nullptr,
            LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::Silence));
        REQUIRE_FALSE(model.objects.empty());
        // Match Plater's actual project-import pipeline, including its second
        // load_model_objects bed check. XML matrix rounding can leave a tiny
        // positive Z after archive loading; bypassing this native step changes
        // slicing/branch decisions near numerical boundaries. The true flag
        // preserves deliberately sunk parts, as the GUI does for project files.
        for (ModelObject* object : model.objects) {
            REQUIRE(object != nullptr);
            const double imported_min_z = object->min_z();
            object->ensure_on_bed(true);
            object->ensure_on_bed(true);
            std::cout << std::setprecision(17) << "project_import min_z_before=" << imported_min_z
                      << " min_z_after_gui_normalization=" << object->min_z() << '\n';
        }
        // This investigation intentionally requires one plate. Selecting and
        // filtering a multi-plate job must use the normal plate pipeline rather
        // than silently mixing all source instances into one diagnostic event.
        REQUIRE(project_data.plates.size() == 1);
        config.apply(project_data.plates.front()->config, true);
        configuration_substitutions = substitutions.substitutions.size();
        reconstruction << "native_3mf_gui_import_and_config";
        // Optional historical footer preserves the original exported GLOBAL
        // configuration while the 3MF supplies exact geometry and local facts.
        // Native project settings are used when this optional input is absent.
        if (gcode_path != nullptr && *gcode_path != '\0') {
            REQUIRE(boost::filesystem::is_regular_file(gcode_path));
            DynamicPrintConfig historical = DynamicPrintConfig::full_print_config();
            configuration_substitutions += historical.load_from_gcode_file(gcode_path,
                ForwardCompatibilitySubstitutionRule::EnableSilent).size();
            config = std::move(historical);
            reconstruction << "_with_historical_global_footer";
        }
        for (const ModelObject* object : model.objects) {
            REQUIRE(object != nullptr);
            REQUIRE_FALSE(object->instances.empty());
            mesh_triangles += object->raw_mesh().facets_count();
        }
    } else {
        REQUIRE(boost::filesystem::is_regular_file(gcode_path));
        REQUIRE(boost::filesystem::is_regular_file(stl_path));
        configuration_substitutions = config.load_from_gcode_file(gcode_path,
            ForwardCompatibilitySubstitutionRule::EnableSilent).size();
        Model imported;
        REQUIRE(load_stl(stl_path, &imported));
        REQUIRE_FALSE(imported.objects.empty());
        const TriangleMesh mesh = imported.objects.front()->raw_mesh();
        REQUIRE_FALSE(mesh.empty());
        mesh_triangles = mesh.facets_count();
        double probe_offsets[4] = {110., 100., 110., 150.};
        if (const char* offsets = std::getenv("FLUSH_RECEIVER_PROBE_OFFSETS")) {
            std::string values(offsets);
            std::replace(values.begin(), values.end(), ',', ' ');
            std::istringstream input(values);
            for (double& value : probe_offsets) {
                REQUIRE(bool(input >> value));
                REQUIRE(std::isfinite(value));
            }
            std::string extra;
            REQUIRE_FALSE(bool(input >> extra));
        }
        double probe_z_offsets[2] = {0., 0.};
        if (const char* offsets = std::getenv("FLUSH_RECEIVER_PROBE_Z_OFFSETS")) {
            std::string values(offsets);
            std::replace(values.begin(), values.end(), ',', ' ');
            std::istringstream input(values);
            for (double& value : probe_z_offsets) {
                REQUIRE(bool(input >> value));
                REQUIRE(std::isfinite(value));
            }
            std::string extra;
            REQUIRE_FALSE(bool(input >> extra));
        }
        for (size_t index = 0; index < 2; ++index) {
            ModelObject* object = model.add_object();
            object->name = "flush-receiver-probe-" + std::to_string(index + 1);
            object->add_volume(mesh)->config.set_key_value("extruder", new ConfigOptionInt(int(index + 1)));
            object->add_instance()->set_offset(Vec3d(probe_offsets[index * 2], probe_offsets[index * 2 + 1], 0.));
            object->ensure_on_bed();
            Vec3d shifted = object->instances.front()->get_offset();
            shifted.z() += probe_z_offsets[index];
            object->instances.front()->set_offset(shifted);
        }
        reconstruction << "two_objects_extruders_1_2_offsets=" << probe_offsets[0] << ',' << probe_offsets[1]
                       << ';' << probe_offsets[2] << ',' << probe_offsets[3]
                       << " z_offsets=" << probe_z_offsets[0] << ',' << probe_z_offsets[1];
    }
    Print print;
    const char* benchmark_value = std::getenv("FLUSH_RECEIVER_PROBE_BENCHMARK");
    const bool benchmark = benchmark_value && std::string(benchmark_value) == "1";
    using BenchmarkClock = std::chrono::steady_clock;
    const auto benchmark_ms = [](BenchmarkClock::time_point begin, BenchmarkClock::time_point end) {
        return std::chrono::duration<double, std::milli>(end - begin).count();
    };
    BenchmarkClock::time_point density_begin, density_end;
    bool density_started = false, density_finished = false;
    std::size_t density_updates = 0;
    if (benchmark) print.set_status_callback([&](const PrintBase::SlicingStatus& status) {
        const auto now = BenchmarkClock::now();
        if (status.percent == 75) {
            ++density_updates;
            if (!density_started) { density_begin = now; density_started = true; }
        } else if (density_started && !density_finished) {
            density_end = now; density_finished = true;
        }
    });
    else print.set_status_silent();
    const auto apply_begin = BenchmarkClock::now();
    print.apply(model, config);
    const auto apply_end = BenchmarkClock::now();
    const auto process_begin = BenchmarkClock::now();
    print.process();
    const auto process_end = BenchmarkClock::now();
    if (std::getenv("FLUSH_RECEIVER_PROBE_DELETE_SUPPORT_OWNER")) {
        const auto follower = std::find_if(print.objects().begin(), print.objects().end(),
            [](const PrintObject* object) { return object->get_shared_support_object() != nullptr; });
        REQUIRE_FALSE(print.objects().empty());
        const auto* owner = follower == print.objects().end() ? print.objects().front() : (*follower)->get_shared_support_object();
        const ObjectID owner_id = owner->model_object()->id();
        REQUIRE_FALSE(owner->support_layers().empty());
        std::cout << "DELETE_SUPPORT_OWNER shared=" << (follower != print.objects().end())
                  << " before_objects=" << print.objects().size() << '\n' << std::flush;
        const char* output_path = std::getenv("FLUSH_RECEIVER_PROBE_OUTPUT");
        REQUIRE(output_path != nullptr);
        GCodeProcessorResult before_deletion;
        print.export_gcode(std::string(output_path) + ".before-delete.gcode", &before_deletion);
        print.wait_for_gcode_write();
        REQUIRE(model.delete_object(owner_id));
        print.apply(model, config);
        for (const auto* object : print.objects()) {
            const auto* owner = object->get_shared_support_object();
            REQUIRE((owner == nullptr || std::find(print.objects().begin(), print.objects().end(), owner) != print.objects().end()));
        }
        print.process();
        std::cout << "DELETE_SUPPORT_OWNER_OK remaining_objects=" << print.objects().size() << '\n' << std::flush;
    }
    if (benchmark) {
        if (density_started && !density_finished) density_end = process_end;
        std::size_t model_layers = 0, support_layers = 0, instances = 0, recipes = 0, qualified_programs = 0;
        std::size_t native_roots = 0;
        std::size_t events = 0, full_events = 0, outside_events = 0, reservations = 0;
        double native_volume = 0., required = 0., credit = 0., external = 0.;
        double support_credit = 0., model_credit = 0., capacity = 0.;
        std::uint64_t native_hash = 1469598103934665603ULL;
        const auto hash_item = [&](const auto& value) {
            const auto* data = reinterpret_cast<const unsigned char*>(&value);
            for (std::size_t i = 0; i < sizeof(value); ++i) { native_hash ^= data[i]; native_hash *= 1099511628211ULL; }
        };
        std::set<int> resolved_styles;
        for (std::size_t object_index = 0; object_index < print.objects().size(); ++object_index) {
            const auto* object = print.objects()[object_index];
            resolved_styles.insert(int(SupportParameters(*object).support_style));
            model_layers += object->layers().size();
            support_layers += object->support_layers().size();
            instances += object->instances().size();
            hash_item(object_index);
            for (const auto* layer : object->support_layers()) {
                hash_item(layer->print_z); hash_item(layer->height);
                if (layer->tree_receiver_metadata) {
                    const auto& metadata = *layer->tree_receiver_metadata;
                    for (const auto& region : metadata.regions) recipes += region.program_generation_complete;
                    for (const auto& program : metadata.programs)
                        qualified_programs += program.foundation_proven && program.obligations == TreeReceiverRejection::None &&
                            program.geometry_fingerprint != 0;
                }
                for (const auto* root : layer->support_fills.entities) {
                    ++native_roots; native_volume += root->total_volume();
                    const auto fingerprint = FlushReceiver::tree_support_entity_fingerprint(*root);
                    hash_item(fingerprint);
                }
            }
        }
        for (const auto& tools : print.tool_ordering())
            for (const auto& event : tools.wiping_extrusions().flush_receiver_plan().transitions) {
                ++events;
                full_events += event.required_mm3 > 0. && event.external_mm3 <= 1e-9;
                outside_events += event.external_mm3 > 1e-9;
                required += event.required_mm3; credit += event.internal_credit_mm3; external += event.external_mm3;
                support_credit += event.support_credit_mm3(); model_credit += event.skeleton_credit_mm3();
                reservations += event.receivers.size();
                for (const auto& receiver : event.receivers)
                    for (const auto& member : receiver.support_members) {
                        capacity += member.available_credit_mm3;
                    }
            }
        bool exported = false;
        double export_ms = 0., estimated_seconds = 0., exported_support = 0., exported_model = 0.;
        const char* output_path = std::getenv("FLUSH_RECEIVER_PROBE_OUTPUT");
        if (output_path && *output_path) {
            GCodeProcessorResult result;
            const auto export_begin = BenchmarkClock::now();
            print.export_gcode(output_path, &result);
            print.wait_for_gcode_write();
            export_ms = benchmark_ms(export_begin, BenchmarkClock::now());
            estimated_seconds = result.print_statistics.modes[static_cast<std::size_t>(PrintEstimatedStatistics::ETimeMode::Normal)].time;
            exported_support = sum_volumes(result.print_statistics.support_volumes_per_extruder);
            exported_model = sum_volumes(result.print_statistics.model_volumes_per_extruder);
            exported = true;
        }
        std::ostringstream metrics;
        metrics << std::setprecision(17) << "{\"input\":" << std::quoted(from_project ? project_path : stl_path)
            << ",\"apply_ms\":" << benchmark_ms(apply_begin, apply_end)
            << ",\"process_ms\":" << benchmark_ms(process_begin, process_end)
            << ",\"density_progress_window_ms\":";
        if (density_started) metrics << benchmark_ms(density_begin, density_end); else metrics << "null";
        metrics << ",\"density_status_75_updates\":" << density_updates << ",\"export_ms\":";
        if (exported) metrics << export_ms; else metrics << "null";
        metrics << ",\"estimated_seconds\":";
        if (exported) metrics << estimated_seconds; else metrics << "null";
        metrics << ",\"resolved_styles\":[";
        bool first_style = true;
        for (const auto style : resolved_styles) { if (!first_style) metrics << ','; metrics << style; first_style = false; }
        metrics << "],\"objects\":" << print.objects().size() << ",\"instances\":" << instances
            << ",\"model_layers\":" << model_layers << ",\"support_layers\":" << support_layers
            << ",\"complete_native_region_count\":" << recipes << ",\"cached_qualified_program_count\":" << qualified_programs
            << ",\"native_root_count\":" << native_roots << ",\"native_volume_mm3\":" << native_volume
            << ",\"native_geometry_fnv64\":" << native_hash
            << ",\"events\":" << events << ",\"fully_internal_events\":" << full_events
            << ",\"outside_events\":" << outside_events << ",\"reservations\":" << reservations
            << ",\"required_mm3\":" << required << ",\"internal_credit_mm3\":" << credit
            << ",\"support_credit_mm3\":" << support_credit << ",\"model_credit_mm3\":" << model_credit
            << ",\"external_mm3\":" << external << ",\"reserved_available_capacity_mm3\":" << capacity
            << ",\"exported_support_mm3\":" << exported_support << ",\"exported_model_mm3\":" << exported_model << '}';
        std::cout << "BENCHMARK_JSON " << metrics.str() << '\n' << std::flush;
        return;
    }
    std::ostringstream report;
    report << std::setprecision(12)
           << "\nFLUSH_RECEIVER_PROBE configuration_substitutions=" << configuration_substitutions
           << " mesh_triangles=" << mesh_triangles
           << " reconstruction=" << reconstruction.str() << '\n'
           << "eligibility global=" << FlushReceiver::global_eligibility(print)
           << " allocation=" << FlushReceiver::allocation_eligibility(print) << '\n';
    for (const auto& issue : FlushReceiver::diagnose(print, print.tool_ordering()))
        report << "diagnostic option=" << issue.option_key << " message=" << issue.message << '\n';

    size_t support_layers = 0, body_groups = 0, same_z_body = 0, canonical_same_z_body = 0;
    size_t foundation_z_pass = 0, foundation_z_reject = 0;
    size_t footprint_pass = 0, footprint_reject = 0, footprint_unavailable = 0;
    size_t old_foundation_pass = 0, old_foundation_same_z_pass = 0, leaf_z_pass = 0, leaf_z_reject = 0;
    size_t outside_leaf_samples = 0;
    std::map<FlushReceiver::FoundationResult, size_t> new_foundations, same_z_foundations;
    size_t leaf_paths = 0, invalid_heights = 0, failure_samples = 0;
    std::map<SupportFlushPathSource, size_t> sources;
    // Heights are quantized only for compact reporting, never for qualification.
    std::map<std::pair<long long, long long>, size_t> heights, body_heights;
    std::map<std::string, size_t> layer_windows;
    for (size_t object_id = 0; object_id < print.objects().size(); ++object_id) {
        const PrintObject& object = *print.objects()[object_id];
        const double reference_spacing = support_material_flow(&object, float(object.slicing_parameters().layer_height)).spacing();
        report << "object=" << object_id << " model_layers=" << object.layers().size()
               << " support_layers=" << object.support_layers().size()
               << " flush_into_support=" << object.config().flush_into_support.value
               << " support_filament=" << object.config().support_filament.value
               << " interface_filament=" << object.config().support_interface_filament.value
               << " reference_spacing=" << reference_spacing << '\n';
        const auto layers = object.support_layers();
        for (size_t layer_index = 0; layer_index < layers.size(); ++layer_index) {
            const SupportLayer* layer = layers[layer_index];
            if (layer == nullptr)
                continue;
            ++support_layers;
            // Inspect all generated tree sources, including support-only Z.
            // Qualification diagnostics alone only cover allocation candidates.
            if (layer->tree_receiver_metadata) {
                std::map<SupportFlushPathSource, size_t> generated_sources;
                for (const auto& generated : layer->tree_receiver_metadata->generated_entities)
                    ++generated_sources[generated.source];
                for (const auto& source : generated_sources)
                    report << "tree_generated object=" << object_id << " z=" << layer->print_z
                           << " source=" << probe_source_name(source.first) << " roots=" << source.second << '\n';
            }
            const SupportLayer* lower = layer_index == 0 ? nullptr : layers[layer_index - 1];
            const LayerTools* event = nullptr;
            for (const LayerTools& candidate : print.tool_ordering())
                if (std::abs(candidate.print_z - layer->print_z) <= EPSILON) {
                    event = &candidate;
                    break;
                }
            const bool model_same_z = object.get_layer_at_printz(layer->print_z, EPSILON) != nullptr;
            if (layer->tree_receiver_metadata)
                for (const auto& program : layer->tree_receiver_metadata->programs) {
                    report << "tree_program object=" << object_id << " z=" << layer->print_z
                           << " program=" << program.program_id << " region=" << program.region_index
                           << " members=" << program.members.size() << " obligations=" << std::uint32_t(program.obligations)
                           << " raw_obligations=" << std::uint32_t(program.raw_obligations)
                           << " admission=" << int(program.admission)
                           << " cooling=" << int(program.cooling_status) << " foundation=" << program.foundation_result
                           << " foundation_proven=" << program.foundation_proven
                           << " native_continuity=" << program.native_continuity_proofs.size()
                           << " source_generation=" << program.source_generation << " fingerprint=" << program.geometry_fingerprint
                           << " valid=" << FlushReceiver::validate_tree_receiver_program(object, *layer, program.program_id,
                                program.source_generation, program.geometry_fingerprint) << '\n';
                }
            std::map<SupportFlushPathSource, size_t> layer_sources;
            size_t interface_role_groups = 0;
            for (size_t index = 0; index < layer->support_fills.entities.size(); ++index) {
                const SupportFlushPathSource source = layer->support_fills.support_flush_source(index);
                ++sources[source];
                ++layer_sources[source];
                const ExtrusionEntity* entity = layer->support_fills.entities[index];
                if (entity == nullptr)
                    continue;
                interface_role_groups += entity->role() == erSupportMaterialInterface;
                bool has_leaf = false, all_leaf_z_match = lower != nullptr;
                probe_leaf_paths(*entity, [&](const ExtrusionPath& path) {
                    has_leaf = true;
                    ++leaf_paths;
                    if (std::isfinite(layer->height) && std::isfinite(path.height)) {
                        const auto pair = std::make_pair(std::llround(layer->height * 1e6), std::llround(path.height * 1e6));
                        ++heights[pair];
                        if (source == SupportFlushPathSource::BodyInfill)
                            ++body_heights[pair];
                    } else
                        ++invalid_heights;
                    all_leaf_z_match = all_leaf_z_match && path.height > 0. && std::isfinite(path.height) &&
                        std::abs(lower->print_z - (layer->print_z - path.height)) <= EPSILON;
                });
                if (source == SupportFlushPathSource::TreeBodyInfill) {
                    const auto* descriptor = FlushReceiver::tree_receiver_descriptor(*layer, index);
                    report << "tree_descriptor object=" << object_id << " z=" << layer->print_z
                           << " root=" << index << " model_same_z=" << model_same_z;
                    if (descriptor != nullptr) {
                        report << " node=" << descriptor->node_type << " dependency=" << int(descriptor->dependency)
                               << " detachable=" << descriptor->detachable << " predecessors=" << descriptor->predecessors.size()
                               << " proof=" << FlushReceiver::validate_tree_receiver_predecessors(*layer, index)
                               << " foundation=" << int(FlushReceiver::evaluate_tree_support_foundation(object, *layer, index))
                               << " generation_rejections=" << std::uint32_t(descriptor->generation_rejections)
                               << " finalization_rejections=" << std::uint32_t(descriptor->finalization_rejections)
                               << " cooling_status=" << int(descriptor->cooling_status)
                               << " effective_rejections=" << std::uint32_t(tree_receiver_effective_rejections(*descriptor))
                               << " cooling_complete=" << layer->tree_receiver_metadata->cooling_domain.complete
                               << " cooling_polygons=" << layer->tree_receiver_metadata->cooling_domain.regions.size();
                        if (const auto* protection = FlushReceiver::tree_receiver_protection(*layer, index))
                            report << " region_window=" << protection->region_scoped
                                   << " component=" << protection->component_id
                                   << " protected_roots=" << protection->roots.size()
                                   << " protection_proof=" << FlushReceiver::validate_tree_receiver_protection(*layer, index);
                    } else report << " missing=1";
                    report << '\n';
                }
                if (source != SupportFlushPathSource::BodyInfill)
                    continue;
                ++body_groups;
                same_z_body += model_same_z;
                canonical_same_z_body += model_same_z && event != nullptr && event->has_object;
                const bool z_match = lower != nullptr && std::isfinite(layer->height) && layer->height > 0. &&
                    layer->bottom_z() > EPSILON && std::isfinite(lower->print_z) &&
                    std::abs(lower->print_z - layer->bottom_z()) <= EPSILON;
                foundation_z_pass += z_match;
                foundation_z_reject += !z_match;
                leaf_z_pass += has_leaf && all_leaf_z_match;
                leaf_z_reject += !has_leaf || !all_leaf_z_match;
                bool footprint_match = false;
                if (lower != nullptr && !lower->support_islands.empty()) {
                    const Polygons footprint = entity->polygons_covered_by_width();
                    footprint_match = !footprint.empty() && diff(footprint, lower->support_islands).empty();
                    footprint_pass += footprint_match;
                    footprint_reject += !footprint_match;
                } else
                    ++footprint_unavailable;
                const bool previous_foundation = z_match && footprint_match && lower->support_type == stInnerNormal &&
                    !lower->support_fills.empty();
                old_foundation_pass += previous_foundation;
                old_foundation_same_z_pass += previous_foundation && model_same_z;
                const auto foundation = FlushReceiver::evaluate_support_foundation(*entity, *layer, object, reference_spacing);
                ++new_foundations[foundation];
                if (model_same_z)
                    ++same_z_foundations[foundation];
                if (foundation == FlushReceiver::FoundationResult::OutsideRegion && outside_leaf_samples < 5) {
                    probe_leaf_paths(*entity, [&](const ExtrusionPath& path) {
                        if (outside_leaf_samples >= 5 ||
                            FlushReceiver::evaluate_support_foundation(path, *layer, object, reference_spacing) !=
                                FlushReceiver::FoundationResult::OutsideRegion)
                            return;
                        // Find the same touching support layer used by the real
                        // helper, solely to expose the geometry behind its result.
                        const SupportLayer* path_lower = nullptr;
                        const double bottom = layer->print_z - double(path.height);
                        for (size_t candidate_index = 0; candidate_index < layer_index; ++candidate_index) {
                            const SupportLayer* candidate = layers[candidate_index];
                            if (candidate != nullptr && std::abs(candidate->print_z - bottom) <= EPSILON &&
                                candidate->support_type == stInnerNormal && !candidate->support_fills.empty() &&
                                !candidate->support_islands.empty()) {
                                path_lower = candidate;
                                break;
                            }
                        }
                        if (path_lower == nullptr)
                            return;
                        const Polygons nominal = offset(path.polyline, float(coord_t(float(scale_(reference_spacing * 0.5)))));
                        const Polygons outside = diff(nominal, path_lower->support_islands);
                        const BoundingBox nominal_box = get_extents(nominal);
                        const BoundingBox islands_box = get_extents(path_lower->support_islands);
                        const BoundingBox outside_box = get_extents(outside);
                        const double area_scale = SCALING_FACTOR * SCALING_FACTOR;
                        report << "outside_leaf_sample object=" << object_id << " support_id=" << layer->id()
                               << " entity=" << index << " z=" << layer->print_z << " bottom_z=" << bottom
                               << " lower_id=" << path_lower->id() << " lower_z=" << path_lower->print_z
                               << " model_same_z=" << model_same_z << " reference_spacing=" << reference_spacing
                               << " path_width=" << path.width << " path_height=" << path.height
                               << " polyline_points=" << path.polyline.size()
                               << " polyline_bbox=" << probe_bbox(get_extents(path.polyline))
                               << " nominal_footprint_bbox=" << probe_bbox(nominal_box)
                               << " lower_islands_bbox=" << probe_bbox(islands_box)
                               << " diff_area_mm2=" << area(outside) * area_scale
                               << " diff_bbox=" << probe_bbox(outside_box)
                               << " diff_bbox_inside_lower_bbox=" << islands_box.contains(outside_box)
                               << " diff_intersection_lower_mm2=" << area(intersection(outside, to_polygons(path_lower->support_islands))) * area_scale
                               << " footprint_area_mm2=" << area(nominal) * area_scale
                               << " lower_islands_area_mm2=" << area(path_lower->support_islands) * area_scale << '\n';
                        ++outside_leaf_samples;
                    });
                }
                if ((!model_same_z || !previous_foundation) && failure_samples < 10) {
                    report << "foundation_sample object=" << object_id << " support_id=" << layer->id()
                           << " entity=" << index << " z=" << layer->print_z << " container_height=" << layer->height
                           << " lower_z=" << (lower == nullptr ? -1. : lower->print_z)
                           << " model_same_z=" << model_same_z << " container_z_match=" << z_match
                           << " all_leaf_z_match=" << (has_leaf && all_leaf_z_match)
                           << " footprint_match=" << footprint_match << '\n';
                    ++failure_samples;
                }
            }
            // Aggregate identical per-layer observations instead of emitting
            // hundreds of rows. Source presence preserves contact/interface
            // identity; role counts are separately visible even for Mixed data.
            std::ostringstream window;
            window << "model_same_z=" << model_same_z << " interface_role=" << (interface_role_groups != 0) << " sources=";
            for (const auto& source : layer_sources)
                window << probe_source_name(source.first) << ',';
            window << " tools=";
            if (event != nullptr) {
                for (size_t position = 0; position < event->extruders.size(); ++position)
                    window << position << ':' << event->extruders[position] << ',';
                window << " first=" << (event->extruders.empty() ? -1 : int(event->extruders.front())) << " transition_incoming_positions=";
                for (const auto& transition : event->wiping_extrusions().flush_receiver_plan().transitions) {
                    const auto found = std::find(event->extruders.begin(), event->extruders.end(), transition.new_filament_id);
                    window << transition.old_filament_id << '>' << transition.new_filament_id << '@'
                           << (found == event->extruders.end() ? -1 : int(found - event->extruders.begin())) << ',';
                }
            } else
                window << "no_same_z_event";
            ++layer_windows[window.str()];
        }
    }
    report << "support_summary layers=" << support_layers << " direct_body_groups=" << body_groups
           << " body_model_same_z=" << same_z_body << " body_canonical_model_same_z=" << canonical_same_z_body
           << " leaf_paths=" << leaf_paths << " invalid_leaf_heights=" << invalid_heights << '\n'
           << "foundation_observations container_z_pass=" << foundation_z_pass << " container_z_reject=" << foundation_z_reject
           << " footprint_pass_independent_of_z=" << footprint_pass << " footprint_reject=" << footprint_reject
           << " footprint_unavailable=" << footprint_unavailable << " old_container_rule_pass=" << old_foundation_pass
           << " old_container_rule_same_z_pass=" << old_foundation_same_z_pass
           << " all_leaf_z_pass=" << leaf_z_pass << " all_leaf_z_reject=" << leaf_z_reject << '\n';
    for (const auto result : {FlushReceiver::FoundationResult::Supported, FlushReceiver::FoundationResult::MissingLayer,
                              FlushReceiver::FoundationResult::VerticalGap, FlushReceiver::FoundationResult::OutsideRegion,
                              FlushReceiver::FoundationResult::UnsupportedGeometry})
        report << "new_foundation result=" << probe_foundation_name(result) << " body_groups=" << new_foundations[result]
               << " same_model_z_body_groups=" << same_z_foundations[result] << '\n';
    for (const auto& source : sources)
        report << "provenance source=" << probe_source_name(source.first) << " direct_groups=" << source.second << '\n';
    for (const auto& pair : heights)
        report << "height_pair container=" << pair.first.first / 1e6 << " leaf=" << pair.first.second / 1e6
               << " all_leaves=" << pair.second << " body_leaves=" << body_heights[pair.first] << '\n';
    for (const auto& window : layer_windows)
        report << "layer_window count=" << window.second << ' ' << window.first << '\n';
    FlushReceiver::QualificationAudit total_audit;
    for (const LayerTools& layer : print.tool_ordering())
        total_audit.merge(layer.wiping_extrusions().flush_receiver_plan().qualification_audit);
    using ProbeReason = FlushReceiver::QualificationReason;
    const std::pair<const char*, ProbeReason> tree_reasons[] = {
        {"cooling", ProbeReason::TreeCoolingObligation},
        {"structure", ProbeReason::TreeStructuralObligation},
        {"identity", ProbeReason::TreeIdentityBinding},
        {"ordered", ProbeReason::TreeOrderedDependency},
        {"unknown", ProbeReason::TreeUnknownDependency},
        {"mixed_ironing", ProbeReason::TreeMixedIroning},
        {"legacy_dependency", ProbeReason::TreeDependency},
        {"predecessor_identity", ProbeReason::TreePredecessorIdentity},
        {"protection_identity", ProbeReason::TreeProtectionIdentity},
        {"regional_window", ProbeReason::TreeRegionProtectionWindow},
        {"global_window", ProbeReason::TreeGlobalProtectionWindow}
    };
    for (const auto& reason : tree_reasons)
        report << "tree_qualification reason=" << reason.first
               << " checks=" << total_audit.count(reason.second) << '\n';
    Budget ledger;
    for (const LayerTools& layer : print.tool_ordering())
        for (const auto& transition : layer.wiping_extrusions().flush_receiver_plan().transitions) {
            ++ledger.transitions;
            ledger.required += transition.required_mm3;
            ledger.external += transition.external_mm3;
            ledger.credit += transition.internal_credit_mm3;
            ledger.support += transition.support_credit_mm3();
            ledger.skeleton += transition.skeleton_credit_mm3();
            ledger.receivers += transition.receivers.size();
        }
    std::uint64_t native_support_stamp = 1469598103934665603ULL;
    for (const unsigned char byte : ordinary_support_geometry(print)) {
        native_support_stamp ^= byte;
        native_support_stamp *= 1099511628211ULL;
    }
    report << "native_support_geometry fnv64=" << native_support_stamp << '\n';
    report << "ledger transitions=" << ledger.transitions << " receivers=" << ledger.receivers
           << " required_mm3=" << ledger.required << " external_mm3=" << ledger.external
           << " credit_mm3=" << ledger.credit << " support_credit_mm3=" << ledger.support
           << " skeleton_credit_mm3=" << ledger.skeleton << '\n';
    for (const auto& target : print.flush_receiver_density_targets())
        report << "density_event z_key=" << target.key.print_z << " old=" << target.key.old_extruder
               << " new=" << target.key.new_extruder << " occurrence=" << target.key.occurrence
               << " density=" << target.requested_density << " selected=" << target.selected_target
               << " growth=" << target.targeted_for_growth << " native_credit_mm3=" << target.native_credit_mm3
               << " predicted_credit_mm3=" << target.predicted_credit_mm3
               << " actual_matched=" << target.actual_matched << " actual_covered=" << target.actual_covered
               << " actual_credit_mm3=" << target.actual_credit_mm3
               << " actual_support_mm3=" << target.actual_support_credit_mm3
               << " actual_model_mm3=" << target.actual_model_credit_mm3
               << " actual_external_mm3=" << target.actual_external_mm3 << '\n';
    // Export is explicitly opt-in: the default probe is read-only after slicing.
    // Use the ordinary exporter and processor statistics, without asserting
    // nonzero credit, so the same probe explains both fallback and fixed runs.
    const char* output_path = std::getenv("FLUSH_RECEIVER_PROBE_OUTPUT");
    if (output_path != nullptr && *output_path != '\0') {
        std::cout << report.str() << std::flush;
        report.str("");
        report.clear();
        ExportedGCode output;
        output.run(print);
        boost::filesystem::copy_file(output.path, boost::filesystem::path(output_path),
                                     boost::filesystem::copy_option::overwrite_if_exists);
        report << "export receiver_markers=" << output.receiver_markers()
               << " support_receiver_mm3=" << sum_volumes(output.result.print_statistics.support_receiver_volumes_per_extruder)
               << " skeleton_receiver_mm3=" << sum_volumes(output.result.print_statistics.skeleton_receiver_volumes_per_extruder)
               << " support_total_mm3=" << sum_volumes(output.result.print_statistics.support_volumes_per_extruder)
               << " model_total_mm3=" << sum_volumes(output.result.print_statistics.model_volumes_per_extruder)
               << " output=" << output_path << '\n';
    }
    report << "FLUSH_RECEIVER_PROBE_END\n";
    std::cout << report.str() << std::flush;
    SUCCEED("External receiver probe completed; see FLUSH_RECEIVER_PROBE output.");
}


// Portable real tree input. The broad cantilever overhang goes through the
// active Hybrid/ePolygon generator; tests inject neither tags nor extrusion.
static DynamicPrintConfig tree_receiver_config()
{
    auto config = receiver_config();
    config.set_deserialize_strict("flush_volumes_matrix", "0,1,1,0");
    const std::initializer_list<std::pair<const char*, const char*>> settings = {
        {"support_type", "tree(auto)"},
        {"support_style", "tree_hybrid"}, {"support_base_pattern", "rectilinear"},
        {"support_base_pattern_tree", "hollow"}, {"tree_support_wall_count", "0"},
        {"tree_support_wall_count_tree", "0"}, {"tree_hybrid_cross_height", "0"}
    };
    for (const auto& setting : settings)
        config.set_deserialize_strict(setting.first, setting.second);
    return config;
}

static std::pair<size_t, double> tree_reservations(const Print& print)
{
    size_t groups = 0;
    double credit = 0.;
    for (const auto& layer : print.tool_ordering())
        for (const auto& transition : layer.wiping_extrusions().flush_receiver_plan().transitions)
            for (const auto& receiver : transition.receivers)
                if (receiver.support_source == FlushReceiver::SupportReceiverSource::TreeInterior ||
                    receiver.support_source == FlushReceiver::SupportReceiverSource::TreeProgram ||
                    receiver.support_source == FlushReceiver::SupportReceiverSource::OrganicShellProgram) {
                    CHECK(receiver.kind == FlushReceiver::ReceiverKind::SupportBody);
                    REQUIRE(receiver.source_generation != 0);
                    REQUIRE(receiver.support_layer != nullptr);
                    if (receiver.support_source == FlushReceiver::SupportReceiverSource::OrganicShellProgram) {
                        REQUIRE_FALSE(receiver.support_members.empty());
                        REQUIRE(FlushReceiver::validate_organic_support_program(*receiver.object, *receiver.support_layer,
                            receiver.support_program_id, receiver.source_generation, receiver.support_program_fingerprint));
                    } else if (receiver.support_source == FlushReceiver::SupportReceiverSource::TreeProgram) {
                        REQUIRE_FALSE(receiver.support_members.empty());
                        REQUIRE(FlushReceiver::validate_tree_receiver_program(*receiver.object, *receiver.support_layer,
                            receiver.support_program_id, receiver.source_generation, receiver.support_program_fingerprint));
                    } else {
                        REQUIRE(FlushReceiver::evaluate_tree_support_foundation(*receiver.object, *receiver.support_layer,
                            receiver.source_entity_index, receiver.source_generation) == FlushReceiver::FoundationResult::Supported);
                    }
                    ++groups;
                    credit += receiver.credit_mm3;
                }
    return {groups, credit};
}

static std::vector<unsigned> frozen_tools(const Print& print)
{
    std::vector<unsigned> result;
    for (const auto& layer : print.tool_ordering())
        result.insert(result.end(), layer.extruders.begin(), layer.extruders.end());
    return result;
}

TEST_CASE("Real Hybrid polygon interiors share purge without adding support geometry or tools",
          "[FlushReceiver][Integration][TreeReceiver]")
{
    auto config = tree_receiver_config();
    ReceiverPrintFixture fixture(config);
    demand_most_native_capacity(fixture.print);
    const auto trees = tree_reservations(fixture.print);
    REQUIRE(trees.first > 0);
    REQUIRE(trees.second > 0.);
    const Budget budget = check_budget(fixture.print);
    std::set<size_t> copies;
    for (const auto& layer : fixture.print.tool_ordering())
        for (const auto& transition : layer.wiping_extrusions().flush_receiver_plan().transitions)
            for (const auto& receiver : transition.receivers)
                if (receiver.support_source == FlushReceiver::SupportReceiverSource::TreeInterior ||
                    receiver.support_source == FlushReceiver::SupportReceiverSource::TreeProgram)
                    copies.insert(receiver.instance_id);
    REQUIRE(copies.size() == 2);
    ExportedGCode received;
    { std::ofstream prior(received.path.string(), std::ios::binary); prior << "previous complete export\n"; }
    received.run(fixture.print);
    CHECK(received.receiver_markers() == budget.receivers);
    CHECK(sum_volumes(received.result.print_statistics.support_receiver_volumes_per_extruder) > 0.);
    CHECK(received.external_mm3() + .001 * budget.transitions >= budget.external);
    config.set_key_value("flush_volumes_matrix", fixture.print.config().flush_volumes_matrix.clone());
    ReceiverPrintFixture ordinary(config);
    for (const PrintObject* object : ordinary.print.objects())
        for (SupportLayer* layer : object->support_layers())
            layer->tree_receiver_metadata.reset();
    CHECK(frozen_tools(ordinary.print) == frozen_tools(fixture.print));
    ExportedGCode baseline;
    baseline.run(ordinary.print);
    CHECK(baseline.receiver_markers() == 0);
    CHECK(baseline.external_mm3() - received.external_mm3() == Approx(trees.second).margin(0.5));
    std::cout << "[TREE_RECEIVER_AB] instance_groups=" << trees.first << " credit_mm3=" << trees.second
        << " purpose_mm3=" << sum_volumes(received.result.print_statistics.support_receiver_volumes_per_extruder)
        << " saved_external_mm3=" << baseline.external_mm3() - received.external_mm3()
        << " transitions=" << budget.transitions << '\n';
    CHECK(sum_volumes(baseline.result.print_statistics.support_volumes_per_extruder) ==
          Approx(sum_volumes(received.result.print_statistics.support_volumes_per_extruder)).margin(0.15));
    CHECK(sum_volumes(baseline.result.print_statistics.model_volumes_per_extruder) ==
          Approx(sum_volumes(received.result.print_statistics.model_volumes_per_extruder)).margin(0.15));
}

TEST_CASE("Hollow and newly supported native tree styles expose complete programs while Lightning remains protected",
          "[FlushReceiver][Integration][TreeReceiver][Eligibility]")
{
    const int boundary = GENERATE(1, 2, 3, 4);
    auto config = tree_receiver_config();
    if (boundary == 1) config.set_deserialize_strict("support_base_pattern", "hollow");
    if (boundary == 2) config.set_deserialize_strict("support_style", "organic");
    if (boundary == 3) config.set_deserialize_strict("support_style", "tree_slim");
    if (boundary == 4) config.set_deserialize_strict("support_base_pattern", "lightning");
    INFO("tree boundary " << boundary);
    ReceiverPrintFixture fixture(config);
    const Budget budget = check_budget(fixture.print);
    const auto trees = tree_reservations(fixture.print);
    if (boundary == 1) {
        // A completed hollow native shell remains a whole-region wall program.
        REQUIRE(trees.first > 0);
        REQUIRE(trees.second > 0.);
        CHECK(budget.credit == Approx(trees.second).margin(1e-8));
        std::size_t programs = 0;
        std::size_t legacy_interiors = 0;
        for (const auto& tools : fixture.print.tool_ordering())
            for (const auto& transition : tools.wiping_extrusions().flush_receiver_plan().transitions)
                for (const auto& receiver : transition.receivers) {
                    legacy_interiors += receiver.support_source == FlushReceiver::SupportReceiverSource::TreeInterior;
                    REQUIRE(receiver.support_source == FlushReceiver::SupportReceiverSource::TreeProgram);
                    ++programs;
                    REQUIRE_FALSE(receiver.support_members.empty());
                    std::size_t native_walls = 0;
                    for (const auto& member : receiver.support_members) {
                        const auto& records = receiver.support_layer->tree_receiver_metadata->generated_entities;
                        const auto record = std::find_if(records.begin(), records.end(), [&](const auto& source) {
                            return source.entity == member.entity;
                        });
                        REQUIRE(record != records.end());
                        const auto source = receiver.support_layer->support_fills.support_flush_source(member.root_index);
                        ++native_walls;
                        CHECK(member.is_wall);
                        CHECK(source == SupportFlushPathSource::TreeBranchShell);
                    }
                    REQUIRE(native_walls > 0);
                }
        CHECK(programs == trees.first);
        CHECK(legacy_interiors == 0);
    } else if (boundary == 2 || boundary == 3) {
        REQUIRE(trees.first > 0);
        REQUIRE(trees.second > 0.);
        CHECK(budget.credit == Approx(trees.second).margin(1e-8));
        const auto expected_source = boundary == 2 ? FlushReceiver::SupportReceiverSource::OrganicShellProgram :
            FlushReceiver::SupportReceiverSource::TreeProgram;
        for (const auto& tools : fixture.print.tool_ordering())
            for (const auto& transition : tools.wiping_extrusions().flush_receiver_plan().transitions)
                for (const auto& receiver : transition.receivers) {
                    CHECK(receiver.support_source == expected_source);
                    REQUIRE_FALSE(receiver.support_members.empty());
                    CHECK(receiver.source_layer_id != 0);
                    for (const auto& member : receiver.support_members) {
                        const auto source = receiver.support_layer->support_fills.support_flush_source(member.root_index);
                        if (boundary == 2) {
                            CHECK(source == SupportFlushPathSource::OrganicContour);
                            CHECK_FALSE(member.is_wall); // A full organic cohort has no independently proved wall split.
                        } else {
                            CHECK((source == SupportFlushPathSource::TreeBranchShell || source == SupportFlushPathSource::TreeBodyInfill));
                        }
                    }
                }
    } else {
        CHECK(trees.first == 0);
        CHECK(budget.credit == 0.);
    }
    ExportedGCode output;
    output.run(fixture.print);
    CHECK(output.receiver_markers() == budget.receivers);
    CHECK(output.external_mm3() + .001 * budget.transitions >= budget.external);
    if (boundary <= 3) {
        CHECK(sum_volumes(output.result.print_statistics.support_receiver_volumes_per_extruder) > 0.);
        CHECK(output.external_mm3() + sum_volumes(output.result.print_statistics.support_receiver_volumes_per_extruder) >=
              budget.required - 1e-5);
        // Refund the same source geometry, rather than rebuilding a different
        // hollow support. Ordinary output must neither lose nor duplicate walls.
        for (const auto* object : fixture.print.objects())
            for (auto* layer : object->support_layers()) {
                layer->tree_receiver_metadata.reset();
                layer->organic_receiver_metadata.reset();
            }
        ExportedGCode ordinary;
        ordinary.run(fixture.print);
        CHECK(ordinary.receiver_markers() == 0);
        CHECK(ordinary.external_mm3() + .001 * budget.transitions >= budget.required);
        CHECK(sum_volumes(ordinary.result.print_statistics.support_volumes_per_extruder) ==
              Approx(sum_volumes(output.result.print_statistics.support_volumes_per_extruder)).margin(0.2));
        CHECK(sum_volumes(ordinary.result.print_statistics.model_volumes_per_extruder) ==
              Approx(sum_volumes(output.result.print_statistics.model_volumes_per_extruder)).margin(0.2));
    } else {
        CHECK(output.receiver_markers() == 0);
        CHECK(output.external_mm3() + .001 * budget.transitions >= budget.required);
    }
}

TEST_CASE("Lost final tree proof refunds credit before any output and preserves support",
          "[FlushReceiver][Integration][TreeReceiver][Lifecycle]")
{
    ReceiverPrintFixture fixture(tree_receiver_config());
    REQUIRE(tree_reservations(fixture.print).first > 0);
    ExportedGCode received;
    received.run(fixture.print);
    for (const PrintObject* object : fixture.print.objects())
        for (SupportLayer* layer : object->support_layers())
            layer->tree_receiver_metadata.reset();
    ExportedGCode fallback;
    fallback.run(fixture.print);
    CHECK(fallback.receiver_markers() == 0);
    CHECK(fallback.external_mm3() > received.external_mm3());
    CHECK(sum_volumes(fallback.result.print_statistics.support_volumes_per_extruder) ==
          Approx(sum_volumes(received.result.print_statistics.support_volumes_per_extruder)).margin(0.15));
    replan_probe_fixture(fixture.print);
    CHECK(check_budget(fixture.print).credit == 0.);
    const auto issues = FlushReceiver::diagnose(fixture.print, fixture.print.tool_ordering());
    CHECK(std::any_of(issues.begin(), issues.end(), [](const FlushReceiver::EligibilityIssue& issue) {
        return issue.option_key == "tree_finalization_stale";
    }));
}


TEST_CASE("Missing tree execution event aborts publication after withholding",
          "[FlushReceiver][Integration][TreeReceiver][AtomicExport]")
{
    ReceiverPrintFixture fixture(tree_receiver_config());
    REQUIRE(tree_reservations(fixture.print).first > 0);
    for (auto& layer : const_cast<ToolOrdering&>(fixture.print.tool_ordering()).layer_tools())
        for (auto& transition : layer.wiping_extrusions().flush_receiver_plan().transitions)
            if (!transition.receivers.empty())
                transition.old_filament_id = std::numeric_limits<unsigned>::max();
    ExportedGCode output;
    const std::string sentinel = "previous complete export\n";
    { std::ofstream prior(output.path.string(), std::ios::binary); prior << sentinel; }
    CHECK_THROWS(fixture.print.export_gcode(output.path.string(), &output.result));
    std::ifstream preserved(output.path.string(), std::ios::binary);
    REQUIRE(preserved.good());
    const std::string actual{std::istreambuf_iterator<char>(preserved), std::istreambuf_iterator<char>()};
    CHECK(actual == sentinel);
    CHECK_FALSE(boost::filesystem::exists(output.path.string() + ".tmp"));
}

TEST_CASE("Ordinary support tree interiors and skeleton reserve one shared budget",
          "[FlushReceiver][Integration][TreeReceiver][Combined]")
{
    auto config = tree_receiver_config();
    config.set_deserialize_strict("sparse_infill_density", "20%");
    config.set_deserialize_strict("locked_skeleton_infill_pattern", "grid");
    config.set_deserialize_strict("skin_infill_depth", "0.8");
    config.set_deserialize_strict("flush_volumes_matrix", "0,40,40,0");
    ReceiverPrintFixture fixture(config);
    ModelObject* normal = fixture.model.add_object(*fixture.model.objects.front());
    normal->name = "receiver-ordinary-cantilever";
    normal->config.set_key_value("support_type", new ConfigOptionEnum<SupportType>(stNormalAuto));
    normal->config.set_key_value("support_style", new ConfigOptionEnum<SupportMaterialStyle>(smsGrid));
    normal->clear_instances();
    normal->add_instance()->set_offset(Vec3d(150., 70., 0.));
    fixture.print.apply(fixture.model, config);
    fixture.print.set_status_silent();
    fixture.print.process();
    const Budget budget = check_budget(fixture.print);
    REQUIRE(budget.skeleton > 0.);
    REQUIRE(tree_reservations(fixture.print).second > 0.);
    double normal_credit = 0.;
    for (const auto& layer : fixture.print.tool_ordering())
        for (const auto& transition : layer.wiping_extrusions().flush_receiver_plan().transitions) {
            unsigned previous_priority = 0;
            for (const auto& receiver : transition.receivers) {
                const unsigned priority = receiver.kind == FlushReceiver::ReceiverKind::Skeleton ? 2 :
                    (receiver.support_source == FlushReceiver::SupportReceiverSource::TreeInterior ||
                     receiver.support_source == FlushReceiver::SupportReceiverSource::TreeProgram) ? 1 : 0;
                CHECK(priority >= previous_priority);
                previous_priority = priority;
                if (priority == 0) normal_credit += receiver.credit_mm3;
            }
        }
    REQUIRE(normal_credit > 0.);
    ExportedGCode output;
    output.run(fixture.print);
    CHECK(output.receiver_markers() == budget.receivers);
    CHECK(output.external_mm3() + .001 * budget.transitions >= budget.external);
    CHECK(sum_volumes(output.result.print_statistics.support_receiver_volumes_per_extruder) +
          sum_volumes(output.result.print_statistics.skeleton_receiver_volumes_per_extruder) ==
          Approx(budget.receiver_print).margin(0.5));
}


TEST_CASE("Support permission changes enable native tree capacity",
          "[FlushReceiver][Integration][TreeReceiver][Invalidation]")
{
    auto config = tree_receiver_config();
    config.set_deserialize_strict("flush_into_support", "0");
    ReceiverPrintFixture fixture(config);
    const auto before = tree_reservations(fixture.print);
    REQUIRE(before.first == 0);
    config.set_deserialize_strict("flush_into_support", "1");
    fixture.print.apply(fixture.model, config);
    fixture.print.process();
    REQUIRE(tree_reservations(fixture.print).first > 0);
    ExportedGCode output;
    output.run(fixture.print);
    CHECK(output.receiver_markers() == check_budget(fixture.print).receivers);
}

TEST_CASE("Tree receiver mode never manufactures support for a model without overhangs",
          "[FlushReceiver][Integration][TreeReceiver][Eligibility]")
{
    ReceiverPrintFixture fixture(tree_receiver_config(), false);
    for (const auto* object : fixture.print.objects())
        CHECK(object->support_layers().empty());
    const Budget budget = check_budget(fixture.print);
    CHECK(budget.credit == 0.);
    ExportedGCode output;
    output.run(fixture.print);
    CHECK(output.receiver_markers() == 0);
    CHECK(output.external_mm3() + .001 * budget.transitions >= budget.required);
}

TEST_CASE("Independent tree events never borrow receiver paths across model Z",
          "[FlushReceiver][Integration][TreeReceiver][Foundation]")
{
    auto config = tree_receiver_config();
    config.set_deserialize_strict("independent_support_layer_height", "1");
    config.set_deserialize_strict("support_top_z_distance", "0.17");
    ReceiverPrintFixture fixture(config);
    size_t support_only = 0;
    for (const auto& layer : fixture.print.tool_ordering()) {
        if (layer.has_support && !layer.has_object) {
            ++support_only;
            for (const auto& transition : layer.wiping_extrusions().flush_receiver_plan().transitions)
                CHECK(transition.receivers.empty());
        }
        for (const auto& transition : layer.wiping_extrusions().flush_receiver_plan().transitions)
            for (const auto& receiver : transition.receivers)
                REQUIRE(receiver.object->get_layer_at_printz(layer.print_z, EPSILON) != nullptr);
    }
    REQUIRE(support_only > 0);
    const Budget budget = check_budget(fixture.print);
    ExportedGCode output;
    output.run(fixture.print);
    CHECK(output.receiver_markers() == budget.receivers);
    CHECK(output.external_mm3() + .001 * budget.transitions >= budget.external);
}


static DynamicPrintConfig dependent_tree_config(const char* style);

TEST_CASE("Real independent and dependent tree receivers retain the supplied i8 loading and multi-segment purge template",
          "[FlushReceiver][Integration][TreeReceiver][I8]")
{
    const bool multiple_segments = GENERATE(false, true);
    const bool dependent = GENERATE(false, true);
    auto config = dependent ? dependent_tree_config("tree_strong") : tree_receiver_config();
    const auto input_directory = boost::filesystem::path(TEST_DATA_DIR) / "flush_receiver";
    const auto load = [&](const char* filename) {
        std::ifstream input((input_directory / filename).string(), std::ios::binary);
        REQUIRE(input.good());
        return std::string{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    };
    config.set_deserialize_strict("gcode_flavor", "klipper");
    config.set_deserialize_strict("use_relative_e_distances", "1");
    config.set_deserialize_strict("machine_start_gcode", load("i8_start.gcode"));
    config.set_deserialize_strict("change_filament_gcode", load("i8_change_filament.gcode"));
    config.set_deserialize_strict("before_layer_change_gcode", ";BEFORE_LAYER_CHANGE\nG92 E0\n");
    config.set_deserialize_strict("layer_change_gcode", ";AFTER_LAYER_CHANGE\nG92 E0\n");
    config.set_deserialize_strict("retraction_length", "0.6,0.9");
    config.set_deserialize_strict("retract_length_toolchange", "1,1.5");
    config.set_deserialize_strict("retract_when_changing_layer", "1,1");
    config.set_deserialize_strict("flush_volumes_matrix", multiple_segments ? "0,360,360,0" : "0,1,1,0");
    ReceiverPrintFixture fixture(config);
    const Budget budget = check_budget(fixture.print);
    if (multiple_segments) CHECK(tree_reservations(fixture.print).second == 0.);
    else REQUIRE(tree_reservations(fixture.print).second > 0.);
    ExportedGCode output;
    output.run(fixture.print);
    CHECK(output.receiver_markers() == budget.receivers);
    CHECK(output.external_mm3() + .001 * budget.transitions >= budget.external);
    if (multiple_segments) CHECK(sum_volumes(output.result.print_statistics.support_receiver_volumes_per_extruder) == 0.);
    else CHECK(sum_volumes(output.result.print_statistics.support_receiver_volumes_per_extruder) > 0.);
    REQUIRE(output.text.find("; FLUSH_RECEIVER_STATE_BOUNDARY") != std::string::npos);
    // Exercise fresh export-local receipts as well as the exact supplied custom
    // template. A second export cannot inherit completed or withheld tree state.
    ExportedGCode repeated;
    repeated.run(fixture.print);
    CHECK(repeated.receiver_markers() == budget.receivers);
    CHECK(repeated.external_mm3() == Approx(output.external_mm3()).margin(1e-5));
}


// V1-B deliberately changes only eligibility. The ordinary producer still owns
// every wall, fill, point and hierarchy. Compare full source geometry before
// looking at purge savings, so a fabricated receiver cannot pass the A/B test.
static void append_tree_geometry(const ExtrusionEntity& entity, std::ostringstream& out)
{
    out << 'r' << int(entity.role()) << ':' << entity.can_reverse();
    if (const auto* path = dynamic_cast<const ExtrusionPath*>(&entity)) {
        out << 'p' << path->width << ',' << path->height << ',' << path->mm3_per_mm;
        for (const Point& point : path->polyline.points)
            out << '(' << point.x() << ',' << point.y() << ')';
    } else if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(&entity)) {
        out << 'm' << multi->paths.size();
        for (const auto& path : multi->paths) append_tree_geometry(path, out);
    } else if (const auto* loop = dynamic_cast<const ExtrusionLoop*>(&entity)) {
        out << 'l' << loop->paths.size();
        for (const auto& path : loop->paths) append_tree_geometry(path, out);
    } else if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&entity)) {
        out << 'c' << collection->no_sort << ',' << collection->entities.size();
        for (const auto* child : collection->entities) {
            REQUIRE(child != nullptr);
            append_tree_geometry(*child, out);
        }
    } else FAIL("Unrecognized native tree extrusion type");
}

static std::string tree_geometry_signature(const Print& print, bool native_only = false, bool source_tags = true)
{
    std::ostringstream out;
    out << std::setprecision(17);
    for (const PrintObject* object : print.objects())
        for (const SupportLayer* layer : object->support_layers()) {
            out << 'z' << layer->print_z << ':' << layer->height;
            if (!native_only) append_tree_geometry(layer->support_fills, out);
            else {
                // A mode/config change may legitimately restore away optional
                // density roots. Compare every COMPLETE remaining native root
                // in relative order, retaining exact type/geometry fingerprints
                // and the original no_sort hierarchy; never flatten a shell.
                out << 'c' << layer->support_fills.no_sort << ':' << layer->support_fills.can_reverse();
                for (std::size_t index = 0; index < layer->support_fills.size(); ++index) {
                    const auto* entity = layer->support_fills.entities[index];
                    REQUIRE(entity != nullptr);
                    if (source_tags) out << 's' << int(layer->support_fills.support_flush_source(index)) << ':';
                    out << FlushReceiver::tree_support_entity_fingerprint(*entity);
                    append_tree_geometry(*entity, out);
                }
            }
        }
    return out.str();
}

static DynamicPrintConfig dependent_tree_config(const char* style)
{
    auto config = tree_receiver_config();
    config.set_deserialize_strict("support_style", style);
    config.set_deserialize_strict("support_base_pattern_tree", "rectilinear");
    config.set_deserialize_strict("tree_support_branch_diameter", "6");
    // Hybrid's narrow native overhang needs a 30-degree threshold; at 45
    // the ordinary generator creates no support. Strong uses the broad fixture.
    config.set_deserialize_strict("support_threshold_angle", std::string(style) == "tree_hybrid" ? "30" : "45");
    config.set_deserialize_strict("tree_support_wall_count_tree", "1");
    config.set_deserialize_strict("tree_support_organic_validate_repair", "0");
    return config;
}

static std::vector<unsigned> exported_tools(const std::string& text)
{
    std::vector<unsigned> result;
    std::istringstream lines(text);
    std::string line, command;
    while (std::getline(lines, line)) {
        std::istringstream words(line.substr(0, line.find(';')));
        command.clear();
        words >> command;
        if (command.size() > 1 && command[0] == 'T' &&
            std::all_of(command.begin() + 1, command.end(), [](unsigned char c) { return std::isdigit(c); }))
            result.push_back(unsigned(std::stoul(command.substr(1))));
    }
    return result;
}

// An older cached stack can lack the immutable native receipt. Keep the old
// interior/predecessor protocol independently covered in that legitimate state.
// Destroy reservations BEFORE changing metadata generations. No source path,
// cooling fact or structural flag is synthesized, cleared or reclassified.
namespace { bool restore_growth_native_reference(Print& print); }

static void use_legacy_tree_receipt_fallback(Print& print)
{
    auto& ordering = const_cast<ToolOrdering&>(print.tool_ordering());
    ordering.clear();
    for (const PrintObject* object : print.objects())
        for (SupportLayer* layer : object->support_layers())
            if (layer->tree_receiver_metadata) {
                layer->tree_receiver_metadata->native_continuity.reset();
                FlushReceiver::finalize_tree_receiver_metadata(*layer);
            }
    ordering = ToolOrdering(print, -1, false);
    replan_probe_fixture(print);
}

TEST_CASE("Native Strong and Hybrid branch infill waits for instance-specific original walls",
          "[FlushReceiver][Integration][TreeReceiver][TreeReceiverV1B]")
{
    const char* style = GENERATE("tree_strong", "tree_hybrid");
    INFO("native branch style " << style);
    auto config = dependent_tree_config(style);
    const bool narrow_branch_fixture = std::string(style) == "tree_hybrid";
    ReceiverPrintFixture fixture(config, true, true, false, narrow_branch_fixture);
    use_legacy_tree_receipt_fallback(fixture.print);
    const Budget budget = check_budget(fixture.print);
    std::size_t dependent_groups = 0, branch_groups = 0;
    std::set<std::size_t> instances;
    for (const LayerTools& layer : fixture.print.tool_ordering())
        for (const auto& transition : layer.wiping_extrusions().flush_receiver_plan().transitions)
            for (const auto& receiver : transition.receivers) {
                if (receiver.tree_predecessors.empty()) continue;
                ++dependent_groups;
                instances.insert(receiver.instance_id);
                REQUIRE(receiver.support_source == FlushReceiver::SupportReceiverSource::TreeInterior);
                const auto* descriptor = FlushReceiver::tree_receiver_descriptor(*receiver.support_layer, receiver.source_entity_index);
                REQUIRE(descriptor != nullptr);
                if (descriptor->node_type != 2) ++branch_groups;
                REQUIRE(FlushReceiver::evaluate_tree_support_foundation(*receiver.object, *receiver.support_layer,
                    receiver.source_entity_index, receiver.source_generation) == FlushReceiver::FoundationResult::Supported);
                CHECK(descriptor->dependency == TreeReceiverDependency::SameLayerPredecessor);
                CHECK(descriptor->detachable);
                CHECK(descriptor->predecessors.size() == receiver.tree_predecessors.size());
                const auto original = std::find(layer.extruders.begin(), layer.extruders.end(), receiver.original_extruder);
                const auto incoming = std::find(layer.extruders.begin(), layer.extruders.end(), transition.new_filament_id);
                REQUIRE(original != layer.extruders.end());
                REQUIRE(incoming != layer.extruders.end());
                CHECK(original < incoming);
                for (const auto& predecessor : receiver.tree_predecessors) {
                    CHECK(predecessor.original_extruder == receiver.original_extruder);
                    CHECK(predecessor.source_generation == receiver.source_generation);
                    REQUIRE(predecessor.root_index < receiver.support_layer->support_fills.size());
                    CHECK(predecessor.entity == receiver.support_layer->support_fills.entities[predecessor.root_index]);
                    CHECK(receiver.support_layer->support_fills.support_flush_source(predecessor.root_index) == SupportFlushPathSource::TreeBranchShell);
                    CHECK(predecessor.geometry_fingerprint != 0);
                }
            }
    REQUIRE(dependent_groups > 0);
    REQUIRE(branch_groups > 0);
    REQUIRE(instances.size() == 2);
    const std::string geometry = tree_geometry_signature(fixture.print);
    ExportedGCode received;
    received.run(fixture.print);
    CHECK(received.receiver_markers() == budget.receivers);
    REQUIRE(received.text.find("; TREE_PREDECESSOR_COMPLETE ") != std::string::npos);
    CHECK(received.text.find("; TREE_PREDECESSOR_COMPLETE ") < received.text.find("; FLUSH_RECEIVER_START "));
    CHECK(received.external_mm3() + .001 * budget.transitions >= budget.external);
    CHECK(sum_volumes(received.result.print_statistics.support_receiver_volumes_per_extruder) > 0.);
    // A fresh export must re-establish every instance's ordinary wall receipts.
    ExportedGCode repeated;
    repeated.run(fixture.print);
    CHECK(repeated.receiver_markers() == received.receiver_markers());
    CHECK(repeated.external_mm3() == Approx(received.external_mm3()).margin(1e-5));
    ReceiverPrintFixture baseline_fixture(config, true, true, false, narrow_branch_fixture);
    CHECK(tree_geometry_signature(baseline_fixture.print) == geometry);
    CHECK(frozen_tools(baseline_fixture.print) == frozen_tools(fixture.print));
    ExportedGCode baseline;
    for (const PrintObject* object : baseline_fixture.print.objects())
        for (SupportLayer* layer : object->support_layers())
            layer->tree_receiver_metadata.reset();
    baseline.run(baseline_fixture.print);
    CHECK(baseline.receiver_markers() == 0);
    CHECK(exported_tools(baseline.text) == exported_tools(received.text));
    CHECK(baseline.external_mm3() - received.external_mm3() == Approx(budget.credit).margin(0.5));
    CHECK(sum_volumes(baseline.result.print_statistics.support_volumes_per_extruder) ==
          Approx(sum_volumes(received.result.print_statistics.support_volumes_per_extruder)).margin(0.2));
    CHECK(sum_volumes(baseline.result.print_statistics.model_volumes_per_extruder) ==
          Approx(sum_volumes(received.result.print_statistics.model_volumes_per_extruder)).margin(0.2));
    std::cout << "[TREE_RECEIVER_V1B_AB] style=" << style << " dependent_groups=" << dependent_groups
              << " branch_groups=" << branch_groups << " credit_mm3=" << budget.credit
              << " saved_external_mm3=" << baseline.external_mm3() - received.external_mm3() << '\n';
}

TEST_CASE("Dependent tree reservations reject missing or forged predecessor identities before export",
          "[FlushReceiver][Integration][TreeReceiver][TreeReceiverV1B][Lifecycle]")
{
    const int damage = GENERATE(0, 1, 2, 3);
    ReceiverPrintFixture fixture(dependent_tree_config("tree_strong"));
    use_legacy_tree_receipt_fallback(fixture.print);
    std::size_t dependent_groups = 0;
    for (const LayerTools& layer : fixture.print.tool_ordering()) {
        auto& plan = const_cast<FlushReceiver::LayerPlan&>(layer.wiping_extrusions().flush_receiver_plan());
        for (auto& transition : plan.transitions)
            for (auto& receiver : transition.receivers) {
                if (receiver.tree_predecessors.empty()) continue;
                ++dependent_groups;
                if (damage == 0) receiver.tree_predecessors.clear();
                if (damage == 1) ++receiver.tree_predecessors.front().geometry_fingerprint;
                if (damage == 2) ++receiver.tree_predecessors.front().source_generation;
                if (damage == 3) receiver.tree_predecessors.front().original_extruder = transition.new_filament_id;
            }
    }
    REQUIRE(dependent_groups > 0);
    ExportedGCode fallback;
    fallback.run(fixture.print);
    CHECK(fallback.receiver_markers() == 0);
    CHECK(fallback.external_mm3() + .001 * check_budget(fixture.print).transitions >= check_budget(fixture.print).required);
    CHECK(fallback.text.find("; TREE_PREDECESSOR_COMPLETE ") == std::string::npos);
}


TEST_CASE("An empty native predecessor aborts after withholding and preserves the previous export",
          "[FlushReceiver][Integration][TreeReceiver][TreeReceiverV1B][AtomicExport]")
{
    auto config = dependent_tree_config("tree_strong");
    // Native seam clipping can erase a complete small loop while the frozen
    // source geometry is still valid. This exercises a REAL normal-output failure
    // after static preflight, rather than merely damaging a reservation field.
    config.set_deserialize_strict("seam_gap", "10000%");
    // Keep both model tools printable after the upstream empty-perimeter filter.
    config.set_deserialize_strict("sparse_infill_density", "20%");
    ReceiverPrintFixture fixture(config);
    use_legacy_tree_receipt_fallback(fixture.print);
    REQUIRE(tree_reservations(fixture.print).second > 0.);
    ExportedGCode output;
    const std::string previous = "previous complete export must survive empty predecessor\n";
    { std::ofstream prior(output.path.string(), std::ios::binary); prior << previous; }
    CHECK_THROWS_AS(output.run(fixture.print), Slic3r::SlicingError);
    std::ifstream input(output.path.string(), std::ios::binary);
    CHECK(std::string{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()} == previous);
    CHECK_FALSE(boost::filesystem::exists(output.path.string() + ".tmp"));
}

TEST_CASE("Dual-material interface ironing leaves the support body on its own tool", "[SupportToolpaths][Integration]")
{
    auto config = receiver_config();
    config.set_deserialize_strict("support_filament", "1");
    config.set_deserialize_strict("support_interface_filament", "2");
    config.set_deserialize_strict("support_interface_not_for_body", "0");
    config.set_deserialize_strict("flush_into_support", "0");
    config.set_deserialize_strict("ironing_support_layer", "1");
    ReceiverPrintFixture fixture(config);
    ExportedGCode output;
    output.run(fixture.print);
    double body = 0., ironing = 0.;
    for (const auto& move : output.result.moves) {
        if (move.type != EMoveType::Extrude || move.delta_extruder <= 0.)
            continue;
        if (move.extrusion_role == erSupportMaterial || move.extrusion_role == erSupportTransition) {
            REQUIRE(move.extruder_id == 0);
            body += move.delta_extruder;
        } else if (move.extrusion_role == erIroning) {
            REQUIRE(move.extruder_id == 1);
            ironing += move.delta_extruder;
        }
    }
    CHECK(body > 0.);
    CHECK(ironing > 0.);
}

TEST_CASE("Mixed interface ironing cannot replay a claimed predecessor at a different tool",
          "[FlushReceiver][Integration][TreeReceiver][TreeReceiverV1B][Eligibility]")
{
    auto config = dependent_tree_config("tree_strong");
    config.set_deserialize_strict("support_interface_filament", "2");
    config.set_deserialize_strict("ironing_support_layer", "1");
    config.set_deserialize_strict("support_interface_not_for_body", "0");
    ReceiverPrintFixture fixture(config);
    std::size_t rejected_dependencies = 0;
    for (const LayerTools& layer : fixture.print.tool_ordering()) {
        const auto& plan = layer.wiping_extrusions().flush_receiver_plan();
        rejected_dependencies += plan.qualification_audit.count(FlushReceiver::QualificationReason::TreeMixedIroning);
        for (const auto& transition : plan.transitions)
            for (const auto& receiver : transition.receivers)
                if (!receiver.tree_predecessors.empty()) {
                    // Only a single native support pass (body and interface
                    // use the same original tool) can retain this protocol.
                    CHECK(receiver.original_extruder == 1);
                }
    }
    REQUIRE(rejected_dependencies > 0);
    const Budget budget = check_budget(fixture.print);
    ExportedGCode output;
    CHECK_NOTHROW(output.run(fixture.print));
    CHECK(output.receiver_markers() == budget.receivers);
    CHECK(output.external_mm3() + .001 * budget.transitions >= budget.external);
}


TEST_CASE("Regional tree windows preserve native interfaces on unrelated islands",
          "[FlushReceiver][Integration][TreeReceiver][TreeRegionalWindow]")
{
    auto config = dependent_tree_config("tree_hybrid");
    ReceiverPrintFixture fixture(config, true, true, false, true, true);
    use_legacy_tree_receipt_fallback(fixture.print);
    const Budget budget = check_budget(fixture.print);
    REQUIRE(tree_reservations(fixture.print).second > 0.);
    std::size_t formerly_global_rejected = 0;
    for (const LayerTools& layer : fixture.print.tool_ordering()) {
        for (const auto& transition : layer.wiping_extrusions().flush_receiver_plan().transitions) {
            for (const auto& receiver : transition.receivers) {
                if (receiver.support_source != FlushReceiver::SupportReceiverSource::TreeInterior &&
                    receiver.support_source != FlushReceiver::SupportReceiverSource::TreeProgram) continue;
                const auto& window = receiver.tree_protection_window;
                CHECK(window.source_generation == receiver.source_generation);
                CHECK(window.geometry_fingerprint != 0);
                CHECK(FlushReceiver::validate_tree_protection_reservation(fixture.print, layer, receiver, transition.new_filament_id));
                const auto original = std::find(layer.extruders.begin(), layer.extruders.end(), receiver.original_extruder);
                const auto incoming = std::find(layer.extruders.begin(), layer.extruders.end(), transition.new_filament_id);
                REQUIRE(original != layer.extruders.end());
                REQUIRE(incoming != layer.extruders.end());
                const bool has_interface = std::any_of(receiver.support_layer->support_fills.entities.begin(),
                    receiver.support_layer->support_fills.entities.end(), [](const ExtrusionEntity* entity) {
                        return entity != nullptr && entity->role() == erSupportMaterialInterface;
                    });
                // Both automatic support roles use the original body tool in
                // this fixture. The old layer-wide cutoff rejected this incoming
                // position solely because the OTHER native island has a roof.
                if (window.region_scoped && has_interface && original < incoming)
                    ++formerly_global_rejected;
            }
        }
    }
    REQUIRE(formerly_global_rejected > 0);
    const auto geometry = tree_geometry_signature(fixture.print);
    ExportedGCode received;
    received.run(fixture.print);
    CHECK(received.receiver_markers() == budget.receivers);
    CHECK(received.external_mm3() + .001 * budget.transitions >= budget.external);
    CHECK(received.text.find("; flush_receiver_qualification = ") != std::string::npos);
    CHECK(received.text.find("; flush_receiver_qualification = tree_cooling_obligation ") != std::string::npos);
    CHECK(received.result.flush_receiver_diagnostics.empty());
    // A separate export must reconstruct all window start states and wall
    // receipts. Completion in one export cannot authorize the next export.
    ExportedGCode repeated;
    repeated.run(fixture.print);
    CHECK(repeated.receiver_markers() == received.receiver_markers());
    ReceiverPrintFixture baseline_fixture(config, true, true, false, true, true);
    CHECK(tree_geometry_signature(baseline_fixture.print) == geometry);
    CHECK(frozen_tools(baseline_fixture.print) == frozen_tools(fixture.print));
    ExportedGCode baseline;
    for (const PrintObject* object : baseline_fixture.print.objects())
        for (SupportLayer* layer : object->support_layers())
            layer->tree_receiver_metadata.reset();
    baseline.run(baseline_fixture.print);
    CHECK(exported_tools(baseline.text) == exported_tools(received.text));
    CHECK(baseline.external_mm3() - received.external_mm3() == Approx(budget.credit).margin(0.5));
    CHECK(sum_volumes(baseline.result.print_statistics.support_volumes_per_extruder) ==
          Approx(sum_volumes(received.result.print_statistics.support_volumes_per_extruder)).margin(0.2));
    CHECK(sum_volumes(baseline.result.print_statistics.model_volumes_per_extruder) ==
          Approx(sum_volumes(received.result.print_statistics.model_volumes_per_extruder)).margin(0.2));
    std::cout << "[TREE_REGIONAL_WINDOW_AB] previously_blocked_groups=" << formerly_global_rejected
              << " credit_mm3=" << budget.credit
              << " saved_external_mm3=" << baseline.external_mm3() - received.external_mm3() << '\n';
}

TEST_CASE("Forged regional tree windows refund before any irreversible output",
          "[FlushReceiver][Integration][TreeReceiver][TreeRegionalWindow][Lifecycle]")
{
    const int damage = GENERATE(0, 1, 2);
    ReceiverPrintFixture fixture(dependent_tree_config("tree_hybrid"), true, true, false, true, true);
    use_legacy_tree_receipt_fallback(fixture.print);
    REQUIRE(tree_reservations(fixture.print).second > 0.);
    std::size_t damaged = 0;
    for (const LayerTools& layer : fixture.print.tool_ordering()) {
        auto& plan = const_cast<FlushReceiver::LayerPlan&>(layer.wiping_extrusions().flush_receiver_plan());
        for (auto& transition : plan.transitions)
            for (auto& receiver : transition.receivers) {
                if (receiver.support_source != FlushReceiver::SupportReceiverSource::TreeInterior &&
                    receiver.support_source != FlushReceiver::SupportReceiverSource::TreeProgram) continue;
                auto& window = receiver.tree_protection_window;
                if (damage == 0) ++window.geometry_fingerprint;
                if (damage == 1) ++window.source_generation;
                if (damage == 2) ++window.region_index;
                ++damaged;
            }
    }
    REQUIRE(damaged > 0);
    ExportedGCode fallback;
    fallback.run(fixture.print);
    CHECK(fallback.receiver_markers() == 0);
    CHECK(fallback.external_mm3() + .001 * check_budget(fixture.print).transitions >= check_budget(fixture.print).required);
    CHECK(fallback.text.find("; TREE_PREDECESSOR_COMPLETE ") == std::string::npos);
}

namespace {
DynamicPrintConfig joint_density_config()
{
    auto config = receiver_config();
    config.set_deserialize_strict("sparse_infill_density", "20%");
    config.set_deserialize_strict("sparse_infill_density", "5%");
    config.set_deserialize_strict("minimum_skeleton_infill_density", "5%");
    config.set_deserialize_strict("locked_skeleton_infill_pattern", "grid");
    config.set_deserialize_strict("skin_infill_depth", "0.8");
    config.set_deserialize_strict("support_base_pattern_spacing", "5");
    config.set_deserialize_strict("flush_volumes_matrix", "0,5.1,5.1,0");
    return config;
}

std::string ordinary_support_geometry(const Print& print)
{
    std::ostringstream signature;
    signature << std::setprecision(17);
    for (const PrintObject* object : print.objects())
        for (const SupportLayer* layer : object->support_layers()) {
            signature << layer->print_z << ',' << layer->height << ':';
            for (std::size_t index = 0; index < layer->support_fills.size(); ++index) {
                const ExtrusionEntity* entity = layer->support_fills.entities[index];
                signature << int(layer->support_fills.support_flush_source(index)) << ','
                          << entity->total_volume() << ';';
                Polylines lines;
                entity->collect_polylines(lines);
                for (const Polyline& line : lines) {
                    for (const Point& point : line.points)
                        signature << point.x() << ',' << point.y() << '/';
                    signature << '|';
                }
            }
        }
    return signature.str();
}

double generated_skeleton_volume(const Print& print)
{
    double result = 0.;
    for (const PrintObject* object : print.objects())
        for (const Layer* layer : object->layers())
            for (const LayerRegion* region : layer->regions())
                for (const ExtrusionEntity* entity : region->fills.entities)
                    if (entity->role() == erInternalInfill)
                        result += entity->total_volume();
    return result;
}
}

TEST_CASE("Joint density grows real model paths while preserving native ordinary support",
          "[FlushReceiver][Integration][JointDensity]")
{
    auto config = joint_density_config();
    ReceiverPrintFixture fixture(config);
    REQUIRE(FillTower::model_density_mode_enabled(fixture.print));
    const auto density = FillTower::plan_model_density(fixture.print, fixture.print.tool_ordering());
    INFO("joint requested density=" << density.max_requested_density << " targets=" << density.target_transitions);
    REQUIRE(density.target_transitions > 0);
    auto native_config = config;
    native_config.set_deserialize_strict("flush_volumes_matrix", "0,0,0,0");
    ReceiverPrintFixture support_only(native_config);
    CHECK(ordinary_support_geometry(fixture.print) == ordinary_support_geometry(support_only.print));
    auto fixed_model_config = config;
    fixed_model_config.set_deserialize_strict("flush_volumes_matrix", "0,0,0,0");
    ReceiverPrintFixture fixed_model(fixed_model_config);
    CHECK(generated_skeleton_volume(fixture.print) > generated_skeleton_volume(fixed_model.print) + 1e-4);
    std::size_t overrides = 0;
    for (const PrintObject* object : fixture.print.objects())
        for (const Layer* layer : object->layers())
            for (const LayerRegion* region : layer->regions())
                for (const Surface& surface : region->fill_surfaces.surfaces)
                    if (const float* value = fixture.print.layer_filament_wipe_packing_sparse_infill_density(*region, surface)) {
                        CHECK(surface.surface_type == stInternal);
                        CHECK(*value >= 5.f);
                        CHECK(*value <= 90.f);
                        ++overrides;
                    }
    REQUIRE(overrides > 0);
    const Budget budget = check_budget(fixture.print);
    REQUIRE(budget.support > 0.);
    REQUIRE(budget.skeleton > 0.);
    ExportedGCode output;
    output.run(fixture.print);
    CHECK(output.receiver_markers() == budget.receivers);
    CHECK(output.external_mm3() + .001 * budget.transitions >= budget.external);
    CHECK(sum_volumes(output.result.print_statistics.support_receiver_volumes_per_extruder) +
          sum_volumes(output.result.print_statistics.skeleton_receiver_volumes_per_extruder) ==
          Approx(budget.receiver_print).margin(0.25));
    fixture.print.process();
    const Budget repeated = check_budget(fixture.print);
    CHECK(repeated.credit == Approx(budget.credit).margin(1e-6));
    ExportedGCode again;
    again.run(fixture.print);
    CHECK(executable_gcode_lines(again.text) == executable_gcode_lines(output.text));
}

TEST_CASE("Joint forecast does not publish imaginary paths or consume real reservations",
          "[FlushReceiver][Integration][JointDensity]")
{
    ReceiverPrintFixture fixture(joint_density_config());
    const Budget before = check_budget(fixture.print);
    const auto contexts = FlushReceiver::density_planning_layers(fixture.print, fixture.print.tool_ordering());
    REQUIRE_FALSE(contexts.empty());
    bool saw_support = false, saw_model = false;
    for (const auto& context : contexts) {
        LockedZagSkeletonGroupsByRegion groups;
        for (const Layer* layer : context.model_layers()) {
            LockedZagSkeletonSimulation simulation(*layer, false);
            const auto predicted = simulation.simulate_groups(90.f);
            groups.insert(predicted.begin(), predicted.end());
        }
        const auto first = context.evaluate(groups);
        const auto second = context.evaluate(groups);
        REQUIRE(first.transitions.size() == second.transitions.size());
        std::set<FlushReceiver::ReceiverKey> claims;
        for (std::size_t i = 0; i < first.transitions.size(); ++i) {
            const auto& transition = first.transitions[i];
            CHECK(transition.internal_credit_mm3 == Approx(second.transitions[i].internal_credit_mm3).margin(1e-7));
            CHECK(transition.external_mm3 >= transition.external_min_mm3);
            for (const auto& receiver : transition.receivers) {
                CHECK(claims.insert(receiver.key()).second);
                if (receiver.kind == FlushReceiver::ReceiverKind::SupportBody) {
                    saw_support = true;
                    REQUIRE(receiver.entity != nullptr);
                    CHECK(receiver.support_source == FlushReceiver::SupportReceiverSource::Ordinary);
                } else {
                    saw_model = true;
                    CHECK(receiver.entity == nullptr); // Prediction is deliberately non-executable.
                }
            }
        }
    }
    CHECK(saw_support);
    CHECK(saw_model);
    const Budget after = check_budget(fixture.print);
    CHECK(after.credit == Approx(before.credit).margin(1e-7));
    CHECK(after.receivers == before.receivers);
}

TEST_CASE("Selected skeleton density remains independent of support permission and requires no tower",
          "[FlushReceiver][Integration][JointDensity][Automatic]")
{
    const bool tower = GENERATE(false, true);
    auto config = joint_density_config();
    config.set_deserialize_strict("enable_prime_tower", tower ? "1" : "0");
    config.set_deserialize_strict("flush_into_support", "0");
    config.set_deserialize_strict("flush_into_skeleton", "1");
    ReceiverPrintFixture fixture(config, true, !tower);
    CHECK(FillTower::model_density_mode_enabled(fixture.print) == !tower);
    const auto density = FillTower::plan_model_density(fixture.print, fixture.print.tool_ordering());
    if (tower)
        CHECK(density.sparse_infill_densities.empty());
    else
        CHECK(density.target_transitions > 0);
}

TEST_CASE("Support permission edits replan density and preserve native support geometry",
          "[FlushReceiver][Integration][JointDensity]")
{
    auto config = joint_density_config();
    ReceiverPrintFixture fixture(config);
    const std::string support_geometry = ordinary_support_geometry(fixture.print);
    config.set_deserialize_strict("flush_into_support", "0");
    fixture.print.apply(fixture.model, config);
    fixture.print.process();
    CHECK(FillTower::model_density_mode_enabled(fixture.print));
    ReceiverPrintFixture clean(config);
    CHECK(ordinary_support_geometry(fixture.print) == support_geometry);
    CHECK(generated_skeleton_volume(fixture.print) == Approx(generated_skeleton_volume(clean.print)).margin(1e-6));
    const Budget increment = check_budget(fixture.print);
    const Budget fresh = check_budget(clean.print);
    CHECK(increment.credit == Approx(fresh.credit).margin(1e-6));
}

TEST_CASE("Joint density avoids unnecessary growth for covered or unachievable targets",
          "[FlushReceiver][Integration][JointDensity]")
{
    const bool unachievable = GENERATE(false, true);
    auto config = joint_density_config();
    config.set_deserialize_strict("flush_volumes_matrix", unachievable ? "0,5000,5000,0" : "0,0.1,0.1,0");
    ReceiverPrintFixture fixture(config);
    auto fixed = config;
    fixed.set_deserialize_strict("flush_volumes_matrix", "0,0,0,0");
    ReceiverPrintFixture fixed_fixture(fixed);
    CHECK(generated_skeleton_volume(fixture.print) == Approx(generated_skeleton_volume(fixed_fixture.print)).margin(1e-6));
    for (const PrintObject* object : fixture.print.objects())
        for (const Layer* layer : object->layers())
            for (const LayerRegion* region : layer->regions())
                for (const Surface& surface : region->fill_surfaces.surfaces)
                    CHECK(fixture.print.layer_filament_wipe_packing_sparse_infill_density(*region, surface) == nullptr);
    check_budget(fixture.print);
}

TEST_CASE("Joint density incremental demand changes match a fresh slice",
          "[FlushReceiver][Integration][JointDensity]")
{
    auto config = joint_density_config();
    ReceiverPrintFixture fixture(config);
    const std::string support_geometry = ordinary_support_geometry(fixture.print);
    config.set_deserialize_strict("flush_volumes_matrix", "0,9,9,0");
    fixture.print.apply(fixture.model, config);
    fixture.print.process();
    ReceiverPrintFixture fresh(config);
    CHECK(ordinary_support_geometry(fixture.print) == support_geometry);
    CHECK(generated_skeleton_volume(fixture.print) == Approx(generated_skeleton_volume(fresh.print)).margin(1e-5));
    const Budget incremental_budget = check_budget(fixture.print);
    const Budget fresh_budget = check_budget(fresh.print);
    CHECK(incremental_budget.credit == Approx(fresh_budget.credit).margin(1e-6));
    ExportedGCode output;
    output.run(fixture.print);
    CHECK(output.external_mm3() + .001 * incremental_budget.transitions >= incremental_budget.external);
}

TEST_CASE("Joint density shares prototype simulation but preserves every printed instance",
          "[FlushReceiver][Integration][JointDensity][SharedPrototype]")
{
    auto config = joint_density_config();
    // Enough demand consumes the real support of every shared prototype copy.
    // Observing a pointer on an unused source would not prove instance accounting.
    config.set_deserialize_strict("flush_volumes_matrix", "0,20,20,0");
    ReceiverPrintFixture fixture(config);
    ModelObject* original = fixture.model.objects.front();
    // add_object(other) inserts an object-level extruder=1 when it is absent.
    // The fixture originally sets only its volume extruder; native sharing
    // requires identical object-level option presence as well as equal values.
    // Set the same harmless resolved material on the source BEFORE cloning.
    original->config.set_key_value("extruder", new ConfigOptionInt(1));
    ModelObject* clone = fixture.model.add_object(*original);
    clone->name = "receiver-shared-prototype";
    clone->clear_instances();
    clone->add_instance()->set_offset(Vec3d(70., 80., 0.));
    REQUIRE(clone->volumes.size() == original->volumes.size());
    for (std::size_t index = 0; index < original->volumes.size(); ++index)
        REQUIRE(clone->volumes[index]->mesh_ptr().get() == original->volumes[index]->mesh_ptr().get());

    // A fresh backend selects sharing from actual frontend mesh identity, not
    // from the fixture's already generated paths or merely equal mesh shapes.
    Print shared;
    shared.apply(fixture.model, config);
    shared.set_status_silent();
    shared.process();
    REQUIRE(std::any_of(shared.objects().begin(), shared.objects().end(),
        [](const PrintObject* object) { return object->get_shared_support_object() != nullptr; }));
    REQUIRE(FillTower::model_density_mode_enabled(shared));
    const Budget budget = check_budget(shared);
    std::ostringstream sharing_evidence;
    for (std::size_t object_id = 0; object_id < shared.objects().size(); ++object_id) {
        const PrintObject* object = shared.objects()[object_id];
        std::size_t reserved_instances = 0;
        for (const auto& instance : budget.support_instances)
            reserved_instances += instance.first == object_id;
        sharing_evidence << " object=" << object_id << " follower=" << (object->get_shared_support_object() != nullptr)
                         << " copies=" << object->instances().size() << " support_reserved_copies=" << reserved_instances
                         << " support_layers=" << object->support_layers().size();
        if (!object->support_layers().empty())
            sharing_evidence << " layer_owner_is_object=" << (object->support_layers().front()->object() == object)
                             << " layer_owner_is_representative=" <<
                (object->support_layers().front()->object() == object->get_shared_support_object());
    }
    INFO("Native sharing and final support claims:" << sharing_evidence.str());
    REQUIRE(budget.support > 0.);
    REQUIRE(budget.support_instances.size() >= 3);

    const auto contexts = FlushReceiver::density_planning_layers(shared, shared.tool_ordering());
    REQUIRE_FALSE(contexts.empty());
    bool saw_model = false;
    for (const auto& context : contexts) {
        const auto layers = context.model_layers();
        const auto regions = context.model_regions();
        CHECK(std::set<const Layer*>(layers.begin(), layers.end()).size() == layers.size());
        CHECK(std::set<const LayerRegion*>(regions.begin(), regions.end()).size() == regions.size());
        LockedZagSkeletonGroupsByRegion groups;
        for (const Layer* layer : layers) {
            LockedZagSkeletonSimulation simulation(*layer, false);
            auto layer_groups = simulation.simulate_groups(90.f);
            for (auto& entry : layer_groups)
                groups[entry.first].insert(groups[entry.first].end(), entry.second.begin(), entry.second.end());
        }
        const auto predicted = context.evaluate(groups);
        std::set<FlushReceiver::ReceiverKey> predicted_claims;
        for (const auto& transition : predicted.transitions)
            for (const auto& receiver : transition.receivers) {
                CHECK(predicted_claims.insert(receiver.key()).second);
                if (receiver.kind == FlushReceiver::ReceiverKind::Skeleton) {
                    saw_model = true;
                    CHECK(receiver.entity == nullptr);
                }
            }

        // Current paths must give the same credit as the authoritative ledger.
        // Aliased entity pointers still have separate object/instance claim keys.
        const auto native = context.evaluate_current_model();
        const auto& actual = shared.tool_ordering().tools_for_layer(context.print_z())
            .wiping_extrusions().flush_receiver_plan();
        REQUIRE(native.transitions.size() == actual.transitions.size());
        for (std::size_t index = 0; index < native.transitions.size(); ++index) {
            CHECK(native.transitions[index].internal_credit_mm3 ==
                  Approx(actual.transitions[index].internal_credit_mm3).margin(1e-6));
            CHECK(native.transitions[index].receivers.size() == actual.transitions[index].receivers.size());
        }
    }
    REQUIRE(saw_model);
    ExportedGCode received;
    received.run(shared);
    CHECK(received.receiver_markers() == budget.receivers);
    const auto& received_stats = received.result.print_statistics;
    const double purpose = sum_volumes(received_stats.support_receiver_volumes_per_extruder) +
        sum_volumes(received_stats.skeleton_receiver_volumes_per_extruder);
    CHECK(purpose == Approx(budget.receiver_print).margin(0.35));
    CHECK(received.external_mm3() + .001 * budget.transitions >= budget.external);
    CHECK(received.external_mm3() + purpose >= budget.required - 1e-5);

    // Test-owned refund leaves geometry and tools unchanged. Comparing native
    // totals against the received export detects lost or duplicate shared paths.
    for (const LayerTools& layer : shared.tool_ordering()) {
        auto& plan = const_cast<FlushReceiver::LayerPlan&>(layer.wiping_extrusions().flush_receiver_plan());
        for (auto& transition : plan.transitions) {
            transition.receivers.clear();
            transition.internal_credit_mm3 = 0.;
            transition.external_mm3 = std::max(transition.required_mm3, transition.external_min_mm3);
        }
    }
    ExportedGCode refunded;
    refunded.run(shared);
    CHECK(refunded.receiver_markers() == 0);
    CHECK(refunded.external_mm3() + .001 * budget.transitions >= budget.required);
    CHECK(refunded.external_mm3() - received.external_mm3() == Approx(budget.credit).margin(0.5));
    CHECK(sum_volumes(refunded.result.print_statistics.support_volumes_per_extruder) ==
          Approx(sum_volumes(received_stats.support_volumes_per_extruder)).margin(0.2));
    CHECK(sum_volumes(refunded.result.print_statistics.model_volumes_per_extruder) ==
          Approx(sum_volumes(received_stats.model_volumes_per_extruder)).margin(0.2));
}

TEST_CASE("Joint forecast ignores foreign regions and invalid complete-group metrics",
          "[FlushReceiver][Integration][JointDensity][InvalidPrediction]")
{
    ReceiverPrintFixture fixture(joint_density_config());
    ReceiverPrintFixture foreign(joint_density_config());
    REQUIRE_FALSE(foreign.print.objects().front()->layers().empty());
    const LayerRegion* foreign_region = foreign.print.objects().front()->layers().front()->regions().front();
    const Budget before = check_budget(fixture.print);
    const auto contexts = FlushReceiver::density_planning_layers(fixture.print, fixture.print.tool_ordering());
    REQUIRE_FALSE(contexts.empty());
    bool checked_authorized_region = false;
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double infinity = std::numeric_limits<double>::infinity();
    for (const auto& context : contexts) {
        const auto regions = context.model_regions();
        REQUIRE(std::find(regions.begin(), regions.end(), foreign_region) == regions.end());
        LockedZagSkeletonGroupsByRegion invalid;
        invalid[nullptr].push_back({1e6, 1e6, 8});
        invalid[foreign_region].push_back({1e6, 1e6, 8});
        for (const LayerRegion* region : regions) {
            checked_authorized_region = true;
            invalid[region] = {{nan, 1e6}, {1e6, nan}, {infinity, 1e6}, {1e6, infinity},
                               {0., 1e6}, {1e6, 0.}, {-1., 1e6}, {1e6, -1.}};
        }
        const auto support_only = context.evaluate({});
        const auto ignored = context.evaluate(invalid);
        REQUIRE(ignored.transitions.size() == support_only.transitions.size());
        for (std::size_t index = 0; index < ignored.transitions.size(); ++index) {
            const auto& actual = ignored.transitions[index];
            const auto& expected = support_only.transitions[index];
            CHECK(actual.internal_credit_mm3 == Approx(expected.internal_credit_mm3).margin(1e-7));
            CHECK(actual.external_mm3 == Approx(expected.external_mm3).margin(1e-7));
            CHECK(actual.receivers.size() == expected.receivers.size());
            CHECK(actual.skeleton_credit_mm3() == 0.);
            for (const auto& receiver : actual.receivers) {
                CHECK(receiver.kind == FlushReceiver::ReceiverKind::SupportBody);
                CHECK(receiver.entity != nullptr);
            }
        }
    }
    REQUIRE(checked_authorized_region);
    const Budget after = check_budget(fixture.print);
    CHECK(after.credit == Approx(before.credit).margin(1e-7));
    CHECK(after.receivers == before.receivers);
}


TEST_CASE("Joint density retains stable prediction evidence through final paths and incremental reset",
          "[FlushReceiver][Integration][JointStages]")
{
    auto config = joint_density_config();
    ReceiverPrintFixture fixture(config);
    REQUIRE(FillTower::model_density_mode_enabled(fixture.print));
    const auto targets = fixture.print.flush_receiver_density_targets();
    REQUIRE_FALSE(targets.empty());
    std::set<FlushReceiver::DensityEventKey> identities;
    std::size_t selected = 0, growth = 0;
    for (const auto& target : targets) {
        REQUIRE(identities.insert(target.key).second);
        const FlushReceiver::TransitionPlan* actual = nullptr;
        for (const LayerTools& tools : fixture.print.tool_ordering())
            for (const auto& transition : tools.wiping_extrusions().flush_receiver_plan().transitions)
                if (FlushReceiver::make_density_event_key(transition.print_z,
                        transition.old_filament_id, transition.new_filament_id, transition.occurrence) == target.key)
                    actual = &transition;
        REQUIRE(actual != nullptr);
        CHECK(target.actual_matched);
        CHECK(target.actual_credit_mm3 == Approx(actual->internal_credit_mm3).margin(1e-7));
        CHECK(target.actual_external_mm3 == Approx(actual->external_mm3).margin(1e-7));
        CHECK(target.actual_covered == (actual->remaining_credit_mm3() == 0.));
        CHECK(target.actual_support_credit_mm3 == Approx(actual->support_credit_mm3()).margin(1e-7));
        CHECK(target.actual_model_credit_mm3 == Approx(actual->skeleton_credit_mm3()).margin(1e-7));
        CHECK(target.predicted_credit_mm3 <= target.expected_required_mm3 - target.expected_floor_mm3 + 1e-5);
        selected += target.selected_target;
        growth += target.targeted_for_growth;
    }
    REQUIRE(selected > 0);
    REQUIRE(growth > 0);
    const std::string support_before = ordinary_support_geometry(fixture.print);
    config.set_deserialize_strict("flush_into_support", "1");
    fixture.print.apply(fixture.model, config);
    fixture.print.process();
    CHECK(ordinary_support_geometry(fixture.print) == support_before);
    REQUIRE_FALSE(fixture.print.flush_receiver_density_targets().empty());
    ExportedGCode output;
    output.run(fixture.print); // Permitted capacity decides the route.
    const auto budget = check_budget(fixture.print);
    CHECK(output.receiver_markers() == budget.receivers);
    CHECK(output.external_mm3() + .001 * budget.transitions >= budget.external);
    config.set_deserialize_strict("exclude_object", "1");
    fixture.print.apply(fixture.model, config);
    fixture.print.process();
    CHECK(fixture.print.flush_receiver_density_targets().empty());
    CHECK(ordinary_support_geometry(fixture.print) == support_before);
}


TEST_CASE("Receiver lifecycle rejects duplicate or foreign tool loading without publishing a file",
          "[FlushReceiver][Integration][JointStages][AtomicExport]")
{
    const bool foreign = GENERATE(false, true);
    auto config = receiver_config();
    const std::string extra_tool = foreign ? "T[previous_extruder]\n" : "T[next_extruder]\n";
    config.set_deserialize_strict("change_filament_gcode", extra_tool + receiver_change_template);
    ReceiverPrintFixture fixture(config);
    REQUIRE(check_budget(fixture.print).credit > 0.);
    ExportedGCode output;
    const std::string sentinel = "previous complete export\n";
    { std::ofstream prior(output.path.string(), std::ios::binary); prior << sentinel; }
    CHECK_THROWS_AS(fixture.print.export_gcode(output.path.string(), &output.result), SlicingError);
    std::ifstream preserved(output.path.string(), std::ios::binary);
    const std::string actual{std::istreambuf_iterator<char>(preserved), std::istreambuf_iterator<char>()};
    CHECK(actual == sentinel);
    CHECK_FALSE(boost::filesystem::exists(output.path.string() + ".tmp"));
}


namespace {
// All provenance below comes from the real generator. These settings select a
// stable native trunk and a legitimate zero seam. Each assertion below checks
// its explicit admission: native research or strict geometry.
DynamicPrintConfig tree_program_export_config()
{
    auto config = dependent_tree_config("tree_strong");
    config.set_deserialize_strict("seam_gap", "0");
    config.set_deserialize_strict("tree_support_branch_diameter_angle", "0");
    // Vertical native trunks have a spatially Clear cooling proof. The angled
    // fixture legitimately intersects the retained generator cooling domain.
    config.set_deserialize_strict("tree_support_branch_angle", "0");
    config.set_deserialize_strict("raft_first_layer_density", "100%");
    return config;
}

using ProgramMemberIdentity = std::tuple<std::size_t, std::size_t, std::size_t,
    std::size_t, std::size_t, std::size_t, std::uint64_t>;
struct ProgramExpectedMember {
    unsigned tool = 0;
    bool wall = false;
    double credit = 0.;
    bool ordinary = false;
    bool organic = false;
    FlushReceiver::DensityEventKey event;
};
struct ProgramExportExpectation {
    std::map<ProgramMemberIdentity, ProgramExpectedMember> members;
    double required = 0., external = 0., credit = 0., program_credit = 0.;
    std::size_t transitions = 0, groups = 0, programs = 0, walls = 0, credited_walls = 0;
};

ProgramExportExpectation program_export_expectation(const Print& print)
{
    ProgramExportExpectation result;
    std::map<std::tuple<std::uint32_t, int, int>, std::size_t> native_reasons;
    std::size_t samples = 0;
    for (const PrintObject* object : print.objects())
        for (const SupportLayer* layer : object->support_layers())
            if (layer->tree_receiver_metadata)
                for (const auto& program : layer->tree_receiver_metadata->programs) {
                    ++native_reasons[{std::uint32_t(program.obligations), int(program.cooling_status), program.foundation_result}];
                    if (samples++ < 12) {
                        std::cout << "[TREE_PROGRAM_NATIVE] z=" << layer->print_z << " program=" << program.program_id
                                  << " members=" << program.members.size() << " obligations=" << std::uint32_t(program.obligations)
                                  << " cooling=" << int(program.cooling_status) << " foundation=" << program.foundation_result
                                  << " foundation_proven=" << program.foundation_proven << " roots=";
                        for (const auto& member : program.members)
                            std::cout << member.root_index << ':' << int(member.source) << ',';
                        std::cout << '\n';
                    }
                }
    for (const auto& reason : native_reasons)
        std::cout << "[TREE_PROGRAM_NATIVE_SUMMARY] obligations=" << std::get<0>(reason.first)
                  << " cooling=" << std::get<1>(reason.first) << " foundation=" << std::get<2>(reason.first)
                  << " programs=" << reason.second << '\n';
    std::set<FlushReceiver::ReceiverKey> physical;
    for (const auto& tools : print.tool_ordering())
        for (const auto& transition : tools.wiping_extrusions().flush_receiver_plan().transitions) {
            ++result.transitions;
            result.required += transition.required_mm3;
            result.external += transition.external_mm3;
            result.credit += transition.internal_credit_mm3;
            CHECK(transition.external_mm3 + transition.internal_credit_mm3 ==
                  Approx(transition.required_mm3).margin(1e-6));
            for (const auto& receiver : transition.receivers) {
                ++result.groups;
                for (const auto& key : receiver.physical_keys())
                    REQUIRE(physical.insert(key).second);
                if (!FlushReceiver::is_support_program_source(receiver.support_source)) continue;
                const bool ordinary = receiver.support_source == FlushReceiver::SupportReceiverSource::OrdinaryShellProgram;
                const bool organic = receiver.support_source == FlushReceiver::SupportReceiverSource::OrganicShellProgram;
                ++result.programs;
                result.program_credit += receiver.credit_mm3;
                REQUIRE_FALSE(receiver.support_members.empty());
                REQUIRE(receiver.support_layer != nullptr);
                // The execution protocol is common, while each producer must
                // independently prove its complete native source program.
                struct SourceMember {
                    std::size_t root_index;
                    const ExtrusionEntity* entity;
                    std::uint64_t fingerprint;
                    SupportFlushPathSource source;
                };
                std::vector<SourceMember> native_members;
                if (organic) {
                    const auto* native = FlushReceiver::organic_support_program(*receiver.support_layer,
                        receiver.support_program_id, receiver.source_generation);
                    REQUIRE(native != nullptr);
                    REQUIRE(FlushReceiver::validate_organic_support_reservation(print, tools, receiver,
                        transition.new_filament_id));
                    for (const auto& member : native->members) {
                        CHECK(member.source == SupportFlushPathSource::OrganicContour);
                        native_members.push_back({member.root_index, member.entity, member.geometry_fingerprint, member.source});
                    }
                } else if (ordinary) {
                    const auto* native = FlushReceiver::ordinary_support_program(*receiver.support_layer,
                        receiver.support_program_id, receiver.source_generation);
                    REQUIRE(native != nullptr);
                    REQUIRE(FlushReceiver::validate_ordinary_support_reservation(print, tools, receiver,
                        transition.new_filament_id));
                    REQUIRE(FlushReceiver::validate_ordinary_support_program(*receiver.object,
                        *receiver.support_layer, receiver.support_program_id, receiver.source_generation,
                        receiver.support_program_fingerprint));
                    for (const auto& member : native->members) {
                        CHECK(member.source == SupportFlushPathSource::BodyShell);
                        native_members.push_back({member.root_index, member.entity, member.geometry_fingerprint, member.source});
                    }
                } else {
                    const auto* native = FlushReceiver::tree_receiver_program(*receiver.support_layer,
                        receiver.support_program_id, receiver.source_generation);
                    REQUIRE(native != nullptr);
                    CHECK(native->foundation_proven);
                    CHECK(native->obligations == TreeReceiverRejection::None);
                    CHECK(FlushReceiver::tree_program_effective_rejections(*native) == TreeReceiverRejection::None);
                    if (native->admission == TreeProgramAdmission::StrictGeometry)
                        CHECK(native->cooling_status == TreeReceiverCoolingStatus::Clear);
                    else {
                        CHECK(tree_program_uses_native_receipt(native->admission));
                        REQUIRE(receiver.support_layer->tree_receiver_metadata != nullptr);
                        // Effective research admission never claims thermal Clear.
                        if (native->cooling_status != TreeReceiverCoolingStatus::Clear)
                            CHECK(tree_receiver_has_rejection(native->raw_obligations,
                                TreeReceiverRejection::CoolingObligation));
                    }
                    REQUIRE(FlushReceiver::validate_tree_receiver_program(*receiver.object,
                        *receiver.support_layer, receiver.support_program_id, receiver.source_generation,
                        receiver.support_program_fingerprint));
                    for (const auto& member : native->members)
                        native_members.push_back({member.root_index, member.entity, member.geometry_fingerprint, member.source});
                }
                REQUIRE(receiver.support_member_begin + receiver.support_members.size() <= native_members.size());
                double nominal = 0., assigned = 0.;
                for (std::size_t index = 0; index < receiver.support_members.size(); ++index) {
                    const auto& member = receiver.support_members[index];
                    CHECK(member.entity == native_members[receiver.support_member_begin + index].entity);
                    CHECK(member.root_index == native_members[receiver.support_member_begin + index].root_index);
                    CHECK(member.geometry_fingerprint == native_members[receiver.support_member_begin + index].fingerprint);
                    CHECK(member.expected_print_mm3 > 0.);
                    CHECK(member.available_credit_mm3 >= 0.);
                    CHECK(member.credit_mm3 <= member.available_credit_mm3 + 1e-6);
                    // BodyShell proves an entire contour/fill cohort; it is not
                    // a separate claim that each root contains only wall paths.
                    CHECK(member.is_wall == (!ordinary && native_members[receiver.support_member_begin + index].source == SupportFlushPathSource::TreeBranchShell));
                    nominal += member.expected_print_mm3;
                    assigned += member.credit_mm3;
                    result.walls += member.is_wall;
                    result.credited_walls += member.is_wall && member.credit_mm3 > 0.;
                    const ProgramMemberIdentity key{receiver.object_id, receiver.instance_id, receiver.source_layer_id,
                        receiver.support_program_id, receiver.support_member_begin + index, member.root_index, receiver.source_generation};
                    REQUIRE(result.members.emplace(key,
                        ProgramExpectedMember{transition.new_filament_id, member.is_wall, member.credit_mm3, ordinary, organic,
                            FlushReceiver::make_density_event_key(transition.print_z, transition.old_filament_id,
                                transition.new_filament_id, transition.occurrence)}).second);
                }
                CHECK(nominal == Approx(receiver.expected_print_mm3).margin(1e-6));
                CHECK(assigned == Approx(receiver.credit_mm3).margin(1e-6));
            }
        }
    return result;
}

std::map<std::string, std::string> program_comment_fields(const std::string& line)
{
    std::map<std::string, std::string> fields;
    std::istringstream input(line);
    std::string word;
    while (input >> word) {
        const auto equals = word.find('=');
        if (equals != std::string::npos) fields.emplace(word.substr(0, equals), word.substr(equals + 1));
    }
    return fields;
}

// Integrate the FINAL exported commands, independently of the production proof
// parser and receipt values. Recovery pays outstanding debt even across marker
// boundaries. Only XY-depositing Support paths count as program member output.
bool check_tree_program_export(const ExportedGCode& output, const ProgramExportExpectation& expected,
    bool assert_event_binding = true)
{
    bool relative_xy = false, relative_e = false, in_flush = false, in_receiver = false;
    double x = 0., y = 0., e_position = 0., debt = 0.;
    double external = 0., internal = 0., member_motion = 0.;
    unsigned tool = std::numeric_limits<unsigned>::max();
    std::string type;
    std::set<ProgramMemberIdentity> completed;
    using ProgramOwner = std::tuple<std::size_t, std::size_t, std::size_t, std::size_t, std::uint64_t>;
    std::map<ProgramOwner, std::size_t> next_member;
    std::size_t events = 0, event_tools = 0;
    bool event_active = false, event_windows_match = true;
    FlushReceiver::DensityEventKey executing_event;
    std::vector<const ProgramExpectedMember*> event_members;
    std::istringstream input(output.text);
    std::string line;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.find("; FLUSH_RECEIVER_EXECUTION ") == 0) {
            // Initial priming belongs to no change event. Keep its modal/debt
            // state, but start event extrusion totals at the real route marker.
            REQUIRE_FALSE(event_active);
            const auto fields = program_comment_fields(line);
            executing_event = {0, unsigned(std::stoul(fields.at("old"))),
                unsigned(std::stoul(fields.at("new"))), std::stoull(fields.at("occurrence"))};
            event_active = true; event_tools = 0; event_members.clear();
            event_windows_match &= tool == executing_event.old_extruder;
            external = internal = member_motion = 0.;
        }
        if (line.find("; FLUSH_START") == 0) { in_flush = true; continue; }
        if (line.find("; FLUSH_END") == 0) { in_flush = false; continue; }
        if (line.find("; FLUSH_RECEIVER_START ") == 0) {
            REQUIRE_FALSE(in_receiver);
            in_receiver = true; member_motion = 0.; continue;
        }
        if (line.find("; FLUSH_RECEIVER_END") == 0) { in_receiver = false; continue; }
        if (line.find(";TYPE:") == 0) type = line.substr(6);
        const bool ordinary_receipt = line.find("; ORDINARY_SUPPORT_PROGRAM_MEMBER_COMPLETE ") == 0;
        const bool organic_receipt = line.find("; ORGANIC_SUPPORT_PROGRAM_MEMBER_COMPLETE ") == 0;
        if (ordinary_receipt || organic_receipt || line.find("; TREE_PROGRAM_MEMBER_COMPLETE ") == 0) {
            REQUIRE(in_receiver);
            const auto values = program_comment_fields(line);
            auto integer = [&](const char* key) { return std::stoull(values.at(key)); };
            const ProgramMemberIdentity identity{integer("object"), integer("instance"), integer("layer"),
                integer("program"), integer("member"), integer("root"), integer("gen")};
            const auto found = expected.members.find(identity);
            REQUIRE(found != expected.members.end());
            REQUIRE(completed.insert(identity).second);
            REQUIRE(event_active);
            event_members.push_back(&found->second);
            CHECK(ordinary_receipt == found->second.ordinary);
            CHECK(organic_receipt == found->second.organic);
            if (ordinary_receipt) CHECK(values.at("source") == "ordinary_shell_cohort");
            if (organic_receipt) CHECK(values.at("source") == "organic_base_cohort");
            const ProgramOwner owner{integer("object"), integer("instance"), integer("layer"),
                integer("program"), integer("gen")};
            CHECK(integer("member") == next_member[owner]++);
            CHECK(integer("tool") == tool);
            CHECK(tool == found->second.tool);
            CHECK(bool(integer("wall")) == found->second.wall);
            CHECK(std::stod(values.at("credit_mm3")) == Approx(found->second.credit).margin(1e-6));
            CHECK(member_motion > 0.);
            CHECK(member_motion + 1e-5 >= found->second.credit);
            CHECK(member_motion == Approx(std::stod(values.at("motion_mm3"))).margin(1e-5));
            member_motion = 0.;
        }
        if (line.find("; FLUSH_RECEIVER_EVENT ") == 0) {
            REQUIRE_FALSE(in_flush);
            REQUIRE_FALSE(in_receiver);
            const auto values = program_comment_fields(line);
            REQUIRE(event_active);
            CHECK(std::stoul(values.at("old")) == executing_event.old_extruder);
            CHECK(std::stoul(values.at("new")) == executing_event.new_extruder);
            CHECK(std::stoull(values.at("occurrence")) == executing_event.occurrence);
            CHECK(event_tools == 1);
            executing_event.print_z = std::stoll(values.at("z_key"));
            for (const auto* member : event_members)
                event_windows_match &= member->event == executing_event;
            event_active = false;
            CHECK(std::stoul(values.at("new")) == tool);
            CHECK(external == Approx(std::stod(values.at("actual_external_mm3"))).margin(1e-5));
            CHECK(internal == Approx(std::stod(values.at("actual_internal_mm3"))).margin(1e-5));
            if (std::stod(values.at("credit_mm3")) > 0.) {
                CHECK(external == 0.);
                CHECK(internal + 1e-5 >= std::stod(values.at("required_mm3")));
            } else CHECK(internal == 0.);
            CHECK(external + 1e-5 >= std::stod(values.at("floor_mm3")));
            ++events; external = internal = 0.;
        }
        std::istringstream words(line.substr(0, line.find(';')));
        std::string command, word;
        words >> command;
        if (command.size() > 1 && command.front() == 'T' &&
            std::all_of(command.begin() + 1, command.end(), [](unsigned char c) { return std::isdigit(c); })) {
            const unsigned incoming = unsigned(std::stoul(command.substr(1)));
            if (event_active) {
                ++event_tools;
                event_windows_match &= tool == executing_event.old_extruder && incoming == executing_event.new_extruder;
            }
            tool = incoming;
        }
        if (command == "M82") relative_e = false;
        if (command == "M83") relative_e = true;
        if (command == "G90" || command == "G91") {
            relative_xy = command == "G91";
            if (output.flavor == gcfMarlinLegacy || output.flavor == gcfMarlinFirmware)
                relative_e = relative_xy;
        }
        if (command != "G0" && command != "G1" && command != "G2" && command != "G3" && command != "G92") continue;
        std::map<char, double> axes;
        while (words >> word)
            if (word.size() > 1 && (word[0] == 'X' || word[0] == 'Y' || word[0] == 'E'))
                axes[word[0]] = std::stod(word.substr(1));
        const bool reset = command == "G92";
        const double previous_x = x, previous_y = y;
        if (axes.count('X')) x = reset || !relative_xy ? axes['X'] : x + axes['X'];
        if (axes.count('Y')) y = reset || !relative_xy ? axes['Y'] : y + axes['Y'];
        if (!axes.count('E')) continue;
        if (reset) { e_position = axes['E']; continue; }
        const double delta = relative_e ? axes['E'] : axes['E'] - e_position;
        e_position = relative_e ? e_position + axes['E'] : axes['E'];
        if (delta < 0.) { debt -= delta; continue; }
        const double deposited = std::max(0., delta - debt) * fixture_filament_area;
        debt = std::max(0., debt - delta);
        if (in_flush) external += deposited;
        if (in_receiver && deposited > 0. && (std::abs(x - previous_x) > 1e-8 || std::abs(y - previous_y) > 1e-8)) {
            CHECK(type == "Support");
            internal += deposited;
            member_motion += deposited;
        }
    }
    CHECK(completed.size() == expected.members.size());
    CHECK(events == expected.transitions);
    CHECK(output.receiver_markers() == expected.groups);
    CHECK_FALSE(event_active);
    if (assert_event_binding) CHECK(event_windows_match);
    return event_windows_match;
}

void refund_all_test_receivers(Print& print)
{
    for (const auto& tools : print.tool_ordering()) {
        auto& plan = const_cast<FlushReceiver::LayerPlan&>(tools.wiping_extrusions().flush_receiver_plan());
        for (auto& transition : plan.transitions) {
            transition.receivers.clear();
            transition.internal_credit_mm3 = 0.;
            transition.external_mm3 = std::max(transition.required_mm3, transition.external_min_mm3);
        }
    }
}
} // namespace


TEST_CASE("Native program completion stays in its reserved event even when the incoming tool repeats",
          "[FlushReceiver][Integration][NativeProgramEventBinding]")
{
    const ProgramMemberIdentity first_id{0, 0, 1, 10, 0, 0, 1};
    const ProgramMemberIdentity later_id{0, 0, 1, 20, 0, 1, 1};
    const FlushReceiver::DensityEventKey first_event{40000, 0, 1, 0};
    const FlushReceiver::DensityEventKey later_event{40000, 0, 1, 1};
    ProgramExportExpectation expected;
    expected.transitions = 3; expected.groups = 2;
    expected.members.emplace(first_id, ProgramExpectedMember{1, false, 1., false, false, first_event});
    expected.members.emplace(later_id, ProgramExpectedMember{1, false, 1., false, false, later_event});
    const auto number = [](double value) { std::ostringstream out; out << std::setprecision(17) << value; return out.str(); };
    const std::string area = number(fixture_filament_area);
    const std::string first_member = "G1 X0 Y0\nG1 X10 Y0 E1\n"
        "; TREE_PROGRAM_MEMBER_COMPLETE object=0 instance=0 layer=1 program=10 member=0 root=0 gen=1 tool=1 wall=0 credit_mm3=1 motion_mm3=" + area + "\n";
    const std::string later_member = "G1 X0 Y10\nG1 X10 Y10 E1\n"
        "; TREE_PROGRAM_MEMBER_COMPLETE object=0 instance=0 layer=1 program=20 member=0 root=1 gen=1 tool=1 wall=0 credit_mm3=1 motion_mm3=" + area + "\n";
    const auto fill_output = [&](ExportedGCode& result, bool swapped) {
        result.flavor = gcfKlipper;
        result.text = "G90\nM83\nT0\n;TYPE:Support\n"
            "; FLUSH_RECEIVER_EXECUTION old=0 new=1 occurrence=0\nT1\n; FLUSH_RECEIVER_START SUPPORT_BODY\n" +
            (swapped ? later_member : first_member) +
            "; FLUSH_RECEIVER_END\n; FLUSH_RECEIVER_EVENT z_key=40000 old=0 new=1 occurrence=0 required_mm3=1 floor_mm3=0 credit_mm3=1 actual_external_mm3=0 actual_internal_mm3=" + area + "\n"
            "; FLUSH_RECEIVER_EXECUTION old=1 new=0 occurrence=0\nT0\n; FLUSH_START\nG1 E1\n; FLUSH_END\n"
            "; FLUSH_RECEIVER_EVENT z_key=40000 old=1 new=0 occurrence=0 required_mm3=1 floor_mm3=0 credit_mm3=0 actual_external_mm3=" + area + " actual_internal_mm3=0\n"
            "; FLUSH_RECEIVER_EXECUTION old=0 new=1 occurrence=1\nT1\n; FLUSH_RECEIVER_START SUPPORT_BODY\n" +
            (swapped ? first_member : later_member) +
            "; FLUSH_RECEIVER_END\n; FLUSH_RECEIVER_EVENT z_key=40000 old=0 new=1 occurrence=1 required_mm3=1 floor_mm3=0 credit_mm3=1 actual_external_mm3=0 actual_internal_mm3=" + area + "\n";
    };
    ExportedGCode correct, swapped;
    fill_output(correct, false);
    fill_output(swapped, true);
    REQUIRE(check_tree_program_export(correct, expected));
    // Every existing E/tool/member/order/completeness guard still runs. Only
    // the new event verdict is returned so this deliberate mismatch is testable.
    CHECK_FALSE(check_tree_program_export(swapped, expected, false));
}

TEST_CASE("Native support wipe recovery preserves member credit in both extrusion modes",
          "[FlushReceiver][Integration][TreeProgram][SupportWipeRecovery]")
{
    const bool relative_e = GENERATE(false, true);
    auto config = tree_program_export_config();
    config.set_deserialize_strict("use_relative_e_distances", relative_e ? "1" : "0");
    config.set_deserialize_strict("wipe", "1");
    config.set_deserialize_strict("wipe_distance", "3");
    config.set_deserialize_strict("retraction_length", "0.8");
    config.set_deserialize_strict("retract_before_wipe", "70%");
    config.set_deserialize_strict("retract_length_toolchange", "0.8");
    // Finish tool loading/priming before the separately measured purge. The
    // base fixture's zero-retraction template does not contain this recovery.
    std::string change_template = receiver_change_template;
    change_template.insert(change_template.find("; FLUSH_START"), "G1 E1 F1800\n");
    config.set_deserialize_strict("change_filament_gcode", change_template);
    ReceiverPrintFixture fixture(config);
    const auto expected = program_export_expectation(fixture.print);
    REQUIRE(expected.programs > 0);
    const auto geometry_before = tree_geometry_signature(fixture.print);
    ExportedGCode output;
    output.run(fixture.print);
    REQUIRE(output.text.find(";WIPE_START") != std::string::npos);
    // Independently integrate final E commands, including recovery debt, and
    // verify native member identity, order, tool and actual cleaning volume.
    check_tree_program_export(output, expected);
    CHECK(tree_geometry_signature(fixture.print) == geometry_before);
}

TEST_CASE("Native support preserves member credit and normal interface continuity",
          "[FlushReceiver][Integration][TreeProgram][HybridWipeRegression][SupportNormalOrder]")
{
    const bool check_normal_order = GENERATE(false, true);
    // Bug 18847: unchanged first plate of the reported project. At Z=14.4,
    // a 31-command retract/wipe precedes a 1.51193 mm native support member.
    // Rounding every relative E command used to leave 0.00011 mm unrecovered,
    // making that member fail its mandatory cleaning-credit check.
    const auto resources = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources";
    set_resources_dir(resources.string());
    const auto path = boost::filesystem::path(TEST_DATA_DIR) / "flush_receiver" / "bug18847-hybrid-wipe.3mf";
    DynamicPrintConfig config = receiver_project_defaults();
    Model model;
    struct ProjectData {
        PlateDataPtrs plates;
        std::vector<Preset*> presets;
        ~ProjectData() {
            release_PlateData_list(plates);
            for (Preset* preset : presets) delete preset;
        }
    } project;
    ConfigSubstitutionContext substitutions(ForwardCompatibilitySubstitutionRule::EnableSilent);
    bool native_project = false;
    Semver version;
    REQUIRE(load_bbs_3mf(path.string().c_str(), &config, &substitutions, &model, &project.plates,
        &project.presets, &native_project, &version, nullptr,
        LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::Silence));
    REQUIRE(project.plates.size() == 1);
    config.apply(project.plates.front()->config, true);
    for (ModelObject* object : model.objects) {
        // Match both GUI import bed checks; keep native geometry and transforms.
        object->ensure_on_bed(true);
        object->ensure_on_bed(true);
    }
    // The ordering report uses the same model with default tree style.
    if (check_normal_order) config.set_deserialize_strict("support_style", "default");
    Print print;
    print.apply(model, config);
    print.process();
    REQUIRE(print.config().use_relative_e_distances.value);
    REQUIRE(print.config().wipe.get_at(0));
    REQUIRE(print.config().retract_before_wipe.get_at(0) == Approx(70.));
    const auto geometry_before = tree_geometry_signature(print);
    ExportedGCode output;
    REQUIRE_NOTHROW(output.run(print));
    CHECK(tree_geometry_signature(print) == geometry_before);
    REQUIRE(output.receiver_markers() > 0);
    REQUIRE(output.text.find(";WIPE_START") != std::string::npos);
    if (!check_normal_order) {
        bool found_short_member = false;
        std::istringstream lines(output.text);
        std::string line;
        while (std::getline(lines, line)) {
            if (line.find("; TREE_PROGRAM_MEMBER_COMPLETE ") != 0) continue;
            const auto fields = program_comment_fields(line);
            if (fields.at("layer") != "71" || fields.at("program") != "15" ||
                fields.at("member") != "3" || fields.at("root") != "10") continue;
            found_short_member = true;
            const double credit = std::stod(fields.at("credit_mm3"));
            CHECK(credit > 0.11); // Do not fix export by refunding or under-crediting it.
            CHECK(std::stod(fields.at("motion_mm3")) + 1e-5 >= credit);
        }
        REQUIRE(found_short_member);
        return;
    }

    // At Z=7.6 the unreserved interface islands share a tool with ordinary
    // support. Freezing the entire layer for unrelated receivers printed ALL
    // interfaces first, with remote jumps/retracts between nearby support runs.
    // Normal output must visit nearby body paths before finishing the interfaces;
    // native receiver members above still retain their audited order and credit.
    const auto layer_begin = output.text.find(";LAYER_CHANGE\n;Z:7.6\n");
    REQUIRE(layer_begin != std::string::npos);
    const auto layer_end = output.text.find(";LAYER_CHANGE\n", layer_begin + 1);
    REQUIRE(layer_end != std::string::npos);
    const auto layer = output.text.substr(layer_begin, layer_end - layer_begin);
    const auto pass_end = layer.find("; FLUSH_RECEIVER_EXECUTION ");
    REQUIRE(pass_end != std::string::npos);
    const auto normal_pass = layer.substr(0, pass_end);
    const auto body = normal_pass.find(";TYPE:Support\n");
    const auto last_interface = normal_pass.rfind(";TYPE:Support interface\n");
    REQUIRE(body != std::string::npos);
    REQUIRE(last_interface != std::string::npos);
    CHECK(body < last_interface);
}

TEST_CASE("Native tree wall programs execute every reserved member once on the incoming tool",
          "[FlushReceiver][Integration][TreeProgram]")
{
    const unsigned demand = GENERATE(1u, 80u);
    auto config = tree_program_export_config();
    config.set_deserialize_strict("flush_volumes_matrix",
        "0," + std::to_string(demand) + "," + std::to_string(demand) + ",0");
    ReceiverPrintFixture fixture(config);
    if (demand == 80) demand_most_native_capacity(fixture.print);
    const auto expected = program_export_expectation(fixture.print);
    INFO("programs=" << expected.programs << " members=" << expected.members.size() << " walls=" << expected.walls);
    REQUIRE(expected.programs > 0);
    REQUIRE(expected.walls > 0);
    // At Q=1 the native infill-first member can cover the entire demand. Its
    // following wall remains a mandatory, positive-output zero-credit member.
    // The larger attainable demand proves that real walls also supply credit.
    if (demand == 80) REQUIRE(expected.credited_walls > 0);
    std::size_t full_program_events = 0, partial_program_events = 0, mandatory_zero_credit_members = 0;
    for (const auto& tools : fixture.print.tool_ordering())
        for (const auto& transition : tools.wiping_extrusions().flush_receiver_plan().transitions) {
            bool has_program = false;
            for (const auto& receiver : transition.receivers)
                if (receiver.support_source == FlushReceiver::SupportReceiverSource::TreeProgram) {
                    has_program = true;
                    for (const auto& member : receiver.support_members)
                        mandatory_zero_credit_members += member.credit_mm3 == 0.;
                }
            if (has_program) {
                full_program_events += transition.external_mm3 == 0.;
                partial_program_events += transition.external_mm3 > 0.;
            }
        }
    INFO("Q=" << demand << " full=" << full_program_events << " partial=" << partial_program_events
         << " mandatory zero-credit members=" << mandatory_zero_credit_members);
    if (demand == 1) {
        REQUIRE(full_program_events > 0);
        REQUIRE(mandatory_zero_credit_members > 0);
    } else REQUIRE(full_program_events > 0);
    CHECK(partial_program_events == 0);
    const std::string native_geometry = tree_geometry_signature(fixture.print);
    ExportedGCode received;
    received.run(fixture.print);
    check_tree_program_export(received, expected);
    if (demand == 1 || demand == 80)
        CHECK(received.text.find("; FLUSH_RECEIVER_EXECUTION route=internal_full_coverage ") != std::string::npos);
    else
        CHECK(received.text.find("; FLUSH_RECEIVER_EXECUTION route=full_template_external ") != std::string::npos);
    // The independent per-receipt XY/E audit above also requires every assigned
    // ZERO-credit tail member to deposit positive material exactly once.
    ExportedGCode repeated;
    repeated.run(fixture.print);
    check_tree_program_export(repeated, expected);
    CHECK(executable_gcode_lines(repeated.text) == executable_gcode_lines(received.text));
    refund_all_test_receivers(fixture.print);
    ExportedGCode normal;
    normal.run(fixture.print);
    CHECK(normal.receiver_markers() == 0);
    CHECK(tree_geometry_signature(fixture.print) == native_geometry);
    CHECK(exported_tools(normal.text) == exported_tools(received.text));
    const double external_reduction = normal.external_mm3() - received.external_mm3();
    if (received.text.find("; FLUSH_RECEIVER_EXECUTION route=internal_full_coverage ") != std::string::npos) {
        // The internal route also omits the complete template's minimum
        // printable cleaning segments. At small Q their actual volume can
        // exceed Q, so removed external plastic can exceed assigned credit.
        CHECK(external_reduction + 1e-5 >= expected.credit);
    } else {
        CHECK(external_reduction == Approx(expected.credit).margin(0.5));
    }
    std::ostringstream summary;
    summary << std::setprecision(17) << "[TREE_PROGRAM_EXPORT_SUMMARY] Q=" << demand
            << " programs=" << expected.programs << " members=" << expected.members.size()
            << " walls=" << expected.walls << " credited_walls=" << expected.credited_walls
            << " assigned_credit=" << expected.program_credit
            << " normal_external=" << normal.external_mm3()
            << " received_external=" << received.external_mm3()
            << " full_program_events=" << full_program_events
            << " partial_program_events=" << partial_program_events << '\n';
    std::cout << summary.str();
    // Native output and receiver output are disjoint uses of the SAME complete
    // roots; aggregate ordinary-role totals detect both skipped and doubled walls.
    CHECK(sum_volumes(normal.result.print_statistics.support_volumes_per_extruder) ==
          Approx(sum_volumes(received.result.print_statistics.support_volumes_per_extruder)).margin(0.3));
    CHECK(sum_volumes(normal.result.print_statistics.model_volumes_per_extruder) ==
          Approx(sum_volumes(received.result.print_statistics.model_volumes_per_extruder)).margin(0.2));
}

TEST_CASE("Native research freezes heterogeneous model seams and refunds a later seam mutation",
          "[FlushReceiver][Integration][TreeProgram][Seam][TreeNativeResearch]")
{
    auto config = tree_program_export_config();
    ReceiverPrintFixture model_owner(config);
    REQUIRE(model_owner.model.objects.size() == 2);
    for (ModelVolume* volume : model_owner.model.objects[1]->volumes)
        volume->config.set_key_value("seam_gap", new ConfigOptionFloatOrPercent(2., false));
    // Capture the REAL heterogeneous native state in a fresh Print. Editing an
    // already captured epoch and asking finalization to bless it would test a
    // stale-proof bypass instead of legitimate native research admission.
    Print research;
    research.apply(model_owner.model, config);
    research.set_status_silent();
    research.process();
    demand_most_native_capacity(research);
    // This case mutates a native receipt. Supplemental construction correctly
    // treats a seam edit as fatal, and has its own proof-loss coverage below.
    CHECK(research.default_region_config().seam_gap.get_abs_value(0.4) == 0.);
    PrintRegionConfig* foreign_region = nullptr;
    for (const PrintObject* object : research.objects())
        for (const Layer* layer : object->layers())
            for (const LayerRegion* region : layer->regions())
                if (region->region().config().seam_gap.get_abs_value(0.4) == 2.)
                    foreign_region = &const_cast<PrintRegionConfig&>(region->region().config());
    REQUIRE(foreign_region != nullptr);
    const auto expected = program_export_expectation(research);
    REQUIRE(expected.programs > 0);
    REQUIRE(expected.credited_walls > 0);
    const auto native_geometry = tree_geometry_signature(research, true);
    ExportedGCode received;
    received.run(research);
    check_tree_program_export(received, expected);

    // Incoming programs still use their explicit DEFAULT seam (zero here).
    // Normal support can inherit the foreign model's 2 mm seam. Research does
    // not pretend that its old lower Loops were gapless deposited coverage;
    // it freezes the original complete native source contract instead.
    // A later parameter edit must invalidate that epoch without a new capture,
    // even if no path or producer metadata was touched. Preflight may refund
    // these stale programs because no original source slot has passed yet.
    foreign_region->seam_gap.value += 0.001;
    std::size_t invalidated = 0;
    for (const auto& tools : research.tool_ordering())
        for (const auto& transition : tools.wiping_extrusions().flush_receiver_plan().transitions)
            for (const auto& receiver : transition.receivers)
                if (receiver.support_source == FlushReceiver::SupportReceiverSource::TreeProgram) {
                    CHECK_FALSE(FlushReceiver::native_tree_continuity_valid(*receiver.object, *receiver.support_layer));
                    CHECK_FALSE(FlushReceiver::validate_tree_receiver_program(*receiver.object,
                        *receiver.support_layer, receiver.support_program_id, receiver.source_generation,
                        receiver.support_program_fingerprint));
                    ++invalidated;
                }
    CHECK(invalidated == expected.programs);
    CHECK(tree_geometry_signature(research, true) == native_geometry);
    auto refunded = expected;
    refunded.members.clear();
    refunded.groups -= refunded.programs;
    refunded.programs = 0;
    ExportedGCode stale;
    stale.run(research);
    check_tree_program_export(stale, refunded);
    CHECK(stale.text.find("; TREE_PROGRAM_MEMBER_COMPLETE ") == std::string::npos);
    CHECK(stale.external_mm3() > received.external_mm3());
}

TEST_CASE("A forged tree program member refunds its whole program before any normal slot is withheld",
          "[FlushReceiver][Integration][TreeProgram][Lifecycle]")
{
    ReceiverPrintFixture fixture(tree_program_export_config());
    const auto expected = program_export_expectation(fixture.print);
    REQUIRE(expected.programs > 0);
    ExportedGCode received;
    received.run(fixture.print);
    for (const auto& tools : fixture.print.tool_ordering()) {
        auto& plan = const_cast<FlushReceiver::LayerPlan&>(tools.wiping_extrusions().flush_receiver_plan());
        for (auto& transition : plan.transitions)
            for (auto& receiver : transition.receivers)
                if (receiver.support_source == FlushReceiver::SupportReceiverSource::TreeProgram)
                    ++receiver.support_members.back().geometry_fingerprint;
    }
    ExportedGCode refunded;
    refunded.run(fixture.print);
    CHECK(refunded.text.find("; TREE_PROGRAM_MEMBER_COMPLETE ") == std::string::npos);
    CHECK(refunded.receiver_markers() == expected.groups - expected.programs);
    CHECK(refunded.external_mm3() + 1e-5 >= expected.external + expected.program_credit);
    CHECK(sum_volumes(refunded.result.print_statistics.support_volumes_per_extruder) ==
          Approx(sum_volumes(received.result.print_statistics.support_volumes_per_extruder)).margin(0.3));
    CHECK(sum_volumes(refunded.result.print_statistics.model_volumes_per_extruder) ==
          Approx(sum_volumes(received.result.print_statistics.model_volumes_per_extruder)).margin(0.2));
}

TEST_CASE("A withheld tree program whose event never executes aborts atomic publication",
          "[FlushReceiver][Integration][TreeProgram][AtomicExport]")
{
    ReceiverPrintFixture fixture(tree_program_export_config());
    const auto expected = program_export_expectation(fixture.print);
    REQUIRE(expected.programs > 0);
    // Keep valid physical members, generation and source proofs. Only make the
    // frozen event unreachable. Normal root dispatch still withholds its claimed
    // members, so an export cannot repair this by locally releasing the credit.
    for (const auto& tools : fixture.print.tool_ordering()) {
        auto& plan = const_cast<FlushReceiver::LayerPlan&>(tools.wiping_extrusions().flush_receiver_plan());
        for (auto& transition : plan.transitions)
            if (std::any_of(transition.receivers.begin(), transition.receivers.end(), [](const auto& receiver) {
                    return receiver.support_source == FlushReceiver::SupportReceiverSource::TreeProgram;
                })) transition.old_filament_id = std::numeric_limits<unsigned>::max();
    }
    ExportedGCode output;
    const std::string sentinel = "previous complete export survives a withheld native tree program\n";
    { std::ofstream previous(output.path.string(), std::ios::binary); previous << sentinel; }
    CHECK_THROWS_AS(output.run(fixture.print), SlicingError);
    std::ifstream previous(output.path.string(), std::ios::binary);
    CHECK(std::string{std::istreambuf_iterator<char>(previous), std::istreambuf_iterator<char>()} == sentinel);
    CHECK_FALSE(boost::filesystem::exists(output.path.string() + ".tmp"));
}


// Opt-in native diagnostic matrix. It reports legitimate generator settings;
// no synthetic path, source tag, cooling domain or foundation is inserted.
TEST_CASE("Inspect native tree program qualification without changing its gates",
          "[.][TreeProgramNativeProbe]")
{
    const int geometry = GENERATE(0, 1, 2); // Strong broad, Hybrid narrow, Hybrid broad.
    const char* style = geometry == 0 ? "tree_strong" : "tree_hybrid";
    const char* angle = GENERATE("0", "40");
    const char* walls = GENERATE("1", "2");
    auto config = tree_program_export_config();
    config.set_deserialize_strict("support_style", style);
    config.set_deserialize_strict("support_threshold_angle", geometry == 1 ? "30" : "45");
    config.set_deserialize_strict("tree_support_branch_angle", angle);
    config.set_deserialize_strict("tree_support_wall_count", walls);
    config.set_deserialize_strict("tree_support_wall_count_tree", walls);
    std::cout << "[TREE_PROGRAM_NATIVE_CONFIGURATION] style=" << style << " narrow=" << (geometry == 1)
              << " branch_angle=" << angle << " walls=" << walls << '\n';
    ReceiverPrintFixture fixture(config, true, true, false, geometry == 1);
    const auto expected = program_export_expectation(fixture.print);
    std::cout << "[TREE_PROGRAM_NATIVE_RESERVED] programs=" << expected.programs << " walls=" << expected.walls
              << " credited_walls=" << expected.credited_walls << '\n';
    SUCCEED("Native qualification observation only; default positive tests still require a real wall program.");
}


TEST_CASE("Native support either covers the full demand or stays normal without changing geometry",
          "[FlushReceiver][Integration][TreeProgram][SupportDensityRemoval][NativeSupportExport]")
{
    const unsigned demand = GENERATE(1u, 80u);
    auto config = tree_program_export_config();
    config.set_deserialize_strict("flush_volumes_matrix",
        "0," + std::to_string(demand) + "," + std::to_string(demand) + ",0");
    config.set_deserialize_strict("support_style", "tree_hybrid");
    config.set_deserialize_strict("support_threshold_angle", "30");
    config.set_deserialize_strict("tree_support_wall_count", "0");
    config.set_deserialize_strict("tree_support_wall_count_tree", "0");
    config.set_deserialize_strict("sparse_infill_density", "0%");
    config.set_deserialize_strict("minimum_skeleton_infill_density", "0%");
    config.set_deserialize_strict("initial_layer_line_width", "0.44");
    config.set_deserialize_strict("support_line_width", "0.44");
    ReceiverPrintFixture fixture(config, true, true, false, false, false, 1);

    // Compare normal automatic processing with a separate native producer control.
    const auto native_geometry = tree_geometry_signature(fixture.print);
    auto native_config = config;
    native_config.set_deserialize_strict("enable_prime_tower", "1");
    ReceiverPrintFixture native_control(native_config, true, false, false, false, false, 1);
    CHECK(tree_geometry_signature(native_control.print) == native_geometry);
    const auto verify_immutable_geometry = [&] {
        for (const PrintObject* object : fixture.print.objects()) {
            for (const SupportLayer* layer : object->support_layers()) {
                REQUIRE(layer->tree_receiver_metadata != nullptr);
                CHECK(FlushReceiver::native_tree_continuity_valid(*object, *layer));
            }
        }
        CHECK(tree_geometry_signature(fixture.print) == native_geometry);
    };
    verify_immutable_geometry();
    auto production_plan = FillTower::plan_model_density(fixture.print,
        fixture.print.tool_ordering());
    CHECK(production_plan.sparse_infill_densities.empty()); // Model density is explicitly zero.
    verify_immutable_geometry();

    const Budget budget = check_budget(fixture.print);
    if (demand == 1) REQUIRE(budget.support > 0.);
    else CHECK(budget.support == 0.);
    CHECK(budget.skeleton == 0.);
    CHECK(budget.external > 0.); // Native capacity exhaustion must stay external.
    const auto expected = program_export_expectation(fixture.print);
    if (demand == 1) { REQUIRE(expected.programs > 0); REQUIRE_FALSE(expected.members.empty()); }
    else { CHECK(expected.programs == 0); CHECK(expected.members.empty()); }
    const auto native_tools = frozen_tools(fixture.print);
    ExportedGCode received;
    received.run(fixture.print);
    // Independently inspect final commands: exact member identities/order,
    // positive XY net-E even for zero-credit mandatory tails, incoming tools,
    // single consumption and each transition's complete cleaning demand Q.
    check_tree_program_export(received, expected);
    CHECK(received.receiver_markers() == budget.receivers);
    CHECK(frozen_tools(fixture.print) == native_tools);
    verify_immutable_geometry();
    ExportedGCode repeated;
    repeated.run(fixture.print);
    check_tree_program_export(repeated, expected);
    CHECK(executable_gcode_lines(repeated.text) == executable_gcode_lines(received.text));
    verify_immutable_geometry();

    // Resource-only comparator: keep the entire selected native
    // geometry and tool slots, clear credit and print the same source normally.
    // This checks full output independently of its flushing attribution.
    refund_all_test_receivers(fixture.print);
    const Budget normal_budget = check_budget(fixture.print);
    CHECK(normal_budget.credit == 0.);
    CHECK(normal_budget.receivers == 0);
    ExportedGCode normal;
    normal.run(fixture.print);
    check_tree_program_export(normal, program_export_expectation(fixture.print));
    CHECK(normal.receiver_markers() == 0);
    CHECK(exported_tools(normal.text) == exported_tools(received.text));
    if (demand == 1) CHECK(normal.external_mm3() > received.external_mm3());
    else CHECK(normal.external_mm3() == received.external_mm3());
    CHECK(sum_volumes(normal.result.print_statistics.support_volumes_per_extruder) ==
          Approx(sum_volumes(received.result.print_statistics.support_volumes_per_extruder)).margin(0.3));
    CHECK(sum_volumes(normal.result.print_statistics.model_volumes_per_extruder) ==
          Approx(sum_volumes(received.result.print_statistics.model_volumes_per_extruder)).margin(0.15));
    verify_immutable_geometry();
    std::cout << std::setprecision(17) << "[NATIVE_SUPPORT_EXPORT_SUMMARY] Q=" << demand
              << " model_credit=" << budget.skeleton
              << " programs=" << expected.programs << " members=" << expected.members.size()
              << " assigned_credit=" << budget.credit
              << " received_external=" << received.external_mm3()
              << " normal_external=" << normal.external_mm3() << '\n';
}


TEST_CASE("Native research exports complete hinted tree programs while hard risks remain normal",
          "[FlushReceiver][Integration][TreeProgram][TreeNativeResearch][NativePhysicalFlags][NativeResearchRecoveryExport]")
{
    const char* style = GENERATE("tree_strong", "tree_hybrid");
    const bool merging_hybrid = std::string(style) == "tree_hybrid";
    auto config = dependent_tree_config(style);
    config.set_deserialize_strict("support_threshold_angle", "30");
    config.set_deserialize_strict("tree_support_branch_angle", "40");
    config.set_deserialize_strict("tree_support_branch_diameter_angle", merging_hybrid ? "5" : "0");
    config.set_deserialize_strict("tree_support_branch_diameter", merging_hybrid ? "2" : "6");
    config.set_deserialize_strict("tree_support_branch_distance", merging_hybrid ? "2" : "5");
    config.set_deserialize_strict("seam_gap", "15%");
    config.set_deserialize_strict("sparse_infill_density", "0%");
    config.set_deserialize_strict("minimum_skeleton_infill_density", "0%");
    // The broad Strong cantilever and tall, two-level Hybrid fixture exercise
    // native structural and cooling hints, including real branch merges. The
    // narrow Hybrid geometry has no Strong roots, so both producer fixtures
    // are required.
    // No metadata, path, cooling domain, reinforcement flag or foundation is
    // inserted to manufacture admission in either fixture.
    ReceiverPrintFixture fixture(config, true, true, false, merging_hybrid, merging_hybrid);
    if (!merging_hybrid) demand_most_native_capacity(fixture.print);
    // Keep the complete original native-source geometry and physical obligations.
    const auto expected = program_export_expectation(fixture.print);
    REQUIRE(expected.programs > 0);
    REQUIRE(expected.credited_walls > 0);
    std::size_t raw_cooling = 0, raw_structure = 0, thermal_not_clear = 0;
    std::size_t original_wall_members = 0, original_body_members = 0;
    using RawIdentity = std::tuple<std::size_t, std::size_t, std::size_t, std::uint32_t, int>;
    const auto frozen_raw_facts = [](const Print& print) {
        std::vector<RawIdentity> result;
        for (std::size_t object_id = 0; object_id < print.objects().size(); ++object_id)
            for (const SupportLayer* layer : print.objects()[object_id]->support_layers())
                if (layer->tree_receiver_metadata)
                    for (const auto& program : layer->tree_receiver_metadata->programs)
                        result.emplace_back(object_id, layer->id(), program.program_id,
                            std::uint32_t(program.raw_obligations), int(program.cooling_status));
        return result;
    };
    const auto raw_before = frozen_raw_facts(fixture.print);
    std::size_t hinted_programs = 0;
    for (const auto* object : fixture.print.objects())
        for (const auto* layer : object->support_layers())
            if (layer->tree_receiver_metadata)
                for (const auto& program : layer->tree_receiver_metadata->programs) {
                    hinted_programs += tree_receiver_has_rejection(program.raw_obligations,
                        TreeReceiverRejection::StructuralObligation) ||
                        tree_receiver_has_rejection(program.raw_obligations, TreeReceiverRejection::CoolingObligation);
                    const bool hard_risk = tree_receiver_has_rejection(program.raw_obligations,
                        TreeReceiverRejection::InsufficientBearing) ||
                        tree_receiver_has_rejection(program.raw_obligations, TreeReceiverRejection::UnknownDependency) ||
                        tree_receiver_has_rejection(program.raw_obligations, TreeReceiverRejection::SmallCrossSection);
                    if (hard_risk) {
                        CHECK(program.obligations != TreeReceiverRejection::None);
                        CHECK_FALSE(FlushReceiver::validate_tree_receiver_program(*object, *layer, program.program_id,
                            program.source_generation, program.geometry_fingerprint));
                    }
                }
    REQUIRE(hinted_programs > 0);
    const auto native_geometry = tree_geometry_signature(fixture.print);
    std::ostringstream protected_source;
    protected_source << std::setprecision(17);
    for (const PrintObject* object : fixture.print.objects()) {
        // Native model paths remain the protected comparison for every export.
        for (const Layer* layer : object->layers())
            for (const LayerRegion* region : layer->regions()) {
                append_tree_geometry(region->perimeters, protected_source);
                append_tree_geometry(region->fills, protected_source);
            }
    }
    for (const auto& tools : fixture.print.tool_ordering())
        for (const auto& transition : tools.wiping_extrusions().flush_receiver_plan().transitions)
            for (const auto& receiver : transition.receivers)
                if (receiver.support_source == FlushReceiver::SupportReceiverSource::TreeProgram) {
                    const auto* program = FlushReceiver::tree_receiver_program(*receiver.support_layer,
                        receiver.support_program_id, receiver.source_generation);
                    REQUIRE(program != nullptr);
                    CHECK(program->admission == TreeProgramAdmission::NativeResearch);
                    CHECK(program->obligations == TreeReceiverRejection::None);
                    CHECK_FALSE(tree_receiver_has_rejection(program->raw_obligations,
                        TreeReceiverRejection::InsufficientBearing));
                    CHECK_FALSE(tree_receiver_has_rejection(program->raw_obligations,
                        TreeReceiverRejection::UnknownDependency));
                    CHECK_FALSE(tree_receiver_has_rejection(program->raw_obligations,
                        TreeReceiverRejection::SmallCrossSection));
                    REQUIRE(FlushReceiver::validate_tree_protection_reservation(fixture.print, tools, receiver,
                        transition.new_filament_id));
                    raw_cooling += tree_receiver_has_rejection(program->raw_obligations,
                        TreeReceiverRejection::CoolingObligation);
                    raw_structure += tree_receiver_has_rejection(program->raw_obligations,
                        TreeReceiverRejection::StructuralObligation);
                    thermal_not_clear += program->cooling_status != TreeReceiverCoolingStatus::Clear;
                    for (const auto& member : receiver.support_members) {
                        original_wall_members += member.is_wall;
                        original_body_members += !member.is_wall;
                    }
                }
    INFO("style=" << style << " programs=" << expected.programs << " raw cooling=" << raw_cooling
         << " raw structure=" << raw_structure << " retained non-Clear=" << thermal_not_clear);
    // Real producer hints must reach assigned receivers with their original
    // facts intact; the export checks below bind every member and its credit.
    REQUIRE(raw_cooling + raw_structure > 0);
    if (merging_hybrid) {
        REQUIRE(raw_cooling > 0);
        REQUIRE(raw_structure > 0);
        REQUIRE(thermal_not_clear > 0);
    } else REQUIRE(raw_structure > 0);
    REQUIRE(original_wall_members > 0);
    REQUIRE(original_body_members > 0);
    ExportedGCode received;
    received.run(fixture.print);
    check_tree_program_export(received, expected);
    ExportedGCode repeated;
    repeated.run(fixture.print);
    check_tree_program_export(repeated, expected);
    CHECK(executable_gcode_lines(repeated.text) == executable_gcode_lines(received.text));
    CHECK(frozen_raw_facts(fixture.print) == raw_before);
    CHECK(tree_geometry_signature(fixture.print) == native_geometry);
    // A resource-only comparator keeps every native model/interface/tree root
    // and its order. Remove ledger credit, then let the ORIGINAL main dispatcher
    // print them normally. This checks omissions/duplicates independently of
    // receipt counts, without demanding identical Loop seam split coordinates.
    refund_all_test_receivers(fixture.print);
    ExportedGCode normal;
    normal.run(fixture.print);
    CHECK(normal.receiver_markers() == 0);
    CHECK(exported_tools(normal.text) == exported_tools(received.text));
    CHECK(sum_volumes(normal.result.print_statistics.support_volumes_per_extruder) ==
          Approx(sum_volumes(received.result.print_statistics.support_volumes_per_extruder)).margin(0.5));
    CHECK(sum_volumes(normal.result.print_statistics.model_volumes_per_extruder) ==
          Approx(sum_volumes(received.result.print_statistics.model_volumes_per_extruder)).margin(0.2));
    CHECK(normal.external_mm3() > received.external_mm3());
    CHECK(frozen_raw_facts(fixture.print) == raw_before);
    CHECK(tree_geometry_signature(fixture.print) == native_geometry);
    std::ostringstream protected_after;
    protected_after << std::setprecision(17);
    for (const PrintObject* object : fixture.print.objects())
        for (const Layer* layer : object->layers())
            for (const LayerRegion* region : layer->regions()) {
                append_tree_geometry(region->perimeters, protected_after);
                append_tree_geometry(region->fills, protected_after);
            }
    CHECK(protected_after.str() == protected_source.str());
    std::cout << "[NATIVE_RESEARCH_EXPORT_SUMMARY] style=" << style << " programs=" << expected.programs
              << " walls=" << original_wall_members << " body=" << original_body_members
              << " raw_cooling=" << raw_cooling << " raw_structure=" << raw_structure
              << " retained_nonclear=" << thermal_not_clear << " credit_mm3=" << expected.credit
              << " received_external=" << received.external_mm3() << " normal_external=" << normal.external_mm3() << '\n';
}


namespace {
DynamicPrintConfig ordinary_shell_program_config(unsigned demand = 1, bool hollow = true, unsigned walls = 1)
{
    auto config = receiver_config();
    config.set_deserialize_strict("support_style", "grid");
    config.set_deserialize_strict("support_base_pattern", hollow ? "hollow" : "rectilinear");
    config.set_deserialize_strict("tree_support_wall_count", std::to_string(walls));
    config.set_deserialize_strict("seam_gap", "0");
    config.set_deserialize_strict("minimum_skeleton_infill_density", "0%");
    config.set_deserialize_strict("flush_volumes_matrix",
        "0," + std::to_string(demand) + "," + std::to_string(demand) + ",0");
    return config;
}

// Real producer input only: a connected ring-shaped cantilever keeps a genuine
// hole in the ordinary support domain. Source tags, support roots and captured
// program metadata are never inserted by this fixture.
struct OrdinaryShellPrintFixture {
    Model model;
    Print print;
    explicit OrdinaryShellPrintFixture(DynamicPrintConfig config, bool hole = false, bool shared = false)
    {
        const auto resources = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources";
        REQUIRE(boost::filesystem::is_directory(resources));
        set_resources_dir(resources.string());
        ModelObject* source = model.add_object();
        source->name = "ordinary-shell-cantilever";
        source->config.set_key_value("extruder", new ConfigOptionInt(1));
        TriangleMesh mesh = make_cube(4., hole ? 24. : 14., 3.);
        if (hole) {
            auto append = [&](double width, double depth, double x, double y) {
                TriangleMesh roof = make_cube(width, depth, 0.8);
                roof.translate(Vec3f(float(x), float(y), 3.f));
                mesh.merge(roof);
            };
            append(36., 8., 0., 0.);
            append(36., 8., 0., 16.);
            append(12., 8., 0., 8.);
            append(12., 8., 24., 8.);
        } else {
            mesh.translate(Vec3f(10.f, 0.f, 0.f));
            TriangleMesh roof = make_cube(24., 14., 0.8);
            roof.translate(Vec3f(0.f, 0.f, 3.f));
            mesh.merge(roof);
        }
        source->add_volume(mesh)->config.set_key_value("extruder", new ConfigOptionInt(1));
        source->add_instance()->set_offset(Vec3d(25., 25., 0.));
        source->add_instance()->set_offset(Vec3d(70., 25., 0.));
        source->ensure_on_bed();
        ModelObject* second = model.add_object();
        second->name = "ordinary-shell-second-material";
        second->add_volume(make_cube(10., 10., 3.8))->config.set_key_value("extruder", new ConfigOptionInt(2));
        second->add_instance()->set_offset(Vec3d(125., 25., 0.));
        second->ensure_on_bed();
        if (shared) {
            ModelObject* follower = model.add_object(*source);
            follower->name = "ordinary-shell-shared-follower";
            follower->clear_instances();
            follower->add_instance()->set_offset(Vec3d(25., 80., 0.));
            REQUIRE(follower->volumes.front()->mesh_ptr().get() == source->volumes.front()->mesh_ptr().get());
        }
        if (config.option<ConfigOptionFloats>("filament_diameter")->size() == 3) add_partition_third_model(model);
        print.apply(model, config);
        print.set_status_silent();
        print.process();
        REQUIRE(FlushReceiver::global_eligibility(print));
    }
};

void check_ordinary_shell_totals(const ExportedGCode& received, const ExportedGCode& normal)
{
    CHECK(exported_tools(received.text) == exported_tools(normal.text));
    // Both exports use the same native roots. Accounting and the independent
    // member audit catch duplicate/missing paths, including mandatory tails.
    CHECK(sum_volumes(received.result.print_statistics.support_volumes_per_extruder) ==
          Approx(sum_volumes(normal.result.print_statistics.support_volumes_per_extruder)).margin(0.35));
    CHECK(sum_volumes(received.result.print_statistics.model_volumes_per_extruder) ==
          Approx(sum_volumes(normal.result.print_statistics.model_volumes_per_extruder)).margin(0.2));
    const auto interface_volume = [](const ExportedGCode& output) {
        const auto& roles = output.result.print_statistics.used_filaments_per_role;
        const auto found = roles.find(erSupportMaterialInterface);
        // The role map stores filament length in metres, not mm3.
        return found == roles.end() ? 0. : found->second.first * 1000. * fixture_filament_area;
    };
    CHECK(interface_volume(received) == Approx(interface_volume(normal)).margin(0.15));
}
} // namespace

TEST_CASE("Ordinary hollow and sheathed support programs retain native members and zero-credit tails",
          "[FlushReceiver][Integration][OrdinarySupportProgram]")
{
    const bool hollow = GENERATE(true, false);
    const unsigned walls = GENERATE(1u, 2u);
    const unsigned demand = GENERATE(1u, 80u);
    INFO("hollow=" << hollow << " walls=" << walls << " Q=" << demand);
    OrdinaryShellPrintFixture fixture(ordinary_shell_program_config(demand, hollow, walls));
    if (demand == 80) demand_most_native_capacity(fixture.print);
    const auto expected = program_export_expectation(fixture.print);
    REQUIRE(expected.programs > 0);
    REQUIRE(expected.members.size() >= expected.programs);
    if (!hollow) REQUIRE(expected.members.size() > expected.programs);
    CHECK(expected.walls == 0); // A complete BodyShell cohort is not a pure-wall classification.
    const Budget budget = check_budget(fixture.print);
    REQUIRE(budget.support > 0.);
    CHECK(budget.skeleton == 0.);
    if (demand == 80) CHECK(budget.support_instances.size() >= 2);
    std::size_t zero_credit = 0, full = 0, partial = 0;
    for (const auto& tools : fixture.print.tool_ordering())
        for (const auto& transition : tools.wiping_extrusions().flush_receiver_plan().transitions) {
            bool program_event = false;
            for (const auto& receiver : transition.receivers) {
                CHECK(receiver.support_source == FlushReceiver::SupportReceiverSource::OrdinaryShellProgram);
                program_event = true;
                for (const auto& member : receiver.support_members) {
                    CHECK_FALSE(member.is_wall);
                    zero_credit += member.credit_mm3 == 0.;
                }
            }
            if (program_event) {
                full += transition.external_mm3 == 0.;
                partial += transition.external_mm3 > 0.;
            }
        }
    REQUIRE(full > 0);
    // An independent hollow island may already be one complete ordered root.
    // Filled programs still exercise zero-credit structural tails.
    if (demand == 1 && !hollow) REQUIRE(zero_credit > 0);
    CHECK(partial == 0);
    const auto native = ordinary_support_geometry(fixture.print);
    ExportedGCode received;
    received.run(fixture.print);
    check_tree_program_export(received, expected);
    CHECK(received.text.find("; ORDINARY_SUPPORT_PROGRAM_MEMBER_COMPLETE ") != std::string::npos);
    CHECK(received.text.find("; TREE_PROGRAM_MEMBER_COMPLETE ") == std::string::npos);
    ExportedGCode repeated;
    repeated.run(fixture.print);
    check_tree_program_export(repeated, expected);
    CHECK(executable_gcode_lines(repeated.text) == executable_gcode_lines(received.text));
    refund_all_test_receivers(fixture.print);
    ExportedGCode normal;
    normal.run(fixture.print);
    CHECK(normal.receiver_markers() == 0);
    CHECK(ordinary_support_geometry(fixture.print) == native);
    check_ordinary_shell_totals(received, normal);
    const double reduction = normal.external_mm3() - received.external_mm3();
    if (full > 0) CHECK(reduction + .001 * expected.transitions >= expected.credit);
    else CHECK(reduction == Approx(expected.credit).margin(0.5));
    std::cout << std::setprecision(17) << "[ORDINARY_SUPPORT_PROGRAM_EXPORT_SUMMARY] hollow=" << hollow
              << " walls=" << walls << " Q=" << demand << " programs=" << expected.programs
              << " members=" << expected.members.size() << " assigned_credit=" << expected.program_credit
              << " zero_credit=" << zero_credit << " full=" << full << " partial=" << partial
              << " normal_external=" << normal.external_mm3() << " received_external=" << received.external_mm3() << '\n';
}

TEST_CASE("Ordinary support holes and shared prototypes retain complete per-instance programs",
          "[FlushReceiver][Integration][OrdinarySupportProgram][SharedPrototype]")
{
    const bool shared = GENERATE(false, true);
    const unsigned walls = GENERATE(0u, 2u);
    CAPTURE(shared, walls);
    OrdinaryShellPrintFixture fixture(ordinary_shell_program_config(80, true, walls), true, shared);
    demand_most_native_capacity(fixture.print);
    bool native_hole = false;
    for (const PrintObject* object : fixture.print.objects())
        for (const SupportLayer* layer : object->support_layers())
            for (const auto& island : layer->support_islands)
                native_hole |= !island.holes.empty();
    REQUIRE(native_hole);
    const auto expected = program_export_expectation(fixture.print);
    REQUIRE(expected.programs > 0);
    // Automatic hollow walls group large contours under a no_sort parent.
    // The explicit two-wall producer emits a separate root for each contour.
    using Topology = std::pair<std::size_t, std::size_t>; // Positive leaves, ordered collections.
    std::function<Topology(const ExtrusionEntity&)> topology = [&](const ExtrusionEntity& entity) -> Topology {
        if (const auto* path = dynamic_cast<const ExtrusionPath*>(&entity)) {
            CHECK(path->role() == erSupportMaterial);
            REQUIRE(path->polyline.points.size() >= 2);
            return {1, 0};
        }
        if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(&entity)) {
            Topology result{};
            for (const auto& path : multi->paths) result.first += topology(path).first;
            return result;
        }
        if (const auto* loop = dynamic_cast<const ExtrusionLoop*>(&entity)) {
            Topology result{};
            for (const auto& path : loop->paths) result.first += topology(path).first;
            return result;
        }
        const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&entity);
        REQUIRE(collection != nullptr);
        REQUIRE_FALSE(collection->empty());
        Topology result{0, collection->no_sort ? 1u : 0u};
        for (const auto* child : collection->entities) {
            REQUIRE(child != nullptr);
            const auto nested = topology(*child);
            result.first += nested.first;
            result.second += nested.second;
        }
        return result;
    };
    std::size_t terminal_paths = 0, ordered_multi_leaf_members = 0;
    for (const auto& tools : fixture.print.tool_ordering())
        for (const auto& transition : tools.wiping_extrusions().flush_receiver_plan().transitions)
            for (const auto& receiver : transition.receivers)
                if (receiver.support_source == FlushReceiver::SupportReceiverSource::OrdinaryShellProgram)
                    for (const auto& member : receiver.support_members) {
                        const auto shape = topology(*member.entity);
                        terminal_paths += shape.first;
                        ordered_multi_leaf_members += shape.first > 1 && shape.second > 0;
                    }
    if (walls == 0) {
        REQUIRE(terminal_paths > expected.members.size());
        REQUIRE(ordered_multi_leaf_members > 0);
    } else {
        REQUIRE(terminal_paths == expected.members.size());
        REQUIRE(ordered_multi_leaf_members == 0);
    }
    // Unlike a flattened polyline sum, this freezes dynamic root/child kinds,
    // every child order, no_sort/reversal flags, flow and all original points.
    const auto native_hierarchy = tree_geometry_signature(fixture.print);
    const Budget budget = check_budget(fixture.print);
    REQUIRE(budget.support_instances.size() >= (shared ? 3u : 2u));
    if (shared) {
        bool reserved_follower = false;
        for (std::size_t index = 0; index < fixture.print.objects().size(); ++index)
            if (fixture.print.objects()[index]->get_shared_support_object() != nullptr) {
                for (const auto& copy : budget.support_instances)
                    reserved_follower |= copy.first == index;
            }
        REQUIRE(reserved_follower); // Actual aliased source, not merely identical geometry.
    }
    const auto native = ordinary_support_geometry(fixture.print);
    ExportedGCode received;
    received.run(fixture.print);
    check_tree_program_export(received, expected);
    CHECK(tree_geometry_signature(fixture.print) == native_hierarchy);
    refund_all_test_receivers(fixture.print);
    ExportedGCode normal;
    normal.run(fixture.print);
    CHECK(normal.receiver_markers() == 0);
    CHECK(ordinary_support_geometry(fixture.print) == native);
    CHECK(tree_geometry_signature(fixture.print) == native_hierarchy);
    check_ordinary_shell_totals(received, normal);
}

TEST_CASE("Stale ordinary program identity or source refunds the entire cohort before withholding",
          "[FlushReceiver][Integration][OrdinarySupportProgram][Lifecycle]")
{
    const int mutation = GENERATE(0, 1, 2); // Recipe fingerprint, source, actual leaf geometry.
    OrdinaryShellPrintFixture fixture(ordinary_shell_program_config());
    const auto expected = program_export_expectation(fixture.print);
    REQUIRE(expected.programs > 0);
    ExportedGCode received;
    received.run(fixture.print);
    for (const auto& tools : fixture.print.tool_ordering()) {
        auto& plan = const_cast<FlushReceiver::LayerPlan&>(tools.wiping_extrusions().flush_receiver_plan());
        for (auto& transition : plan.transitions)
            for (auto& receiver : transition.receivers)
                if (receiver.support_source == FlushReceiver::SupportReceiverSource::OrdinaryShellProgram) {
                    if (mutation == 1) {
                        auto& fills = const_cast<SupportLayer*>(receiver.support_layer)->support_fills;
                        fills.set_support_flush_source(receiver.support_members.back().root_index,
                            receiver.support_members.back().root_index + 1, SupportFlushPathSource::Unknown);
                    } else if (mutation == 2) {
                        // Leave the reservation and source label intact. A real
                        // leaf-width change must independently invalidate the
                        // immutable native snapshot, without changing its E/mm.
                        std::function<ExtrusionPath*(ExtrusionEntity*)> first_path = [&](ExtrusionEntity* entity) -> ExtrusionPath* {
                            if (auto* path = dynamic_cast<ExtrusionPath*>(entity)) return path;
                            if (auto* multi = dynamic_cast<ExtrusionMultiPath*>(entity))
                                return multi->paths.empty() ? nullptr : &multi->paths.front();
                            if (auto* loop = dynamic_cast<ExtrusionLoop*>(entity))
                                return loop->paths.empty() ? nullptr : &loop->paths.front();
                            if (auto* collection = dynamic_cast<ExtrusionEntityCollection*>(entity))
                                for (auto* child : collection->entities)
                                    if (auto* path = first_path(child)) return path;
                            return nullptr;
                        };
                        auto* path = first_path(const_cast<ExtrusionEntity*>(receiver.support_members.back().entity));
                        REQUIRE(path != nullptr);
                        path->width *= 1.01f;
                    } else ++receiver.support_members.back().geometry_fingerprint;
                }
    }
    ExportedGCode refunded;
    refunded.run(fixture.print);
    CHECK(refunded.text.find("; ORDINARY_SUPPORT_PROGRAM_MEMBER_COMPLETE ") == std::string::npos);
    CHECK(refunded.receiver_markers() == 0);
    CHECK(refunded.external_mm3() + 1e-5 >= expected.required);
    check_ordinary_shell_totals(received, refunded);
}

TEST_CASE("Withheld ordinary program cannot be released after its original output slot passed",
          "[FlushReceiver][Integration][OrdinarySupportProgram][AtomicExport]")
{
    OrdinaryShellPrintFixture fixture(ordinary_shell_program_config());
    const auto expected = program_export_expectation(fixture.print);
    REQUIRE(expected.programs > 0);
    for (const auto& tools : fixture.print.tool_ordering()) {
        auto& plan = const_cast<FlushReceiver::LayerPlan&>(tools.wiping_extrusions().flush_receiver_plan());
        for (auto& transition : plan.transitions)
            if (std::any_of(transition.receivers.begin(), transition.receivers.end(), [](const auto& receiver) {
                return receiver.support_source == FlushReceiver::SupportReceiverSource::OrdinaryShellProgram;
            })) transition.old_filament_id = std::numeric_limits<unsigned>::max();
    }
    ExportedGCode output;
    const std::string sentinel = "previous complete export survives withheld ordinary native contours\n";
    { std::ofstream previous(output.path.string(), std::ios::binary); previous << sentinel; }
    CHECK_THROWS_AS(output.run(fixture.print), SlicingError);
    std::ifstream previous(output.path.string(), std::ios::binary);
    CHECK(std::string{std::istreambuf_iterator<char>(previous), std::istreambuf_iterator<char>()} == sentinel);
    CHECK_FALSE(boost::filesystem::exists(output.path.string() + ".tmp"));
}

namespace {
std::string current_minimum_40_template()
{
    const auto path = boost::filesystem::path(TEST_DATA_DIR) / "flush_receiver" / "i8_minimum40_change_filament.gcode";
    std::ifstream input(path.string(), std::ios::binary);
    REQUIRE(input.good());
    const std::string text{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    REQUIRE_FALSE(text.empty());
    return text;
}

DynamicPrintConfig minimum_40_receiver_config(double required_filament_mm, const char* pattern = "hollow")
{
    auto config = receiver_config();
    config.set_deserialize_strict("gcode_flavor", "klipper");
    config.set_deserialize_strict("use_relative_e_distances", "1");
    config.set_deserialize_strict("support_base_pattern", pattern);
    config.set_deserialize_strict("tree_support_wall_count", "0");
    config.set_deserialize_strict("support_base_pattern_spacing", "2.5");
    config.set_deserialize_strict("seam_gap", "0");
    config.set_deserialize_strict("minimum_skeleton_infill_density", "0%");
    std::ostringstream matrix;
    matrix << std::setprecision(17) << "0," << required_filament_mm * fixture_filament_area
           << ',' << required_filament_mm * fixture_filament_area << ",0";
    config.set_deserialize_strict("flush_volumes_matrix", matrix.str());
    config.set_deserialize_strict("change_filament_gcode", current_minimum_40_template());
    return config;
}

struct ActualTemplateRoutes {
    std::size_t events = 0, full = 0, external = 0, zero_credit = 0;
    double external_mm3 = 0.;
};

// Integrate final firmware-visible commands. This deliberately does not use the
// production state parser or receipt E totals to check internal Q and the
// original template's physical output. Initial template priming is outside
// the transition ledger and is tracked for modal state but earns no event E.
ActualTemplateRoutes check_actual_template_routes(const ExportedGCode& output, const Print& print)
{
    std::vector<const FlushReceiver::TransitionPlan*> planned;
    for (const auto& tools : print.tool_ordering())
        for (const auto& transition : tools.wiping_extrusions().flush_receiver_plan().transitions)
            planned.push_back(&transition);
    ActualTemplateRoutes result;
    bool relative_xy = false, relative_e = false, in_flush = false, in_receiver = false, active = false;
    double x = 0., y = 0., e_position = 0., debt = 0., external = 0., internal = 0.;
    std::size_t target_tools = 0, foreign_tools = 0, flush_blocks = 0;
    const FlushReceiver::TransitionPlan* transition = nullptr;
    std::string route;
    std::istringstream input(output.text);
    std::string line;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.find("; FLUSH_RECEIVER_EXECUTION ") == 0) {
            REQUIRE_FALSE(active);
            REQUIRE(result.events < planned.size());
            transition = planned[result.events];
            const auto fields = program_comment_fields(line);
            CHECK(std::stoul(fields.at("old")) == transition->old_filament_id);
            CHECK(std::stoul(fields.at("new")) == transition->new_filament_id);
            CHECK(std::stoull(fields.at("occurrence")) == transition->occurrence);
            route = fields.at("route");
            external = internal = 0.;
            target_tools = foreign_tools = flush_blocks = 0;
            active = true;
        }
        if (line.find("; FLUSH_START") == 0) {
            REQUIRE_FALSE(in_flush);
            in_flush = true;
            if (active) ++flush_blocks;
            continue;
        }
        if (line.find("; FLUSH_END") == 0) {
            REQUIRE(in_flush);
            in_flush = false;
            continue;
        }
        if (line.find("; FLUSH_RECEIVER_START ") == 0) {
            REQUIRE(active);
            REQUIRE_FALSE(in_receiver);
            in_receiver = true;
            continue;
        }
        if (line.find("; FLUSH_RECEIVER_END") == 0) {
            REQUIRE(in_receiver);
            in_receiver = false;
            continue;
        }
        if (line.find("; FLUSH_RECEIVER_EVENT ") == 0) {
            REQUIRE(active);
            REQUIRE_FALSE(in_flush);
            REQUIRE_FALSE(in_receiver);
            const auto fields = program_comment_fields(line);
            CHECK(target_tools == 1);
            CHECK(foreign_tools == 0);
            CHECK(std::stod(fields.at("required_mm3")) == Approx(transition->required_mm3).margin(1e-6));
            CHECK(external == Approx(std::stod(fields.at("actual_external_mm3"))).margin(1e-4));
            CHECK(internal == Approx(std::stod(fields.at("actual_internal_mm3"))).margin(1e-4));
            CHECK(internal + 1e-5 >= transition->internal_credit_mm3);
            if (route == "internal_full_coverage") {
                CHECK(transition->full_internal_coverage());
                CHECK(internal + 1e-5 >= transition->required_mm3);
                CHECK(external == 0.);
                CHECK(flush_blocks == 0);
                REQUIRE_FALSE(transition->receivers.empty());
                ++result.full;
            } else {
                CHECK(route == "full_template_external");
                CHECK(flush_blocks > 0);
                CHECK(transition->internal_credit_mm3 == 0.);
                CHECK(transition->receivers.empty());
                CHECK(internal == 0.);
                ++result.external;
            }
            result.zero_credit += transition->internal_credit_mm3 == 0.;
            result.external_mm3 += external;
            ++result.events;
            active = false;
        }
        std::istringstream words(line.substr(0, line.find(';')));
        std::string command, word;
        words >> command;
        if (command.size() > 1 && command.front() == 'T' &&
            std::all_of(command.begin() + 1, command.end(), [](unsigned char c) { return std::isdigit(c); })) {
            const unsigned tool = unsigned(std::stoul(command.substr(1)));
            if (active) {
                target_tools += tool == transition->new_filament_id;
                foreign_tools += tool != transition->new_filament_id;
            }
            debt = 0.; // Complete tool-loading ABI owns incoming recovery.
        }
        if (command == "M82") relative_e = false;
        if (command == "M83") relative_e = true;
        if (command == "G90" || command == "G91") {
            relative_xy = command == "G91";
            if (output.flavor == gcfMarlinLegacy || output.flavor == gcfMarlinFirmware)
                relative_e = relative_xy;
        }
        if (command != "G0" && command != "G1" && command != "G2" && command != "G3" && command != "G92") continue;
        std::map<char, double> axes;
        while (words >> word)
            if (word.size() > 1 && (word[0] == 'X' || word[0] == 'Y' || word[0] == 'E'))
                axes[word[0]] = std::stod(word.substr(1));
        const bool reset = command == "G92";
        const double previous_x = x, previous_y = y;
        if (axes.count('X')) x = reset || !relative_xy ? axes['X'] : x + axes['X'];
        if (axes.count('Y')) y = reset || !relative_xy ? axes['Y'] : y + axes['Y'];
        if (!axes.count('E')) continue;
        if (reset) { e_position = axes['E']; continue; } // A reset never clears physical debt.
        const double delta = relative_e ? axes['E'] : axes['E'] - e_position;
        e_position = relative_e ? e_position + axes['E'] : axes['E'];
        if (delta < 0.) { debt -= delta; continue; }
        const double deposited = std::max(0., delta - debt) * fixture_filament_area;
        debt = std::max(0., debt - delta);
        if (active && in_flush) external += deposited;
        if (active && in_receiver && (std::abs(x - previous_x) > 1e-8 || std::abs(y - previous_y) > 1e-8))
            internal += deposited;
    }
    REQUIRE_FALSE(active);
    CHECK(result.events == planned.size());
    CHECK(output.text.find("FLUSH_RECEIVER_TEMPLATE_BUDGET") == std::string::npos);
    return result;
}

void check_i8_exclusion_scopes(const ExportedGCode& output)
{
    const std::string start = "EXCLUDE_OBJECT_START NAME=";
    const std::string end = "EXCLUDE_OBJECT_END NAME=";
    std::string object;
    std::size_t completed = 0, tool_changes = 0, purges = 0;
    bool flushing = false;
    std::istringstream lines(output.text);
    std::string line;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.find(start) == 0) {
            REQUIRE(object.empty());
            REQUIRE_FALSE(flushing);
            object = line.substr(start.size());
            REQUIRE_FALSE(object.empty());
        } else if (line.find(end) == 0) {
            REQUIRE_FALSE(object.empty());
            REQUIRE(line.substr(end.size()) == object);
            object.clear();
            ++completed;
        } else if (line.find("; FLUSH_START") == 0) {
            REQUIRE(object.empty());
            REQUIRE_FALSE(flushing);
            flushing = true;
            if (completed > 0) ++purges;
        } else if (line.find("; FLUSH_END") == 0) {
            REQUIRE(flushing);
            flushing = false;
        } else if (line.size() > 1 && line[0] == 'T' && std::isdigit(static_cast<unsigned char>(line[1]))) {
            REQUIRE(object.empty());
            if (completed > 0) ++tool_changes;
        }
    }
    CHECK(object.empty());
    CHECK_FALSE(flushing);
    // Initial priming alone cannot demonstrate safety between two objects.
    CHECK(completed > 1);
    CHECK(tool_changes > 0);
    CHECK(purges > 0);
}
} // namespace

TEST_CASE("i8 object exclusion keeps external tool changes and purges outside skippable objects",
          "[FlushReceiver][Integration][CurrentI8][18853]")
{
    const auto mode = GENERATE(TimelapseType::tlClose, TimelapseType::tlTraditional, TimelapseType::tlSmooth);
    const bool automatic = mode == TimelapseType::tlClose;
    INFO("timelapse mode=" << static_cast<int>(mode));
    auto config = minimum_40_receiver_config(0.25, "rectilinear");
    config.set_deserialize_strict("printer_model", "SPARKX i8");
    config.set_deserialize_strict("exclude_object", "1");
    config.set_key_value("timelapse_type", new ConfigOptionEnum<TimelapseType>(mode));
    config.set_deserialize_strict("time_lapse_gcode", "G4 P0\n");
    // Keep the camera-only tower away from both the plate edge and the test objects.
    config.set_deserialize_strict("wipe_tower_x", "60");
    config.set_deserialize_strict("wipe_tower_y", "90");
    ReceiverPrintFixture fixture(config, true, automatic);
    REQUIRE(automatic_no_wipe_tower_mode_enabled(fixture.print) == automatic);
    CHECK(fixture.print.needs_timelapse_tower() == (mode == TimelapseType::tlSmooth));
    CHECK_FALSE(legacy_wiping_extrusions_enabled(fixture.print));
    for (const auto& layer : fixture.print.tool_ordering())
        CHECK_FALSE(layer.wiping_extrusions().is_anything_overridden());

    ExportedGCode output;
    output.run(fixture.print);
    CHECK(output.receiver_markers() == 0);
    CHECK(output.external_mm3() > 0.);
    check_i8_exclusion_scopes(output);
    if (automatic) {
        const Budget budget = check_budget(fixture.print);
        REQUIRE(budget.required > 0.);
        REQUIRE(budget.credit == 0.);
        const auto actual = check_actual_template_routes(output, fixture.print);
        CHECK(actual.external == budget.transitions);
        CHECK(actual.external_mm3 >= budget.required);
    }
}

TEST_CASE("Current i8 expression template reuses all ordinary support patterns with physical budgets",
          "[FlushReceiver][Integration][TemplateBudget][CurrentI8]")
{
    const char* pattern = GENERATE("hollow", "rectilinear", "rectilinear-grid");
    const double required_length = GENERATE(0.25, 60., 180.);
    INFO("ordinary pattern=" << pattern << " required filament mm=" << required_length);
    ReceiverPrintFixture fixture(minimum_40_receiver_config(required_length, pattern));
    const Budget budget = check_budget(fixture.print);
    if (required_length < 1.) REQUIRE(budget.support > 0.);
    else CHECK(budget.support == 0.);
    REQUIRE(budget.skeleton == 0.);
    const auto native = ordinary_support_geometry(fixture.print);
    ExportedGCode received;
    received.run(fixture.print);
    const auto actual = check_actual_template_routes(received, fixture.print);
    CHECK(received.receiver_markers() == budget.receivers);
    if (required_length < 1.) REQUIRE(actual.full > 0);
    else {
        CHECK(actual.external == budget.transitions);

    }
    refund_all_test_receivers(fixture.print);
    ExportedGCode native_output;
    native_output.run(fixture.print);
    check_actual_template_routes(native_output, fixture.print);
    CHECK(native_output.receiver_markers() == 0);
    CHECK(ordinary_support_geometry(fixture.print) == native);
    check_ordinary_shell_totals(received, native_output);
    // A failed full allocation leaves the original template and support unchanged.
    CHECK(received.external_mm3() <= native_output.external_mm3() + 0.15);
}

TEST_CASE("The current forty millimetre template floor is audited across its discontinuity",
          "[FlushReceiver][Integration][TemplateBudget][CurrentI8][Boundary]")
{
    const double required_length = GENERATE(10., 39.999, 40., 40.001, 60., 180.);
    INFO("required filament mm=" << required_length);
    ReceiverPrintFixture fixture(minimum_40_receiver_config(required_length), false);
    const auto budget = check_budget(fixture.print);
    REQUIRE(budget.transitions > 0);
    REQUIRE(budget.credit == 0.);
    ExportedGCode output;
    output.run(fixture.print);
    const auto actual = check_actual_template_routes(output, fixture.print);
    CHECK(actual.full == 0);
    CHECK(actual.zero_credit == budget.transitions);
    CHECK(output.receiver_markers() == 0);

}

TEST_CASE("A fixed purge branch is preserved when matrix demand exceeds its output",
          "[FlushReceiver][Integration][TemplateBudget][Plateau]")
{
    const double required_length = GENERATE(37.001, 37.08, 39.9);
    auto config = minimum_40_receiver_config(required_length);
    config.set_deserialize_strict("change_filament_gcode",
        "T[next_extruder]\nM83\n; FLUSH_START\n"
        "{if flush_length > 40}\n"
        "G1 E{flush_length - 10} F200\n"
        "{else}\nG1 E37 F200\n{endif}\n"
        "G1 E-[new_retract_length_toolchange] F1800\n; FLUSH_END\n");
    ReceiverPrintFixture fixture(config, false);
    const auto budget = check_budget(fixture.print);
    REQUIRE(budget.transitions > 0);
    REQUIRE(budget.credit == 0.);
    ExportedGCode output;
    output.run(fixture.print);
    const auto actual = check_actual_template_routes(output, fixture.print);
    CHECK(actual.zero_credit == budget.transitions);

    CHECK(actual.external_mm3 == Approx(budget.transitions * 37. * fixture_filament_area).margin(.001));
}

TEST_CASE("External purge expressions execute once without budget feedback",
          "[FlushReceiver][Integration][TemplateBudget][AtomicExport]")
{
    const char* expression = GENERATE("0 * flush_length + 1", "max(0, 120 - flush_length)", "0.1 * flush_length");
    INFO("unfulfillable response=" << expression);
    auto config = minimum_40_receiver_config(80.);
    config.set_deserialize_strict("change_filament_gcode", std::string("T[next_extruder]\nM83\n; FLUSH_START\nG1 E{") +
        expression + "} F200\n; FLUSH_END\nG90\nM82\nG92 E0\n");
    ReceiverPrintFixture fixture(config, false);
    REQUIRE(check_budget(fixture.print).credit == 0.);
    ExportedGCode output;
    REQUIRE_NOTHROW(output.run(fixture.print));
    CHECK(output.receiver_markers() == 0);
    const auto actual = check_actual_template_routes(output, fixture.print);

    const double per_change = std::string(expression) == "0 * flush_length + 1" ? 1. :
                              std::string(expression) == "max(0, 120 - flush_length)" ? 40. : 8.;
    CHECK(actual.external_mm3 == Approx(actual.events * per_change * fixture_filament_area).margin(.01));
}


TEST_CASE("External accounting respects absolute extrusion and G92 recovery debt",
          "[FlushReceiver][Integration][TemplateBudget][ExtrusionMode]")
{
    const char* flavor = GENERATE("marlin2", "klipper");
    const bool relative_config = GENERATE(false, true);
    auto config = minimum_40_receiver_config(60.);
    config.set_deserialize_strict("gcode_flavor", flavor);
    config.set_deserialize_strict("use_relative_e_distances", relative_config ? "1" : "0");
    config.set_deserialize_strict("change_filament_gcode",
        "T[next_extruder]\nM82\nG92 E0\n{if previous_extruder >= 0}\n"
        "G1 E-2 F1800\nG92 E0\n; FLUSH_START\nG1 E{flush_length - 5} F200\n"
        "; FLUSH_END\n{endif}\nG92 E0\nG90\nM82\n");
    ReceiverPrintFixture fixture(config, false);
    REQUIRE(check_budget(fixture.print).credit == 0.);
    ExportedGCode output;
    output.run(fixture.print);
    const auto actual = check_actual_template_routes(output, fixture.print);

    CHECK(output.receiver_markers() == 0);
    CHECK(sum_volumes(output.result.print_statistics.model_volumes_per_extruder) > 0.);
}

TEST_CASE("Random-bearing templates have exactly one real expansion per change",
          "[FlushReceiver][Integration][TemplateBudget][ParserState]")
{
    auto config = minimum_40_receiver_config(60.);
    std::string script = current_minimum_40_template();
    // Count real expansions independently of the raw template persisted in
    // the config footer. Receiver routing must not emit extra preview expansions.
    script = "; TEMPLATE_REAL_RANDOM {random(1, 2000000000)}\n" + script;
    config.set_deserialize_strict("change_filament_gcode", script);
    ReceiverPrintFixture fixture(config, false);
    ExportedGCode output;
    output.run(fixture.print);
    const auto actual = check_actual_template_routes(output, fixture.print);

    std::size_t emitted = 0;
    bool in_config = false;
    std::istringstream body(output.text);
    std::string line;
    const std::string prefix = "; TEMPLATE_REAL_RANDOM ";
    while (std::getline(body, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line == "; CONFIG_BLOCK_START") { in_config = true; continue; }
        if (line == "; CONFIG_BLOCK_END") { in_config = false; continue; }
        // The footer persists the RAW template as a configuration value. Only
        // an independent, expanded body line represents a real parser commit.
        if (!in_config && line.compare(0, prefix.size(), prefix) == 0) {
            const std::string number = line.substr(prefix.size());
            std::size_t consumed = 0;
            const auto value = std::stoll(number, &consumed);
            CHECK(value >= 1);
            CHECK(value <= 2000000000);
            CHECK(consumed == number.size());
            ++emitted;
        }
    }
    CHECK(emitted == actual.events + 1); // Initial selection plus each real transition.
}

TEST_CASE("Conditionally unbalanced flush markers cannot absorb later generated extrusion",
          "[FlushReceiver][Integration][TemplateBudget][RuntimeMarkers][AtomicExport]")
{
    const int malformed = GENERATE(0, 1, 2);
    INFO("expanded marker failure=" << malformed);
    auto config = minimum_40_receiver_config(60.);
    std::string script = "T[next_extruder]\nM83\n";
    if (malformed == 0) {
        // The raw START/END pair is complete, as is the actual initial branch.
        // Only a later real tool change omits END. Subsequent support/model E
        // must never be mistaken for the template's external cleaning output.
        script += "; FLUSH_START\nG1 E{flush_length} F200\n"
                  "{if previous_extruder < 0}\n; FLUSH_END\n{endif}\n";
    } else if (malformed == 1) {
        // Raw pairs occur in sequence. Removing the first END at expansion
        // makes the second START nested; a boolean 'inside' flag is inadequate.
        script += "; FLUSH_START\nG1 E{flush_length} F200\n"
                  "{if previous_extruder < 0}\n; FLUSH_END\n{endif}\n"
                  "; FLUSH_START\nG1 E0 F200\n; FLUSH_END\n";
    } else {
        // Conversely, a later branch can retain END after removing its START.
        script += "{if previous_extruder < 0}\n; FLUSH_START\n{endif}\n"
                  "G1 E{flush_length} F200\n; FLUSH_END\n";
    }
    script += "G90\nM82\nG92 E0\n";
    config.set_deserialize_strict("change_filament_gcode", script);
    ReceiverPrintFixture fixture(config, false);
    REQUIRE(FlushReceiver::allocation_eligibility(fixture.print));
    REQUIRE(check_budget(fixture.print).external > 0.);
    ExportedGCode output;
    const std::string sentinel = "previous complete export survives an invalid expanded flush boundary\n";
    { std::ofstream prior(output.path.string(), std::ios::binary); prior << sentinel; }
    CHECK_THROWS_AS(output.run(fixture.print), SlicingError);
    std::ifstream prior(output.path.string(), std::ios::binary);
    CHECK(std::string{std::istreambuf_iterator<char>(prior), std::istreambuf_iterator<char>()} == sentinel);
    CHECK_FALSE(boost::filesystem::exists(output.path.string() + ".tmp"));
}

namespace {
DynamicPrintConfig all_native_tree_style_config(const char* style, double required_filament_mm)
{
    auto config = minimum_40_receiver_config(required_filament_mm);
    config.set_deserialize_strict("support_type", "tree(auto)");
    config.set_deserialize_strict("support_style", style);
    config.set_deserialize_strict("overhang_optimization", "0");
    config.set_deserialize_strict("tree_support_organic_validate_repair", "0");
    config.set_deserialize_strict("support_base_pattern_tree", "hollow");
    config.set_deserialize_strict("tree_support_wall_count_tree", "2");
    config.set_deserialize_strict("tree_support_branch_diameter", "6");
    config.set_deserialize_strict("tree_support_branch_diameter_organic", "6");
    config.set_deserialize_strict("tree_support_branch_distance_organic", "2");
    config.set_deserialize_strict("tree_hybrid_cross_height", "0");
    config.set_deserialize_strict("independent_support_layer_height", "0");
    return config;
}

TEST_CASE("Native support evidence follows the plate's in-plate, tower and physical material state",
          "[FlushReceiver][ReceiverCollection]")
{
    const std::string style = GENERATE("tree_hybrid", "organic", "ordinary");
    const std::string initial = GENERATE("no_capability", "tower", "single");
    const bool use_cache = GENERATE(false, true);
    CAPTURE(style, initial, use_cache);
    auto config = style == "ordinary" ? ordinary_shell_program_config() : all_native_tree_style_config(style.c_str(), .25);
    config.set_deserialize_strict("flush_into_skeleton", "0");
    config.set_deserialize_strict("prime_tower_toolchange_at_start", initial == "tower" ? "1" : "0");
    config.set_deserialize_strict("enable_prime_tower", initial == "tower" ? "1" : "0");
    ReceiverPrintFixture fixture(config, true, false);
    auto& print = fixture.print;
    auto& model = fixture.model;
    const auto reslice = [&](bool cached_input = false) {
        print.apply(model, config);
        print.process(nullptr, cached_input);
    };
    if (initial == "single") {
        // Keep two presets. Only the unrelated cube changes its material.
        config.set_deserialize_strict("prime_tower_toolchange_at_start", "1");
        model.objects.back()->volumes.front()->config.set_key_value("extruder", new ConfigOptionInt(1));
        reslice();
        REQUIRE(print.used_physical_extruders().size() == 1);
    }
    const auto& layers = print.objects().front()->support_layers();
    REQUIRE_FALSE(layers.empty());
    CHECK(std::none_of(layers.begin(), layers.end(), [](const SupportLayer* layer) {
        return layer->tree_receiver_metadata || layer->organic_receiver_metadata || layer->ordinary_receiver_metadata ||
               layer->tree_receiver_cooling_domain.complete || !layer->tree_receiver_cooling_domain.regions.empty();
    }));
    const auto native = tree_geometry_signature(print);

    // Record even with both destinations and automatic execution currently off.
    config.set_deserialize_strict("prime_tower_toolchange_at_start", "1");
    config.set_deserialize_strict("enable_prime_tower", "0");
    config.set_deserialize_strict("flush_into_support", "0");
    config.set_deserialize_strict("timelapse_type", "0");
    model.objects.back()->volumes.front()->config.set_key_value("extruder", new ConfigOptionInt(2));
    // Neither the live step cache nor the cached-input branch can supply missing evidence.
    reslice(use_cache);
    REQUIRE(print.used_physical_extruders().size() == 2);
    REQUIRE_FALSE(automatic_no_wipe_tower_mode_enabled(print));
    const PrintObject* owner = print.objects().front();
    REQUIRE(std::any_of(owner->support_layers().begin(), owner->support_layers().end(), [&](const SupportLayer* layer) {
        if (style == "ordinary") return layer->ordinary_receiver_metadata != nullptr;
        if (style == "organic") return layer->organic_receiver_metadata != nullptr;
        return layer->tree_receiver_metadata && layer->tree_receiver_cooling_domain.complete;
    }));
    CHECK(tree_geometry_signature(print) == native);
    const auto stamp = owner->step_state_with_warnings(posSupportMaterial).timestamp;
    config.set_deserialize_strict("timelapse_type", "-1");
    config.set_deserialize_strict("flush_into_support", "1");
    reslice();
    REQUIRE(automatic_no_wipe_tower_mode_enabled(print));
    CHECK(print.objects().front()->step_state_with_warnings(posSupportMaterial).timestamp == stamp);
    if (style == "organic") CHECK(check_budget(print).support > 0.);
}

TEST_CASE("Shared support collects missing evidence once when another object introduces a second material",
          "[FlushReceiver][ReceiverCollection][SharedSupportLifetime]")
{
    auto config = all_native_tree_style_config("organic", .25);
    OrdinaryShellPrintFixture fixture(config, false, true);
    auto& cube = fixture.model.objects.at(1)->volumes.front()->config;
    Print print;
    print.set_status_silent();
    const auto reslice = [&] {
        print.apply(fixture.model, config);
        print.process();
        const auto* owner = print.objects().front();
        const auto* follower = print.objects().back();
        REQUIRE_FALSE(owner->support_layers().empty());
        REQUIRE_FALSE(follower->support_layers().empty());
        REQUIRE(follower->support_layers().front() == owner->support_layers().front());
    };

    cube.set_key_value("extruder", new ConfigOptionInt(1));
    reslice();
    REQUIRE(print.used_physical_extruders().size() == 1);
    for (const auto* layer : print.objects().front()->support_layers())
        REQUIRE_FALSE(layer->organic_receiver_metadata);

    // Only the unrelated cube changes. The original producer must now supply both aliases.
    cube.set_key_value("extruder", new ConfigOptionInt(2));
    reslice();
    REQUIRE(print.objects().back()->get_shared_support_object() == print.objects().front());
    CHECK(check_budget(print).support > 0.);
    const auto stamp = print.objects().front()->step_state_with_warnings(posSupportMaterial).timestamp;

    // An eligible producer stays usable if the plate temporarily stops needing evidence.
    config.set_deserialize_strict("prime_tower_toolchange_at_start", "0");
    reslice();
    REQUIRE_FALSE(print.should_collect_support_receiver_metadata());
    CHECK(print.objects().front()->step_state_with_warnings(posSupportMaterial).timestamp == stamp);
    config.set_deserialize_strict("prime_tower_toolchange_at_start", "1");
    reslice();
    CHECK(print.objects().front()->step_state_with_warnings(posSupportMaterial).timestamp == stamp);
    CHECK(check_budget(print).support > 0.);
}

void check_native_style_members(const ExportedGCode& output, const Print& print, bool organic, bool require_nested_order = true)
{
    std::map<ProgramMemberIdentity, ProgramExpectedMember> expected;
    std::set<FlushReceiver::ReceiverKey> physical;
    std::size_t ordered = 0;
    for (const auto& tools : print.tool_ordering())
        for (const auto& transition : tools.wiping_extrusions().flush_receiver_plan().transitions)
            for (const auto& receiver : transition.receivers) {
                REQUIRE(receiver.support_source == (organic ? FlushReceiver::SupportReceiverSource::OrganicShellProgram :
                                                    FlushReceiver::SupportReceiverSource::TreeProgram));
                REQUIRE(receiver.source_layer_id != 0);
                REQUIRE_FALSE(receiver.support_members.empty());
                if (organic) {
                    REQUIRE(receiver.support_layer->support_type == stInnerNormal);
                    REQUIRE(FlushReceiver::validate_organic_support_program(*receiver.object, *receiver.support_layer,
                        receiver.support_program_id, receiver.source_generation, receiver.support_program_fingerprint));
                    const auto* program = FlushReceiver::organic_support_program(*receiver.support_layer,
                        receiver.support_program_id, receiver.source_generation);
                    REQUIRE(program != nullptr);
                    CHECK(program->producer == NativeSupportProducer::OrganicTreeBase);
                    CHECK(program->members.size() == receiver.support_members.size());
                } else {
                    REQUIRE(receiver.support_layer->support_type == stInnerTree);
                    const auto* program = FlushReceiver::tree_receiver_program(*receiver.support_layer,
                        receiver.support_program_id, receiver.source_generation);
                    REQUIRE(program != nullptr);
                    CHECK(program->admission == TreeProgramAdmission::NativeResearch);
                    CHECK(program->members.size() == receiver.support_members.size());
                }
                for (const auto& key : receiver.physical_keys()) CHECK(physical.insert(key).second);
                std::size_t previous = 0;
                for (std::size_t i = 0; i < receiver.support_members.size(); ++i) {
                    const auto& member = receiver.support_members[i];
                    REQUIRE(member.entity == receiver.support_layer->support_fills.entities.at(member.root_index));
                    if (i != 0) CHECK(member.root_index > previous);
                    previous = member.root_index;
                    const auto source = receiver.support_layer->support_fills.support_flush_source(member.root_index);
                    if (organic) {
                        CHECK(source == SupportFlushPathSource::OrganicContour);
                        CHECK_FALSE(member.is_wall);
                    } else CHECK((source == SupportFlushPathSource::TreeBranchShell || source == SupportFlushPathSource::TreeBodyInfill));
                    if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(member.entity))
                        ordered += collection->no_sort && collection->entities.size() > 1;
                    const ProgramMemberIdentity identity{receiver.object_id, receiver.instance_id, receiver.source_layer_id,
                        receiver.support_program_id, receiver.support_member_begin + i, member.root_index, receiver.source_generation};
                    REQUIRE(expected.emplace(identity, ProgramExpectedMember{transition.new_filament_id, member.is_wall,
                        member.credit_mm3, false, false,
                        FlushReceiver::make_density_event_key(transition.print_z, transition.old_filament_id,
                            transition.new_filament_id, transition.occurrence)}).second);
                }
            }
    REQUIRE_FALSE(expected.empty());
    if (require_nested_order) REQUIRE(ordered > 0); // Existing native matrix still requires nested order.
    std::set<ProgramMemberIdentity> completed;
    std::istringstream lines(output.text);
    std::string line;
    const std::string prefix = organic ? "; ORGANIC_SUPPORT_PROGRAM_MEMBER_COMPLETE " : "; TREE_PROGRAM_MEMBER_COMPLETE ";
    while (std::getline(lines, line)) {
        if (line.compare(0, prefix.size(), prefix) != 0) continue;
        const auto fields = program_comment_fields(line);
        const auto integer = [&](const char* key) { return std::stoull(fields.at(key)); };
        const ProgramMemberIdentity identity{integer("object"), integer("instance"), integer("layer"),
            integer("program"), integer("member"), integer("root"), integer("gen")};
        const auto found = expected.find(identity);
        REQUIRE(found != expected.end());
        CHECK(completed.insert(identity).second);
        CHECK(integer("tool") == found->second.tool);
        CHECK(std::stod(fields.at("credit_mm3")) == Approx(found->second.credit).margin(1e-6));
        CHECK(std::stod(fields.at("motion_mm3")) > 0.);
        CHECK(std::stod(fields.at("motion_mm3")) + 1e-5 >= found->second.credit);
        if (organic) CHECK(fields.at("source") == "organic_base_cohort");
    }
    CHECK(completed.size() == expected.size());
}
} // namespace

TEST_CASE("Default organic and Slim native programs execute whole roots with the current user template",
          "[FlushReceiver][Integration][AllTreeStyles][TemplateBudget]")
{
    const char* style = GENERATE("default", "organic", "tree_slim");
    const double length = GENERATE(.25, 250.);
    INFO("native style=" << style << " required filament mm=" << length);
    const bool organic = std::string(style) != "tree_slim";
    ReceiverPrintFixture fixture(all_native_tree_style_config(style, length));
    // This matrix verifies the native producer/ABI contract.
    const Budget budget = check_budget(fixture.print);
    if (length < 1.) REQUIRE(budget.support > 0.);
    else CHECK(budget.support == 0.);
    REQUIRE(budget.skeleton == 0.);
    const auto native = tree_geometry_signature(fixture.print);
    ExportedGCode received;
    received.run(fixture.print);
    const auto actual = check_actual_template_routes(received, fixture.print);
    if (length < 1.) REQUIRE(actual.full > 0);
    else CHECK(actual.external == budget.transitions);
    if (length < 1.) check_native_style_members(received, fixture.print, organic);
    else CHECK(received.receiver_markers() == 0);
    CHECK(tree_geometry_signature(fixture.print) == native);
    refund_all_test_receivers(fixture.print);
    ExportedGCode normal;
    normal.run(fixture.print);
    check_actual_template_routes(normal, fixture.print);
    CHECK(normal.receiver_markers() == 0);
    CHECK(tree_geometry_signature(fixture.print) == native);
    check_ordinary_shell_totals(received, normal);
}

TEST_CASE("Shared native tree copies receive and emit their own support exactly once",
          "[FlushReceiver][Integration][SharedTreeExport][AllTreeStyles]")
{
    const char* style = GENERATE("tree_hybrid", "tree_strong", "tree_slim");
    INFO("shared tree export style=" << style);
    auto config = all_native_tree_style_config(style, 250.);
    config.set_deserialize_strict("flush_volumes_matrix", "0,1000000,1000000,0");
    config.set_deserialize_strict("change_filament_gcode", receiver_change_template);
    OrdinaryShellPrintFixture fixture(config, false, true);
    demand_most_native_capacity(fixture.print);
    const auto follower = std::find_if(fixture.print.objects().begin(), fixture.print.objects().end(),
        [](const PrintObject* object) { return object->get_shared_support_object() != nullptr; });
    REQUIRE(follower != fixture.print.objects().end());
    const Budget budget = check_budget(fixture.print);
    REQUIRE(budget.support_instances.size() == 3);
    REQUIRE(budget.support > 0.);
    CHECK(budget.skeleton == 0.);
    const auto geometry = tree_geometry_signature(fixture.print);
    // Export-only speed changes preserve the same native support geometry.
    for (const auto* object : fixture.print.objects())
        const_cast<PrintObjectConfig&>(object->config()).support_interface_speed.values.assign(1, 55.);
    ExportedGCode received;
    received.run(fixture.print);
    check_native_style_members(received, fixture.print, false, false);
    check_actual_template_routes(received, fixture.print);
    std::set<unsigned> printed_copies;
    for (const auto& move : received.result.moves) {
        if (move.type != EMoveType::Extrude || move.flush_receiver_kind != 1) continue;
        // The real fixture places copies at (25,25), (70,25), and (25,80).
        printed_copies.insert(move.position.y() > 65.f ? 2u : move.position.x() > 60.f ? 1u : 0u);
    }
    CHECK(printed_copies == std::set<unsigned>{0, 1, 2});
    CHECK(tree_geometry_signature(fixture.print) == geometry);
    refund_all_test_receivers(fixture.print);
    ExportedGCode normal;
    normal.run(fixture.print);
    CHECK(normal.receiver_markers() == 0);
    check_ordinary_shell_totals(received, normal);
    CHECK(tree_geometry_signature(fixture.print) == geometry);
}

TEST_CASE("Organic and Slim source or metadata loss refunds before original slots are withheld",
          "[FlushReceiver][Integration][AllTreeStyles][Identity]")
{
    const char* style = GENERATE("organic", "tree_slim");
    const bool lose_metadata = GENERATE(false, true);
    const bool organic = std::string(style) == "organic";
    ReceiverPrintFixture fixture(all_native_tree_style_config(style, .25));
    // Native source loss must refund before withholding any original slot.
    const Budget budget = check_budget(fixture.print);
    REQUIRE(budget.support > 0.);
    const auto native = tree_geometry_signature(fixture.print);
    if (lose_metadata) {
        for (const auto* object : fixture.print.objects())
            for (auto* layer : object->support_layers()) {
                if (organic) layer->organic_receiver_metadata.reset();
                else layer->tree_receiver_metadata.reset();
            }
    } else {
        bool changed = false;
        for (const auto& tools : fixture.print.tool_ordering())
            for (const auto& transition : tools.wiping_extrusions().flush_receiver_plan().transitions)
                for (const auto& receiver : transition.receivers)
                    if (!changed && !receiver.support_members.empty()) {
                        const auto index = receiver.support_members.front().root_index;
                        const_cast<SupportLayer*>(receiver.support_layer)->support_fills.set_support_flush_source(
                            index, index + 1, SupportFlushPathSource::Unknown);
                        changed = true;
                    }
        REQUIRE(changed);
    }
    ExportedGCode refunded;
    refunded.run(fixture.print);
    CHECK(refunded.receiver_markers() == 0);
    CHECK(sum_volumes(refunded.result.print_statistics.support_receiver_volumes_per_extruder) == 0.);
    CHECK(refunded.external_mm3() + 1e-5 >= budget.required);
    CHECK(tree_geometry_signature(fixture.print) == native);
    std::size_t events = 0;
    std::istringstream lines(refunded.text);
    std::string line;
    while (std::getline(lines, line))
        if (line.find("; FLUSH_RECEIVER_EVENT ") == 0) {
            const auto fields = program_comment_fields(line);
            CHECK(std::stod(fields.at("credit_mm3")) == 0.);
            CHECK(std::stod(fields.at("actual_internal_mm3")) == 0.);
            CHECK(std::stod(fields.at("actual_external_mm3")) + 1e-5 >= std::stod(fields.at("required_mm3")));
            ++events;
        }
    CHECK(events == budget.transitions);
}

TEST_CASE("Organic repair enabled without needed patches preserves independent islands and native output",
          "[FlushReceiver][Integration][AllTreeStyles][Repair][OrganicRepairCompatibility]")
{
    auto config = all_native_tree_style_config("organic", .25);
    config.set_deserialize_strict("tree_support_organic_validate_repair", "1");
    ReceiverPrintFixture fixture(config);
    const auto native = tree_geometry_signature(fixture.print);
    std::set<const ExtrusionEntity*> protected_roots;
    std::size_t patches = 0;
    for (const auto* object : fixture.print.objects())
        for (const auto* layer : object->support_layers()) {
            if (layer->organic_receiver_metadata) {
                const auto& roots = layer->organic_receiver_metadata->repair_protected_roots;
                protected_roots.insert(roots.begin(), roots.end());
            }
            for (std::size_t i = 0; i < layer->support_fills.size(); ++i)
                patches += layer->support_fills.support_flush_source(i) == SupportFlushPathSource::TreeRepair;
        }
    REQUIRE(patches == 0);
    REQUIRE(protected_roots.empty());
    const auto budget = check_budget(fixture.print);
    REQUIRE(budget.support > 0.);
    for (const auto& tools : fixture.print.tool_ordering())
        for (const auto& transition : tools.wiping_extrusions().flush_receiver_plan().transitions)
            for (const auto& receiver : transition.receivers)
                for (const auto& member : receiver.support_members)
                    CHECK(protected_roots.count(member.entity) == 0);
    ExportedGCode received;
    received.run(fixture.print);
    check_actual_template_routes(received, fixture.print);
    check_native_style_members(received, fixture.print, true, false);
    CHECK(tree_geometry_signature(fixture.print) == native);
    refund_all_test_receivers(fixture.print);
    ExportedGCode normal;
    normal.run(fixture.print);
    check_actual_template_routes(normal, fixture.print);
    CHECK(normal.receiver_markers() == 0);
    CHECK(tree_geometry_signature(fixture.print) == native);
    check_ordinary_shell_totals(received, normal);
}

namespace {
const FlushReceiver::TransitionPlan* exact_density_transition(const Print& print,
    const FlushReceiver::DensityEventKey& key)
{
    for (const auto& tools : print.tool_ordering())
        for (const auto& transition : tools.wiping_extrusions().flush_receiver_plan().transitions)
            if (FlushReceiver::make_density_event_key(transition.print_z, transition.old_filament_id,
                    transition.new_filament_id, transition.occurrence) == key)
                return &transition;
    return nullptr;
}

std::size_t model_density_override_count(const Print& print)
{
    std::size_t count = 0;
    for (const auto* object : print.objects())
        for (const auto* layer : object->layers())
            for (const auto* region : layer->regions())
                for (const auto& surface : region->fill_surfaces.surfaces)
                    if (const auto* density = print.layer_filament_wipe_packing_sparse_infill_density(*region, surface)) {
                        CHECK(surface.surface_type == stInternal);
                        CHECK(*density >= 5.f);
                        CHECK(*density <= 90.f);
                        ++count;
                    }
    return count;
}

DynamicPrintConfig serialization_growth_config(bool support)
{
    auto config = joint_density_config();
    config.set_deserialize_strict("enable_support", support ? "1" : "0");
    // Existing native ordinary geometry is fixed. The model-only control uses
    // a larger existing interior and 30.6 mm3 Q; neither test names user Zs or
    // relies on a particular number of tiny-gap events in their input project.
    // Match the existing i8 handoff ABI: optional outside parking precedes T.
    // T-to-FLUSH commands may be necessary loading, so full coverage preserves
    // that suffix rather than guessing which post-T movement is dispensable.
    config.set_deserialize_strict("flush_volumes_matrix", support ? "0,5.1,5.1,0" : "0,30.6,30.6,0");
    config.set_deserialize_strict("change_filament_gcode",
        "; MICRO_GAP_OUTSIDE_STATION\nG0 X277 Y130\nT[next_extruder]\nM83\n"
        "; FLUSH_START\nG1 E[flush_length] F200\n; FLUSH_END\nG90\nM82\nG92 E0\n");
    return config;
}

// This checks final emitted event boundaries rather than assuming that a
// selected density target removed a trip. The independent E scanner already
// proves actual internal/external volumes; this checks the visible station and
// FLUSH commands were actually omitted for every grown, formally full event.
void check_grown_events_do_not_visit_station(const ExportedGCode& output, const Print& print,
    const std::set<FlushReceiver::DensityEventKey>& grown_full)
{
    std::vector<const FlushReceiver::TransitionPlan*> events;
    for (const auto& tools : print.tool_ordering())
        for (const auto& transition : tools.wiping_extrusions().flush_receiver_plan().transitions)
            events.push_back(&transition);
    std::size_t event_index = 0, checked = 0, observed_partial_stations = 0;
    bool active = false, station = false, flush = false, relative_xy = false;
    double x = 0., y = 0.;
    std::string route;
    std::istringstream lines(output.text);
    std::string line;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line == "; CONFIG_BLOCK_START") break;
        if (line.find("; FLUSH_RECEIVER_EXECUTION ") == 0) {
            REQUIRE_FALSE(active);
            REQUIRE(event_index < events.size());
            route = program_comment_fields(line).at("route");
            active = true;
            station = flush = false;
        }
        // Observe executed XY, not the presence of an explanatory comment.
        // Retain modal coordinates across event boundaries, as the firmware
        // does, so an axis-only or relative travel cannot hide a station visit.
        std::istringstream words(line.substr(0, line.find(';')));
        std::string command, word;
        words >> command;
        if (command == "G90") relative_xy = false;
        if (command == "G91") relative_xy = true;
        if (command == "G0" || command == "G1" || command == "G92") {
            const double before_x = x, before_y = y;
            const bool reset = command == "G92";
            while (words >> word) {
                if (word.size() < 2 || (word.front() != 'X' && word.front() != 'Y')) continue;
                const double value = std::stod(word.substr(1));
                double& position = word.front() == 'X' ? x : y;
                position = reset || !relative_xy ? value : position + value;
            }
            if (active && !reset && (x != before_x || y != before_y) &&
                std::abs(x - 277.) < 1e-7 && std::abs(y - 130.) < 1e-7)
                station = true;
        }
        if (active && line.find("; FLUSH_START") == 0) flush = true;
        if (line.find("; FLUSH_RECEIVER_EVENT ") == 0) {
            REQUIRE(active);
            const auto& event = *events[event_index];
            const auto key = FlushReceiver::make_density_event_key(event.print_z, event.old_filament_id,
                event.new_filament_id, event.occurrence);
            if (grown_full.count(key) != 0) {
                CHECK(event.remaining_credit_mm3() == 0.);
                CHECK(event.external_mm3 == 0.);
                CHECK(route == "internal_full_coverage");
                CHECK_FALSE(station);
                CHECK_FALSE(flush);
                ++checked;
            } else if (route == "full_template_external") {
                CHECK(station); // Positive control: uncredited events retain the real station trip.
                ++observed_partial_stations;
            }
            active = false;
            ++event_index;
        }
    }
    CHECK_FALSE(active);
    CHECK(event_index == events.size());
    CHECK(checked == grown_full.size());
    REQUIRE(observed_partial_stations > 0);
}
}

TEST_CASE("Growth serialization reserve reaches strict real-path Q and removes the actual outside trip",
          "[FlushReceiver][Integration][JointDensity][ModelSerializationGuard][TinyGap]")
{
    const bool fixed_support = GENERATE(false, true);
    CAPTURE(fixed_support);
    ReceiverPrintFixture fixture(serialization_growth_config(fixed_support), fixed_support);
    REQUIRE(FillTower::model_density_mode_enabled(fixture.print));
    REQUIRE(model_density_override_count(fixture.print) > 0);
    const std::string support_geometry = ordinary_support_geometry(fixture.print);
    const double model_volume = generated_skeleton_volume(fixture.print);
    const Budget budget = check_budget(fixture.print); // Checks each physical claim and exact nominal flow.
    REQUIRE(budget.skeleton > 0.);
    if (fixed_support) REQUIRE(budget.support > 0.);
    else CHECK(budget.support == 0.);
    std::set<FlushReceiver::DensityEventKey> grown_full;
    std::size_t guarded_growth = 0;
    for (const auto& target : fixture.print.flush_receiver_density_targets()) {
        const auto* actual = exact_density_transition(fixture.print, target.key);
        REQUIRE(actual != nullptr);
        REQUIRE(target.actual_matched);
        CHECK(target.actual_covered == (actual->remaining_credit_mm3() == 0.));
        CHECK(target.actual_external_mm3 == actual->external_mm3);
        CHECK(target.actual_credit_mm3 == actual->internal_credit_mm3);
        if (!target.selected_target || !target.targeted_for_growth) continue;
        // A maximum-density fallback remains honestly measured: it is never
        // relabeled full by a tolerance when real paths leave a residual Q.
        if (!target.maximum_density_fallback) {
            ++guarded_growth;
            CHECK(target.actual_covered);
            CHECK(actual->remaining_credit_mm3() == 0.);
            CHECK(actual->internal_credit_mm3 >= actual->required_mm3);
        }
        if (actual->remaining_credit_mm3() == 0.) grown_full.insert(target.key);
    }
    REQUIRE(guarded_growth > 0);
    REQUIRE_FALSE(grown_full.empty());
    ExportedGCode output;
    output.run(fixture.print);
    const auto actual_output = check_actual_template_routes(output, fixture.print);
    CHECK(actual_output.full >= grown_full.size());
    check_grown_events_do_not_visit_station(output, fixture.print, grown_full);
    CHECK(output.receiver_markers() == budget.receivers);
    CHECK(sum_volumes(output.result.print_statistics.support_receiver_volumes_per_extruder) +
          sum_volumes(output.result.print_statistics.skeleton_receiver_volumes_per_extruder) ==
          Approx(budget.receiver_print).margin(.25));
    CHECK(ordinary_support_geometry(fixture.print) == support_geometry);
    // Export may reverse/reorder paths; floating-point volume sums can differ by an ULP.
    CHECK(generated_skeleton_volume(fixture.print) == Approx(model_volume).epsilon(0).margin(1e-12));
}

TEST_CASE("Serialization headroom preserves native full credit and honest unreachable ninety-percent fallback",
          "[FlushReceiver][Integration][JointDensity][ModelSerializationGuard][DensityBoundaries]")
{
    const bool unreachable = GENERATE(false, true);
    CAPTURE(unreachable);
    auto config = serialization_growth_config(false);
    config.set_deserialize_strict("flush_volumes_matrix", unreachable ? "0,5000,5000,0" : "0,0.1,0.1,0");
    ReceiverPrintFixture fixture(config, false);
    REQUIRE(model_density_override_count(fixture.print) == 0);
    std::size_t native_full = 0, partial = 0, model_events = 0;
    for (const auto& target : fixture.print.flush_receiver_density_targets()) {
        const auto* actual = exact_density_transition(fixture.print, target.key);
        REQUIRE(actual != nullptr);
        REQUIRE(target.actual_matched);
        CHECK(target.actual_covered == (actual->remaining_credit_mm3() == 0.));
        CHECK_FALSE(target.targeted_for_growth);
        if (actual->skeleton_credit_mm3() > 0.) ++model_events;
        if (unreachable) {
            CHECK_FALSE(target.selected_target);
            CHECK_FALSE(target.actual_covered);
            CHECK(actual->remaining_credit_mm3() > 0.);
            CHECK(actual->external_mm3 > 0.);
            ++partial;
        } else if (target.native_covered) {
            REQUIRE(target.actual_covered);
            CHECK(actual->remaining_credit_mm3() == 0.);
            CHECK(actual->external_mm3 == 0.);
            ++native_full;
        }
    }
    if (unreachable) CHECK(model_events == 0);
    else REQUIRE(model_events > 0);
    if (unreachable) REQUIRE(partial > 0);
    else REQUIRE(native_full > 0);
    const double volume = generated_skeleton_volume(fixture.print);
    auto zero_q = config;
    zero_q.set_deserialize_strict("flush_volumes_matrix", "0,0,0,0");
    ReceiverPrintFixture original_paths(zero_q, false);
    CHECK(generated_skeleton_volume(original_paths.print) == Approx(volume).margin(1e-7));
    const Budget budget = check_budget(fixture.print);
    ExportedGCode output;
    output.run(fixture.print);
    const auto actual = check_actual_template_routes(output, fixture.print);
    if (unreachable) {
        CHECK(actual.full == 0);
        CHECK(actual.external == budget.transitions);
        CHECK(output.external_mm3() + .001 * budget.transitions >= budget.external);
    } else CHECK(actual.full >= native_full);
    CHECK(output.receiver_markers() == budget.receivers);
}

TEST_CASE("Complete no-tower templates retain restart extra without crediting recovery",
          "[FlushReceiver][Integration][RestartExtra]")
{
    const bool relative_e = GENERATE(false, true);
    auto config = receiver_config();
    config.set_deserialize_strict("use_relative_e_distances", relative_e ? "1" : "0");
    config.set_deserialize_strict("flush_volumes_matrix", "0,500,500,0");
    config.set_deserialize_strict("retract_restart_extra_toolchange", "0,0");
    config.set_deserialize_strict("no_prime_tower_retract_restart_extra", "1");
    config.set_deserialize_strict("change_filament_gcode",
        "T[next_extruder]\nM83\n; FLUSH_START\nG1 E[flush_length] F200\n"
        "; FLUSH_END\nG1 E-0.8 F1800\nG90\nM82\nG92 E0\n; RESTART_EXTRA_TEMPLATE_END\n");
    ReceiverPrintFixture fixture(config);
    const Budget budget = check_budget(fixture.print);
    CHECK(budget.support == 0.);
    REQUIRE(budget.external > 0.);
    const auto check_recovery = [&](const ExportedGCode& output) {
        bool mode_relative_e = false, transition_seen = false, pending = false;
        double e_position = 0.;
        std::size_t recoveries = 0;
        std::istringstream lines(output.text);
        std::string line;
        while (std::getline(lines, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line == "; CONFIG_BLOCK_START") break;
            if (line.find("; FLUSH_RECEIVER_EXECUTION ") == 0) {
                REQUIRE_FALSE(pending);
                CHECK(program_comment_fields(line).at("route") == "full_template_external");
                transition_seen = true;
            }
            if (line == "; RESTART_EXTRA_TEMPLATE_END" && transition_seen)
                pending = true;
            std::istringstream words(line.substr(0, line.find(';')));
            std::string command, word;
            words >> command;
            if (command == "M82") mode_relative_e = false;
            if (command == "M83") mode_relative_e = true;
            if (command == "G90") mode_relative_e = false; // Fixture uses Marlin.
            if (command == "G91") mode_relative_e = true;
            if (command != "G0" && command != "G1" && command != "G92") continue;
            bool has_e = false, has_xy = false;
            double e = 0.;
            while (words >> word) {
                if (word.size() < 2) continue;
                if (word.front() == 'X' || word.front() == 'Y') has_xy = true;
                if (word.front() == 'E') { has_e = true; e = std::stod(word.substr(1)); }
            }
            if (!has_e) continue;
            if (command == "G92") { e_position = e; continue; }
            const double delta = mode_relative_e ? e : e - e_position;
            e_position = mode_relative_e ? e_position + e : e;
            if (pending && delta > 0.) {
                // 0.8 mm of real template debt plus 1 mm compensation. This
                // stationary recovery must precede the first depositing move.
                CHECK_FALSE(has_xy);
                CHECK(delta == Approx(1.8).margin(1e-5));
                pending = false;
                ++recoveries;
            }
        }
        CHECK_FALSE(pending);
        CHECK(recoveries == budget.transitions);
    };
    ExportedGCode received;
    received.run(fixture.print);
    check_recovery(received);
    const auto received_routes = check_actual_template_routes(received, fixture.print);
    CHECK(received_routes.full == 0);

    CHECK(received.receiver_markers() == budget.receivers);
    CHECK(sum_volumes(received.result.print_statistics.support_receiver_volumes_per_extruder) ==
        Approx(budget.receiver_print).margin(.15));

    refund_all_test_receivers(fixture.print);
    ExportedGCode fallback;
    fallback.run(fixture.print);
    check_recovery(fallback);
    const auto fallback_routes = check_actual_template_routes(fallback, fixture.print);
    CHECK(fallback_routes.zero_credit == budget.transitions);
    CHECK(fallback.receiver_markers() == 0);
    CHECK(fallback.external_mm3() + .001 * budget.transitions >= budget.required);
}

TEST_CASE("Unified model handoffs reverse wipe without E and restore template XYZ before one source output",
          "[FlushReceiver][Integration][ModelMotion]")
{
    auto config = serialization_growth_config(false);
    config.set_deserialize_strict("flush_volumes_matrix", "0,0.1,0.1,0");
    config.set_deserialize_strict("line_width", "0.4");
    config.set_deserialize_strict("change_filament_gcode",
        "T[next_extruder]\nG90\nM83\nG0 X250 Y200 Z9 F6000\n"
        "; FLUSH_START\nG1 E[flush_length] F200\n; FLUSH_END\nG90\nM82\nG92 E0\n");
    ReceiverPrintFixture fixture(config, false);
    const Budget budget = check_budget(fixture.print);
    REQUIRE(budget.skeleton > 0.);
    REQUIRE(budget.support == 0.);
    std::vector<const FlushReceiver::TransitionPlan*> events;
    std::map<const ExtrusionEntity*, Points> source_points;
    for (const auto& tools : fixture.print.tool_ordering())
        for (const auto& event : tools.wiping_extrusions().flush_receiver_plan().transitions) {
            events.push_back(&event);
            for (const auto& receiver : event.receivers) {
                REQUIRE(receiver.kind == FlushReceiver::ReceiverKind::Skeleton);
                receiver.entity->collect_points(source_points[receiver.entity]);
            }
        }
    // Instances intentionally share source pointers, so keep each immutable
    // prototype once instead of treating a copy as another source tree.
    for (auto& source : source_points) {
        source.second.clear();
        source.first->collect_points(source.second);
    }
    ExportedGCode output;
    output.run(fixture.print);
    const auto routes = check_actual_template_routes(output, fixture.print);
    REQUIRE(routes.full > 0);
    REQUIRE(output.receiver_markers() == budget.receivers);
    CHECK(sum_volumes(output.result.print_statistics.skeleton_receiver_volumes_per_extruder) ==
        Approx(budget.receiver_print).margin(.25));

    std::size_t event_index = 0, wipes = 0, wipe_xy_moves = 0, event_receivers = 0;
    bool active = false, reverse_wipe = false, template_move = false, wiped = false, relative_xy = false;
    double x = 0., y = 0., z = 0.;
    std::istringstream lines(output.text);
    std::string line;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line == "; CONFIG_BLOCK_START") break;
        if (line.find("; FLUSH_RECEIVER_EXECUTION ") == 0) {
            REQUIRE(event_index < events.size());
            REQUIRE_FALSE(active);
            active = true;
            template_move = wiped = false;
            event_receivers = 0;
        }
        if (line == "; NO_WIPE_TOWER_REVERSE_WIPE_START") {
            REQUIRE(active);
            REQUIRE_FALSE(reverse_wipe);
            REQUIRE(template_move);
            CHECK(events[event_index]->external_mm3 == 0.);
            CHECK(event_receivers == 0);
            reverse_wipe = true;
            wipe_xy_moves = 0;
            continue;
        }
        if (line == "; NO_WIPE_TOWER_REVERSE_WIPE_END") {
            REQUIRE(reverse_wipe);
            REQUIRE(wipe_xy_moves > 0);
            CHECK(z == Approx(events[event_index]->print_z).margin(.001));
            reverse_wipe = false;
            wiped = true;
            ++wipes;
            continue;
        }
        if (line == "; FLUSH_RECEIVER_START SKELETON") {
            REQUIRE(active);
            REQUIRE_FALSE(reverse_wipe);
            if (events[event_index]->external_mm3 == 0. && event_receivers == 0) {
                CHECK(wiped);
                CHECK(z == Approx(events[event_index]->print_z).margin(.001));
            }
            ++event_receivers;
        }
        if (line.find("; FLUSH_RECEIVER_EVENT ") == 0) {
            REQUIRE(active);
            CHECK(event_receivers == events[event_index]->receivers.size());
            active = false;
            ++event_index;
        }
        std::istringstream words(line.substr(0, line.find(';')));
        std::string command, word;
        words >> command;
        if (command == "G90") relative_xy = false;
        if (command == "G91") relative_xy = true;
        if (command != "G0" && command != "G1" && command != "G92") continue;
        bool xy_move = false;
        while (words >> word) {
            if (word.size() < 2) continue;
            if (reverse_wipe) CHECK(word.front() != 'E');
            if (word.front() != 'X' && word.front() != 'Y' && word.front() != 'Z') continue;
            double& position = word.front() == 'X' ? x : word.front() == 'Y' ? y : z;
            const double value = std::stod(word.substr(1));
            position = command == "G92" || !relative_xy ? value : position + value;
            xy_move = xy_move || word.front() == 'X' || word.front() == 'Y';
        }
        if (active && std::abs(x - 250.) < .001 && std::abs(y - 200.) < .001 && std::abs(z - 9.) < .001)
            template_move = true;
        if (reverse_wipe && xy_move) {
            CHECK(z == Approx(events[event_index]->print_z).margin(.001));
            ++wipe_xy_moves;
        }
    }
    REQUIRE_FALSE(active);
    REQUIRE_FALSE(reverse_wipe);
    CHECK(event_index == events.size());
    REQUIRE(wipes == routes.full);
    for (const auto& source : source_points) {
        Points points;
        source.first->collect_points(points);
        CHECK(points == source.second);
    }
    // Same final roots, returned to their ordinary slots: total model output
    // catches a copied receiver being printed again or a path disappearing.
    refund_all_test_receivers(fixture.print);
    ExportedGCode ordinary;
    ordinary.run(fixture.print);
    CHECK(ordinary.receiver_markers() == 0);
    CHECK(ordinary.text.find("; NO_WIPE_TOWER_REVERSE_WIPE_START") == std::string::npos);
    CHECK(sum_volumes(ordinary.result.print_statistics.model_volumes_per_extruder) ==
        Approx(sum_volumes(output.result.print_statistics.model_volumes_per_extruder)).margin(.25));
}

#include "libslic3r/GCode/PressureEqualizer.hpp"

TEST_CASE("Pressure equalization preserves each serialized source E through splits, mode switches and resets",
          "[FlushReceiver][Integration][PEExtrusionConservation]")
{
    const bool initially_relative = GENERATE(false, true);
    const double e_origin = GENERATE(0., 10000.);
    const double segment_length = GENERATE(.5, 5.);
    const bool vary_z = GENERATE(false, true);
    CAPTURE(initially_relative, e_origin, segment_length, vary_z);
    GCodeConfig config;
    config.apply(DynamicPrintConfig::full_print_config(), true);
    config.filament_diameter.values = {1.75};
    config.use_relative_e_distances.value = initially_relative;
    config.max_volumetric_extrusion_rate_slope.value = 10.;
    config.max_volumetric_extrusion_rate_slope_segment_length.value = segment_length;
    const std::vector<long long> increments = {2000, 66667, 2000, 66667, 2000};
    const std::vector<double> lengths = {1., 20., 1., 20., 1.};
    const std::vector<double> source_z = {.4, .401, .401, .601, .601};
    std::ostringstream input;
    input << std::fixed << std::setprecision(5) << "G90\nG1 X0 Y0 Z0.4 F600\n"
          << ";_EXTRUSION_ROLE:" << int(erInternalInfill) << '\n';
    double x = 0.;
    for (unsigned block = 0; block != 2; ++block) {
        const bool relative = block == 0 ? initially_relative : !initially_relative;
        input << (relative ? "M83\n" : "M82\n") << "G92 E" << e_origin << '\n';
        long long e = std::llround(e_origin * 100000.);
        for (std::size_t i = 0; i < increments.size(); ++i) {
            const auto id = block * increments.size() + i;
            input << "; PE_SOURCE_BEGIN id=" << id << '\n' << "G1 F"
                  << (i % 2 == 0 ? 600 : 6000) << " ;_EXTRUDE_SET_SPEED\n";
            x += lengths[i];
            e += increments[i];
            input << "G1 X" << x << " Y0";
            if (vary_z) input << " Z" << source_z[i];
            input << " E"
                  << double(relative ? increments[i] : e) / 100000. << '\n'
                  << "; PE_SOURCE_END id=" << id << '\n';
        }
        input << ";_EXTRUDE_END\n";
    }
    PressureEqualizer equalizer(config);
    auto buffered = equalizer.process_layer(LayerResult{input.str(), 0, false, true});
    REQUIRE(buffered.nop_layer_result);
    const auto output = equalizer.process_layer(LayerResult::make_nop_layer_result());
    REQUIRE_FALSE(output.nop_layer_result);

    // Independent fixed-point command integration; no PE helper or receipt is
    // used as expected E. Each source literal owns its complete split output.
    bool relative = initially_relative;
    long long e = 0, source_e = 0;
    double current_x = 0., current_y = 0., current_z = 0.;
    std::size_t source = std::numeric_limits<std::size_t>::max(), completed = 0;
    std::size_t motions = 0, generated_rate_blocks = 0, source_motions = 0, long_split_sources = 0;
    std::vector<double> source_feedrates;
    double current_feedrate = 0.;
    std::istringstream lines(output.gcode);
    std::string line;
    while (std::getline(lines, line)) {
        if (line.find("; PE_SOURCE_BEGIN id=") == 0) {
            REQUIRE(source == std::numeric_limits<std::size_t>::max());
            source = std::stoull(line.substr(std::string("; PE_SOURCE_BEGIN id=").size()));
            source_e = 0; source_motions = 0;
            source_feedrates.clear();
        } else if (line.find("; PE_SOURCE_END id=") == 0) {
            REQUIRE(source == std::stoull(line.substr(std::string("; PE_SOURCE_END id=").size())));
            INFO("source=" << source << " output=" << output.gcode);
            CHECK(source_e == increments.at(source % increments.size()));
            CHECK(current_z == Approx(vary_z ? source_z[source % source_z.size()] : .4).margin(1e-9));
            if (source == 1) {
                // A fast source between slow neighbors must regain speed in its middle.
                REQUIRE(source_feedrates.size() > 2);
                CHECK(*std::max_element(source_feedrates.begin(), source_feedrates.end()) >
                      std::max(source_feedrates.front(), source_feedrates.back()));
            }
            // A modified long source exercises splitting; unmodified long
            // sources may remain one motion. Short sources stay intact at 5 mm.
            if (lengths.at(source % lengths.size()) == 20. && source_motions > 1)
                ++long_split_sources;
            if (segment_length == 5. && lengths.at(source % lengths.size()) < segment_length)
                CHECK(source_motions == 1);
            ++completed;
            source = std::numeric_limits<std::size_t>::max();
        }
        std::istringstream words(line.substr(0, line.find(';')));
        std::string command, word;
        words >> command;
        if (command == "M83") relative = true;
        if (command == "M82") relative = false;
        if (command != "G0" && command != "G1" && command != "G92") continue;
        bool has_e = false, has_f = false;
        double next_x = current_x, next_y = current_y;
        long long next_e = e;
        while (words >> word) {
            if (word.size() < 2) continue;
            if (word.front() == 'X') next_x = std::stod(word.substr(1));
            if (word.front() == 'Y') next_y = std::stod(word.substr(1));
            if (word.front() == 'Z') {
                current_z = std::stod(word.substr(1));
                if (source != std::numeric_limits<std::size_t>::max()) CHECK(vary_z);
            }
            if (word.front() == 'F') {
                has_f = true;
                current_feedrate = std::stod(word.substr(1));
            }
            if (word.front() == 'E') {
                const auto value = std::llround(std::stod(word.substr(1)) * 100000.);
                next_e = command == "G92" || !relative ? value : e + value;
                has_e = true;
            }
        }
        if (command != "G92" && has_e && (next_x != current_x || next_y != current_y)) {
            REQUIRE(source != std::numeric_limits<std::size_t>::max());
            source_e += next_e - e;
            ++motions; ++source_motions;
            source_feedrates.push_back(current_feedrate);
        }
        if (has_f && line.find(";_EXTRUDE_SET_SPEED") != std::string::npos)
            ++generated_rate_blocks;
        current_x = next_x; current_y = next_y; e = next_e;
    }
    CHECK(completed == 2 * increments.size());
    CHECK(long_split_sources > 0);
    CHECK(current_x == Approx(x).margin(1e-9));
    CHECK(current_y == 0.);
    if (segment_length < 1.) CHECK(motions > completed); // Actual PE splitting stayed enabled.
    CHECK(generated_rate_blocks >= completed);
}

TEST_CASE("Pressure equalization preserves unknown Z and honors external-only smoothing",
          "[FlushReceiver][Integration][PEExtrusionConservation][PEZState]")
{
    const bool external_only = GENERATE(false, true);
    const auto role = GENERATE(erInternalInfill, erExternalPerimeter, erOverhangPerimeter);
    const std::string coordinate_command = GENERATE("G28", "M400", "T0", "G92 Z0");
    CAPTURE(external_only, int(role), coordinate_command);
    GCodeConfig config;
    config.apply(DynamicPrintConfig::full_print_config(), true);
    config.filament_diameter.values = {1.75};
    config.use_relative_e_distances.value = true;
    config.extrusion_rate_smoothing_external_perimeter_only.value = external_only;
    config.max_volumetric_extrusion_rate_slope.value = 10.;
    config.max_volumetric_extrusion_rate_slope_segment_length.value = .5;
    const bool smoothed = !external_only || role != erInternalInfill;
    std::ostringstream input;
    input << "G1 X0 Y0 Z0 F600\n;_EXTRUSION_ROLE:" << int(role) << '\n'
          << "G1 F600 ;_EXTRUDE_SET_SPEED\nG1 X1 Y0 E0.02\n"
          << coordinate_command << '\n'
          << "; PE_TARGET_BEGIN\nG1 F6000 ;_EXTRUDE_SET_SPEED\nG1 X21 Y0 Z0 E0.66667\n"
          << "; PE_TARGET_END\nG1 F600 ;_EXTRUDE_SET_SPEED\nG1 X22 Y0 E0.02\n"
          << "G1 F6000 ;_EXTRUDE_SET_SPEED\nG1 X42 Y0 E0.66667\n"
          << "G1 F600 ;_EXTRUDE_SET_SPEED\nG1 X43 Y0 E0.02\n;_EXTRUDE_END\n";
    PressureEqualizer equalizer(config);
    REQUIRE(equalizer.process_layer(LayerResult{input.str(), 0, false, true}).nop_layer_result);
    const auto output = equalizer.process_layer(LayerResult::make_nop_layer_result());
    REQUIRE_FALSE(output.nop_layer_result);
    INFO(output.gcode);
    const auto begin = output.gcode.find("; PE_TARGET_BEGIN\n");
    const auto end = output.gcode.find("; PE_TARGET_END\n");
    REQUIRE(begin != std::string::npos);
    REQUIRE(end != std::string::npos);
    REQUIRE(end > begin);
    std::istringstream lines(output.gcode.substr(begin, end - begin));
    std::string line;
    std::size_t extrusion_moves = 0, z_fields = 0;
    long long e_units = 0;
    double last_x = 1.;
    while (std::getline(lines, line)) {
        std::istringstream words(line.substr(0, line.find(';')));
        std::string command, word;
        words >> command;
        if (command != "G1") continue;
        bool has_e = false, has_x = false, has_y = false;
        double next_x = last_x;
        while (words >> word) {
            if (word.size() < 2) continue;
            const double value = std::stod(word.substr(1));
            if (word.front() == 'X') { has_x = true; next_x = value; }
            if (word.front() == 'Y') { has_y = true; CHECK(value == 0.); }
            if (word.front() == 'Z') { ++z_fields; CHECK(value == 0.); }
            if (word.front() == 'E') {
                has_e = true;
                e_units += std::llround(value * 100000.);
            }
            if (word.front() == 'F' && smoothed) {
                CHECK(value >= 60.);
                CHECK(std::fmod(value, 60.) == 0.);
            }
        }
        if (has_e) {
            CHECK(has_x);
            CHECK(has_y); // Explicit repeated XY fields survive rewriting.
            CHECK(next_x > last_x);
            ++extrusion_moves;
        }
        last_x = next_x;
    }
    CHECK(e_units == 66667);
    CHECK(last_x == 21.);
    CHECK(z_fields == (smoothed && coordinate_command == "G92 Z0" ? 0 : 1));
    if (smoothed) CHECK(extrusion_moves > 1);
    else CHECK(extrusion_moves == 1);
}


DynamicPrintConfig partition_three_material_config(DynamicPrintConfig config)
{
    config.set_num_filaments(3);
    config.set_deserialize_strict("filament_type", "PLA;PLA;PLA");
    config.set_deserialize_strict("filament_diameter", "1.75,1.75,1.75");
    config.set_deserialize_strict("filament_colour", "#FFFFFF;#FF0000;#0000FF");
    config.set_deserialize_strict("filament_map", "1,1,1");
    config.set_deserialize_strict("filament_map_2", "0,0,0");
    config.set_deserialize_strict("filament_flow_ratio", "1,1,1");
    config.set_deserialize_strict("flush_volumes_matrix", "0,1,1,1,0,1,1,1,0");
    config.set_deserialize_strict("transmittance_matrix", "0,0.8,0.8,0.8,0,0.8,0.8,0.8,0");
    return config;
}


TEST_CASE("Regional model quotas survive source order and aggregate independent instances",
          "[FlushReceiver][Integration][ModelRegionIntegration]")
{
    auto config = serialization_growth_config(false);
    config.set_deserialize_strict("flush_volumes_matrix", "0,25,25,0");
    config.set_deserialize_strict("sparse_infill_density", "40%");
    config.set_deserialize_strict("minimum_skeleton_infill_density", "40%");
    ReceiverPrintFixture fixture(config, false);
    const auto contexts = FlushReceiver::density_planning_layers(fixture.print, fixture.print.tool_ordering());
    std::size_t checked = 0;
    for (const auto& context : contexts) {
        LockedZagSkeletonGroupsByRegion groups;
        for (const Layer* layer : context.model_layers()) {
            const bool first = layer->object() == fixture.print.objects().front();
            for (const auto* region : layer->regions())
                groups[region] = first ? std::vector<LockedZagSkeletonMetrics>{{20., 2., 8}, {40., 4., 8}} :
                                        std::vector<LockedZagSkeletonMetrics>{{200., 20., 8}};
        }
        const auto plan = context.evaluate(groups);
        if (plan.transitions.empty() || plan.transitions.front().receivers.empty()) continue;
        // First object has 2 instances * (2 + 4) mm3. Second object has 20.
        // Neither host alone covers Q=25: choose all 20 from the later object,
        // and only 5 from the earlier one, despite visiting that one first.
        const auto& event = plan.transitions.front();
        REQUIRE(event.required_mm3 == 25.);
        double early = 0., late = 0.;
        std::set<std::size_t> early_instances, early_sources;
        for (const auto& receiver : event.receivers) {
            REQUIRE(receiver.kind == FlushReceiver::ReceiverKind::Skeleton);
            if (receiver.object == fixture.print.objects().front()) {
                early += receiver.credit_mm3;
                early_instances.insert(receiver.instance_id);
                early_sources.insert(receiver.source_entity_index);
            } else {
                late += receiver.credit_mm3;
            }
        }
        CHECK(early == Approx(5.).margin(.01));
        CHECK(late == Approx(20.).margin(.01));
        CHECK(early_instances == std::set<std::size_t>{0});
        CHECK(early_sources == std::set<std::size_t>{0, 1});
        CHECK(event.external_mm3 == 0.);
        CHECK(event.remaining_credit_mm3() == 0.);
        auto insufficient = groups;
        for (auto& region : insufficient)
            for (auto& metrics : region.second) metrics.extrusion_volume_mm3 *= .1;
        const auto short_plan = context.evaluate(insufficient);
        REQUIRE_FALSE(short_plan.transitions.empty());
        CHECK(short_plan.transitions.front().external_mm3 > 21.);
        // Reordered regional quotas and source-order ledger sums must close
        // exactly, including fractional capacities; a sub-ulp debt can still
        // trigger a printer's full outside-station macro.
        for (unsigned variation = 1; variation <= 32; ++variation) {
            auto fractional = groups;
            for (auto& region : fractional)
                for (auto& metrics : region.second)
                    metrics.extrusion_volume_mm3 *= 1. + double((variation * 73) % 97) * .0001;
            const auto fractional_plan = context.evaluate(fractional);
            REQUIRE_FALSE(fractional_plan.transitions.empty());
            CHECK(fractional_plan.transitions.front().external_mm3 == 0.);
            CHECK(fractional_plan.transitions.front().remaining_credit_mm3() == 0.);
        }
        ++checked;
    }
    REQUIRE(checked > 0);
    // Simulated quotas are read-only; the actual plan still exports with
    // exact-once fragments, normal tails and per-instance E receipts.
    check_budget(fixture.print);
    ExportedGCode output;
    output.run(fixture.print);
    check_actual_template_routes(output, fixture.print);
}

TEST_CASE("Multiple changes reuse disjoint portions of one native model source",
          "[FlushReceiver][Integration][ReceiverPartition]")
{
    auto config = serialization_growth_config(false);
    config.set_deserialize_strict("flush_volumes_matrix", "0,1,1,0");
    config.set_deserialize_strict("sparse_infill_density", "40%");
    config.set_deserialize_strict("minimum_skeleton_infill_density", "40%");
    config = partition_three_material_config(config);
    const bool unequal_flow = GENERATE(false, true);
    if (unequal_flow) config.set_deserialize_strict("filament_flow_ratio", "0.92,1.08,1.01");
    ReceiverPrintFixture fixture(config, false);
    check_budget(fixture.print);
    std::size_t shared_sources = 0;
    for (const auto& tools : fixture.print.tool_ordering()) {
        std::map<std::tuple<const PrintObject*, std::size_t, const ExtrusionEntity*>, std::set<unsigned>> owners;
        for (const auto& event : tools.wiping_extrusions().flush_receiver_plan().transitions)
            for (const auto& receiver : event.receivers)
                if (receiver.kind == FlushReceiver::ReceiverKind::Skeleton)
                    owners[{receiver.object, receiver.instance_id, receiver.entity}].insert(event.new_filament_id);
        for (const auto& item : owners) shared_sources += item.second.size() > 1;
    }
    REQUIRE(shared_sources > 0);
    for (const auto& tools : fixture.print.tool_ordering())
        REQUIRE(FlushReceiver::validate_receiver_partitions(fixture.print, tools, tools.wiping_extrusions().flush_receiver_plan()));
    ExportedGCode output;
    output.run(fixture.print);
    check_actual_template_routes(output, fixture.print);
    ExportedGCode repeat;
    repeat.run(fixture.print);
    CHECK(repeat.receiver_markers() == output.receiver_markers());
    CHECK(sum_volumes(repeat.result.print_statistics.model_volumes_per_extruder) ==
        Approx(sum_volumes(output.result.print_statistics.model_volumes_per_extruder)).margin(.01));
}

TEST_CASE("Native support programs share complete ordered members between changes",
          "[FlushReceiver][Integration][ReceiverPartition]")
{
    const auto config = ordinary_shell_program_config(1, false, 2);
    OrdinaryShellPrintFixture fixture(partition_three_material_config(config));
    std::size_t shared_programs = 0;
    for (const auto& tools : fixture.print.tool_ordering()) {
        std::map<std::tuple<const PrintObject*, std::size_t, std::size_t>, std::set<unsigned>> owners;
        std::set<std::tuple<const PrintObject*, std::size_t, const ExtrusionEntity*>> members;
        for (const auto& event : tools.wiping_extrusions().flush_receiver_plan().transitions)
            for (const auto& receiver : event.receivers) {
                if (!FlushReceiver::is_support_program_source(receiver.support_source)) continue;
                owners[{receiver.object, receiver.instance_id, receiver.support_program_id}].insert(event.new_filament_id);
                for (const auto& member : receiver.support_members)
                    REQUIRE(members.insert({receiver.object, receiver.instance_id, member.entity}).second);
            }
        for (const auto& item : owners) shared_programs += item.second.size() > 1;
    }
    REQUIRE(shared_programs > 0);
    const auto expected = program_export_expectation(fixture.print);
    ExportedGCode output;
    output.run(fixture.print);
    check_actual_template_routes(output, fixture.print);
    check_tree_program_export(output, expected);
    ExportedGCode repeat;
    repeat.run(fixture.print);
    check_tree_program_export(repeat, expected);
    refund_all_test_receivers(fixture.print);
    ExportedGCode normal;
    normal.run(fixture.print);
    check_ordinary_shell_totals(output, normal);
}


TEST_CASE("Partition intervals conserve geometry and keep native support boundaries", "[FlushReceiver][ReceiverPartitionGeometry]")
{
    ExtrusionPath model(erInternalInfill, 1., .4f, .2f);
    model.set_locked_zag_skeleton(true);
    model.polyline = Polyline({Point::new_scale(0., 0.), Point::new_scale(50., 0.), Point::new_scale(50., 50.)});
    const auto original = model.polyline.points;
    const auto a = FlushReceiver::receiver_source_interval(model, 0., 30.);
    const auto b = FlushReceiver::receiver_source_interval(model, 30., 70.);
    const auto c = FlushReceiver::receiver_source_interval(model, 70., 100.);
    REQUIRE(a); REQUIRE(b); REQUIRE(c);
    CHECK(a->total_volume() == Approx(30.));
    CHECK(b->total_volume() == Approx(40.));
    CHECK(c->total_volume() == Approx(30.));
    CHECK(a->last_point() == b->first_point());
    CHECK(b->last_point() == c->first_point());
    CHECK(model.polyline.points == original);
    CHECK_FALSE(FlushReceiver::receiver_source_interval(model, 70., 30.));
    CHECK_FALSE(FlushReceiver::receiver_source_interval(model, 0., std::numeric_limits<double>::quiet_NaN()));
    ExtrusionPath support(erSupportMaterial, 1., .4f, .2f);
    support.polyline = Polyline({Point::new_scale(0., 0.), Point::new_scale(10., 0.)});
    CHECK_FALSE(FlushReceiver::receiver_source_interval(support, 0., 5.));
    ExtrusionEntityCollection roots;
    for (int i = 0; i != 3; ++i) roots.append(support);
    CHECK(FlushReceiver::receiver_source_interval_end(roots, 0., 12., false) == Approx(20.));
    const auto whole_lines = FlushReceiver::receiver_source_interval(roots, 0.,
        FlushReceiver::receiver_source_interval_end(roots, 0., 12., false));
    REQUIRE(whole_lines);
    CHECK(whole_lines->total_volume() == Approx(20.));
    roots.no_sort = true;
    CHECK(FlushReceiver::receiver_source_interval_end(roots, 0., 12., false) == Approx(30.));
    ExtrusionLoop loop;
    support.polyline = Polyline({Point::new_scale(0., 0.), Point::new_scale(10., 0.), Point::new_scale(0., 0.)});
    loop.paths.push_back(support);
    CHECK(FlushReceiver::receiver_source_interval_end(loop, 0., 3., false) == Approx(20.));
    CHECK_FALSE(FlushReceiver::receiver_source_interval(loop, 0., 3.));
}

TEST_CASE("Fragment validation rejects overlap missing tails and late partial preflight failures", "[FlushReceiver][Integration][ReceiverPartitionValidation]")
{
    auto config = partition_three_material_config(serialization_growth_config(false));
    config.set_deserialize_strict("sparse_infill_density", "40%");
    config.set_deserialize_strict("minimum_skeleton_infill_density", "40%");
    ReceiverPrintFixture fixture(config, false);
    std::size_t tested = 0;
    for (const auto& tools : fixture.print.tool_ordering()) {
        auto& live = const_cast<FlushReceiver::LayerPlan&>(tools.wiping_extrusions().flush_receiver_plan());
        if (live.remainders.empty()) continue;
        REQUIRE(FlushReceiver::validate_receiver_partitions(fixture.print, tools, live));
        auto bad = live;
        bad.remainders.pop_back();
        CHECK_FALSE(FlushReceiver::validate_receiver_partitions(fixture.print, tools, bad));
        bad = live;
        bad.remainders.back().source_begin_mm3 -= .01;
        CHECK_FALSE(FlushReceiver::validate_receiver_partitions(fixture.print, tools, bad));
        // This field is checked by GCode's source qualification, after the
        // geometric partition has passed. No accepted prefix may hide its gap.
        for (auto& event : live.transitions)
            for (auto& receiver : event.receivers)
                if (receiver.output && receiver.fragment_id == 0) {
                    receiver.support_program_fingerprint = 1;
                    ++tested;
                }
    }
    REQUIRE(tested > 0);
    ExportedGCode received;
    received.run(fixture.print);
    refund_all_test_receivers(fixture.print);
    ExportedGCode normal;
    normal.run(fixture.print);
    CHECK(sum_volumes(received.result.print_statistics.model_volumes_per_extruder) ==
          Approx(sum_volumes(normal.result.print_statistics.model_volumes_per_extruder)).margin(.02));
}


TEST_CASE("Fractional native support volumes retain complete suffix lines", "[FlushReceiver][ReceiverPartitionGeometry]")
{
    ExtrusionPath first(erSupportMaterial, .03, .4f, .2f);
    first.polyline = Polyline({Point(0, 0), Point(coord_t(100000), 0)});
    ExtrusionPath second = first;
    second.polyline = Polyline({Point(0, coord_t(100000)), Point(coord_t(1000000), coord_t(100000))});
    ExtrusionEntityCollection source;
    source.append(first); source.append(second);
    const double cut = first.total_volume();
    const auto prefix = FlushReceiver::receiver_source_interval(source, 0., cut);
    const auto suffix = FlushReceiver::receiver_source_interval(source, cut, source.total_volume());
    REQUIRE(prefix);
    REQUIRE(suffix);
    CHECK(prefix->total_volume() + suffix->total_volume() == Approx(source.total_volume()).margin(1e-10));
    CHECK(suffix->first_point() == second.first_point());
    CHECK(suffix->last_point() == second.last_point());
}


namespace {
DynamicPrintConfig mixed_receiver_config(bool sublayers)
{
    auto config = joint_density_config();
    config.set_deserialize_strict("filament_colour", "#202020;#FFFFFF");
    config.set_deserialize_strict("mixed_filament_definitions", "1,2,1,1,50,0,g,w,m2");
    config.set_deserialize_strict("enable_mixed_color_sublayer", sublayers ? "1" : "0");
    config.set_deserialize_strict("flush_volumes_matrix", "0,20,20,0");
    return config;
}

// The two mixed cubes occupy x=120..130 and x=140..150; every ordinary
// model/support source is to their left. Compare actual parsed deposition,
// including the upper mixed pass that shares nominal Z with ordinary paths.
std::map<std::pair<unsigned, long long>, double> mixed_cube_deposition(const ExportedGCode& output)
{
    std::map<std::pair<unsigned, long long>, double> result;
    for (const auto& move : output.result.moves)
        if (move.type == EMoveType::Extrude && move.position.x() > 115.f && move.position.x() < 155.f &&
            move.position.y() > 25.f && move.position.y() < 45.f &&
            (move.extrusion_role == erPerimeter || move.extrusion_role == erExternalPerimeter ||
             move.extrusion_role == erInternalInfill || move.extrusion_role == erSolidInfill ||
             move.extrusion_role == erTopSolidInfill || move.extrusion_role == erSkinInfill)) {
            CHECK(move.flush_receiver_kind == 0);
            result[{move.extruder_id, std::llround(double(move.position.z()) * 100000.)}] += move.delta_extruder;
        }
    return result;
}

void apply_mixed_model(ReceiverPrintFixture& fixture, const DynamicPrintConfig& config)
{
    fixture.model.objects[1]->volumes[0]->config.set_key_value("extruder", new ConfigOptionInt(3));
    fixture.model.objects[1]->add_instance()->set_offset(Vec3d(140., 30., 0.));
    fixture.print.apply(fixture.model, config);
    fixture.print.process();
    REQUIRE(fixture.print.mixed_filament_manager().enabled_count() > 0);
}
}

TEST_CASE("Unused mixed definitions retain ordinary support receivers", "[FlushReceiver][Integration][MixedReceiver]")
{
    ReceiverPrintFixture fixture(mixed_receiver_config(true));
    REQUIRE(fixture.print.mixed_filament_manager().enabled_count() > 0);
    CHECK(check_budget(fixture.print).support > 0.);
    for (const LayerTools& tools : fixture.print.tool_ordering())
        CHECK(tools.mixed_sub_layer_groups.empty());
    ExportedGCode output;
    output.run(fixture.print);
    CHECK(output.receiver_markers() > 0);
}

TEST_CASE("Mixed projects lend ordinary sources only in full height windows", "[FlushReceiver][Integration][MixedReceiver]")
{
    const bool sublayers = GENERATE(false, true);
    ReceiverPrintFixture fixture(receiver_config());
    auto config = mixed_receiver_config(sublayers);
    config.set_deserialize_strict("flush_volumes_matrix", "0,35,35,0");
    apply_mixed_model(fixture, config);
    REQUIRE(FlushReceiver::global_eligibility(fixture.print));
    const Budget budget = check_budget(fixture.print);
    CHECK(budget.support > 0.);
    CHECK(budget.skeleton > 0.);
    std::size_t mixed_events = 0, early_transitions = 0, ordinary_model_receivers = 0;
    unsigned previous = fixture.print.tool_ordering().first_extruder();
    for (const LayerTools& tools : fixture.print.tool_ordering()) {
        const auto& plan = tools.wiping_extrusions().flush_receiver_plan();
        std::size_t transition_index = 0;
        if (!tools.mixed_sub_layer_groups.empty()) ++mixed_events;
        for (std::size_t position = 0; position < tools.extruders.size(); ++position) {
            const auto incoming = tools.extruders[position];
            REQUIRE(incoming < 2);
            if (previous != incoming) {
                REQUIRE(transition_index < plan.transitions.size());
                const auto& transition = plan.transitions[transition_index++];
                CHECK(transition.old_filament_id == previous);
                CHECK(transition.new_filament_id == incoming);
                bool lower_pending = false;
                for (const auto& group : tools.mixed_sub_layer_groups)
                    for (std::size_t i = 0; i + 1 < group.components_0based.size(); ++i) {
                        const auto where = std::find(tools.extruders.begin(), tools.extruders.end(), group.components_0based[i]);
                        if (std::size_t(where - tools.extruders.begin()) >= position) lower_pending = true;
                    }
                if (lower_pending) {
                    ++early_transitions;
                    CHECK(transition.receivers.empty());
                    CHECK(transition.external_mm3 == Approx(transition.required_mm3));
                }
                for (const auto& receiver : transition.receivers)
                    if (receiver.kind == FlushReceiver::ReceiverKind::Skeleton) {
                        if (!tools.mixed_sub_layer_groups.empty()) {
                            CHECK(receiver.object == fixture.print.objects()[0]);
                            ++ordinary_model_receivers;
                        }
                        CHECK(tools.mixed_group_by_slot(tools.sparse_infill_filament(receiver.region->region())) == nullptr);
                    }
            }
            previous = incoming;
        }
        CHECK(transition_index == plan.transitions.size());
    }
    if (sublayers) {
        CHECK(mixed_events > 0);
        CHECK(early_transitions > 0);
        CHECK(ordinary_model_receivers > 0);
    } else CHECK(mixed_events == 0);
    const auto contexts = FlushReceiver::density_planning_layers(fixture.print, fixture.print.tool_ordering());
    REQUIRE_FALSE(contexts.empty());
    for (const auto& context : contexts) {
        const auto* tools = &fixture.print.tool_ordering().tools_for_layer(context.print_z());
        REQUIRE(tools != nullptr);
        for (const auto* region : context.model_regions())
            CHECK(tools->mixed_group_by_slot(tools->sparse_infill_filament(region->region())) == nullptr);
        for (const auto& transition : context.evaluate_current_model().transitions)
            if (!tools->mixed_sub_layer_groups.empty())
                CHECK(transition.new_filament_id == 1);
    }
    ExportedGCode output;
    output.run(fixture.print);
    CHECK(output.receiver_markers() == budget.receivers);
    CHECK(output.external_mm3() + .001 * budget.transitions >= budget.external);
    CHECK(sum_volumes(output.result.print_statistics.support_receiver_volumes_per_extruder) > 0.);
    CHECK(sum_volumes(output.result.print_statistics.skeleton_receiver_volumes_per_extruder) > 0.);
    if (sublayers) {
        const auto actual = mixed_cube_deposition(output);
        REQUIRE_FALSE(actual.empty());
        auto reference_config = config;
        reference_config.set_deserialize_strict("flush_volumes_matrix", "0,0,0,0");
        Print reference;
        reference.apply(fixture.model, reference_config);
        reference.set_status_silent();
        reference.process();
        CHECK(ordinary_support_geometry(reference) == ordinary_support_geometry(fixture.print));
        ExportedGCode reference_output;
        reference_output.run(reference);
        const auto expected = mixed_cube_deposition(reference_output);
        REQUIRE(actual.size() == expected.size());
        for (const auto& entry : expected) {
            const auto found = actual.find(entry.first);
            REQUIRE(found != actual.end());
            // Only serialized E rounding can vary with the preceding receiver.
            CHECK(found->second == Approx(entry.second).margin(.002));
        }
    }
}


TEST_CASE("Full height receivers wait for lower passes of every mixed group", "[FlushReceiver][MixedReceiver]")
{
    LayerTools tools(.4);
    tools.layer_height = .2;
    tools.num_physical = 4;
    tools.extruders = {0, 1, 2, 3};
    tools.raw_mixed_filament_ids_0based = {4, 5};
    LayerTools::MixedSubLayerGroup first;
    first.mixed_slot_0based = 4;
    first.components_0based = {0, 1};
    first.sub_heights = {.05, .15};
    auto second = first;
    second.mixed_slot_0based = 5;
    second.components_0based = {2, 3};
    tools.mixed_sub_layer_groups = {first, second};
    CHECK_FALSE(FlushReceiver::full_height_receiver_window(tools, 0));
    // Tool 1 tops its own stack, but another region still has a lower pass.
    CHECK_FALSE(FlushReceiver::full_height_receiver_window(tools, 1));
    CHECK_FALSE(FlushReceiver::full_height_receiver_window(tools, 2));
    CHECK(FlushReceiver::full_height_receiver_window(tools, 3));
    CHECK_FALSE(FlushReceiver::full_height_receiver_window(tools, 4));
    SECTION("Resolved whole-layer cadence supplies ordinary full-height paths") {
        tools.mixed_sub_layer_groups.clear();
        tools.mixed_filament_resolution = {{4, 0}, {5, 2}};
        CHECK(FlushReceiver::full_height_receiver_window(tools, 0));
        CHECK(FlushReceiver::full_height_receiver_window(tools, 1));
    }
    SECTION("Unresolved virtual slots have no execution evidence") {
        tools.mixed_sub_layer_groups.clear();
        CHECK_FALSE(FlushReceiver::full_height_receiver_window(tools, 3));
    }
    SECTION("A changed physical order cannot reuse the frozen window") {
        tools.extruders = {3, 2, 1, 0};
        CHECK_FALSE(FlushReceiver::full_height_receiver_window(tools, 0));
    }
    SECTION("Malformed stacks cannot masquerade as nominal-height paths") {
        tools.mixed_sub_layer_groups[1].sub_heights = {.05, .10};
        CHECK_FALSE(FlushReceiver::full_height_receiver_window(tools, 3));
    }
}


TEST_CASE("Mixed projects retain the effective interface-only material restriction", "[FlushReceiver][Integration][MixedReceiver]")
{
    auto config = mixed_receiver_config(false);
    config.set_deserialize_strict("support_interface_filament", "3");
    config.set_deserialize_strict("support_interface_not_for_body", "1");
    ReceiverPrintFixture fixture(config);
    REQUIRE(fixture.print.mixed_filament_manager().enabled_count() > 0);
    // Native config normalization may replace an out-of-range virtual support
    // assignment. Check the effective assignment used by native G-code dispatch.
    REQUIRE(fixture.print.objects()[0]->config().support_interface_filament.value > 0);
    REQUIRE(fixture.print.objects()[0]->config().support_interface_not_for_body.value);
    for (const LayerTools& tools : fixture.print.tool_ordering())
        for (const auto& transition : tools.wiping_extrusions().flush_receiver_plan().transitions)
            for (const auto& receiver : transition.receivers)
                if (receiver.kind == FlushReceiver::ReceiverKind::SupportBody)
                    CHECK(transition.new_filament_id != tools.support_filament(
                        receiver.object->config().support_interface_filament.value));
    ExportedGCode output;
    output.run(fixture.print);
    CHECK(output.external_mm3() + .001 * check_budget(fixture.print).transitions >= check_budget(fixture.print).external);
}

TEST_CASE("Mixed sublayer infill alone leaves the complete cleaning budget outside", "[FlushReceiver][Integration][MixedReceiver]")
{
    ReceiverPrintFixture fixture(receiver_config(), false);
    auto config = mixed_receiver_config(true);
    config.set_deserialize_strict("enable_support", "0");
    for (auto* object : fixture.model.objects)
        object->volumes[0]->config.set_key_value("extruder", new ConfigOptionInt(3));
    fixture.print.apply(fixture.model, config);
    fixture.print.process();
    REQUIRE(FlushReceiver::global_eligibility(fixture.print));
    const auto budget = check_budget(fixture.print);
    CHECK(budget.receivers == 0);
    CHECK(budget.credit == 0.);
    for (const auto& context : FlushReceiver::density_planning_layers(fixture.print, fixture.print.tool_ordering()))
        CHECK(context.model_regions().empty());
    ExportedGCode output;
    output.run(fixture.print);
    CHECK(output.receiver_markers() == 0);
    CHECK(output.external_mm3() + .001 * budget.transitions >= budget.required);
}


TEST_CASE("Mixed sublayer dispatch preserves established instance order", "[FlushReceiver][Integration][MixedInstanceOrder]")
{
    auto config = mixed_receiver_config(true);
    config.set_deserialize_strict("enable_support", "0");
    config.set_deserialize_strict("print_order", "as_obj_list");
    ReceiverPrintFixture fixture(config, false, true, false, false, false, 1);
    for (ModelObject* object : fixture.model.objects)
        object->volumes[0]->config.set_key_value("extruder", new ConfigOptionInt(3));
    fixture.print.apply(fixture.model, config);
    fixture.print.process();
    REQUIRE(fixture.print.objects().size() == 2);

    // Intentionally request the opposite of pointer order. This must work for
    // either allocator layout, not just two lucky allocations in one run.
    const auto& objects = fixture.print.objects();
    const PrintObject* first = std::less<const PrintObject*>{}(objects[0], objects[1]) ? objects[1] : objects[0];
    for (const PrintObject* object : objects)
        for (const PrintInstance& instance : object->instances())
            const_cast<ModelInstance*>(instance.model_instance)->arrange_order = object == first ? 1 : 2;
    const bool first_is_right = first->instances().front().model_instance->get_offset().x() > 100.;
    REQUIRE(sort_object_instances_by_model_order(fixture.print).front()->print_object == first);
    ExportedGCode output;
    output.run(fixture.print);
    struct Visit { bool first_right; bool left = false; bool right = false; };
    std::map<std::pair<unsigned, long long>, Visit> visits;
    for (const auto& move : output.result.moves) {
        if (move.type != EMoveType::Extrude || move.position.z() < .3f ||
            move.position.y() < 25.f || move.position.y() > 50.f ||
            move.position.x() < 25.f || move.position.x() > 135.f)
            continue;
        const bool right = move.position.x() > 100.f;
        const auto key = std::make_pair(unsigned(move.extruder_id), std::llround(double(move.position.z()) * 100000.));
        auto& visit = visits.emplace(key, Visit{right}).first->second;
        if (right) visit.right = true;
        else visit.left = true;
    }
    std::size_t compared = 0;
    for (const auto& entry : visits)
        if (entry.second.left && entry.second.right) {
            CHECK(entry.second.first_right == first_is_right);
            ++compared;
        }
    CHECK(compared > 10);
}

TEST_CASE("Deleting a sliced shared support owner leaves surviving objects usable",
          "[FlushReceiver][Integration][SharedSupportLifetime]")
{
    const std::string operation = GENERATE("delete_owner", "delete_follower", "replace_owner", "delete_all");
    const std::string style = GENERATE("tree_slim", "organic", "ordinary");
    INFO("operation=" << operation << " style=" << style);
    auto config = style == "ordinary" ? ordinary_shell_program_config(1) : all_native_tree_style_config(style.c_str(), .25);
    config.set_deserialize_strict("change_filament_gcode", receiver_change_template);
    OrdinaryShellPrintFixture fixture(config, false, true);
    const auto follower_it = std::find_if(fixture.print.objects().begin(), fixture.print.objects().end(),
        [](const PrintObject* object) { return object->get_shared_support_object() != nullptr; });
    REQUIRE(follower_it != fixture.print.objects().end());
    PrintObject* follower = *follower_it;
    PrintObject* owner = follower->get_shared_support_object();
    REQUIRE(follower->get_shared_object() == nullptr);
    REQUIRE_FALSE(owner->support_layers().empty());
    REQUIRE(follower->support_layers().front() == owner->support_layers().front());
    ExportedGCode before;
    before.run(fixture.print);
    REQUIRE(before.receiver_markers() > 0);

    // Returning to Prepare without edits must preserve the existing slice.
    CHECK(fixture.print.apply(fixture.model, config) == Print::APPLY_STATUS_UNCHANGED);
    CHECK(follower->get_shared_support_object() == owner);
    REQUIRE(owner->is_step_done(posSupportMaterial));
    const Model saved = fixture.model;
    if (operation == "delete_all") fixture.model.clear_objects();
    else if (operation == "replace_owner") {
        const auto it = std::find_if(fixture.model.objects.begin(), fixture.model.objects.end(),
            [&](const ModelObject* object) { return object->id() == owner->model_object()->id(); });
        REQUIRE(it != fixture.model.objects.end());
        for (auto* instance : (*it)->instances) instance->set_scaling_factor(Vec3d(1.05, 1., 1.));
        (*it)->invalidate_bounding_box();
    } else {
        const ObjectID removed_id = (operation == "delete_owner" ? owner : follower)->model_object()->id();
        REQUIRE(fixture.model.delete_object(removed_id));
    }
    fixture.print.apply(fixture.model, config);
    if (operation == "delete_all") {
        REQUIRE(fixture.print.objects().empty());
        fixture.model.assign_copy(saved);
        fixture.print.apply(fixture.model, config);
    }
    REQUIRE(fixture.print.objects().size() == (operation == "delete_owner" || operation == "delete_follower" ? 2 : 3));
    for (const PrintObject* object : fixture.print.objects()) {
        const auto* shared = object->get_shared_support_object();
        REQUIRE((shared == nullptr || std::find(fixture.print.objects().begin(), fixture.print.objects().end(), shared)
            != fixture.print.objects().end()));
        for (const auto* layer : object->support_layers())
            REQUIRE((layer->object() == object || layer->object() == shared));
    }
    fixture.print.process();
    REQUIRE(check_budget(fixture.print).support > 0.);
    ExportedGCode after;
    after.run(fixture.print);
    REQUIRE(after.receiver_markers() > 0);
    CHECK(sum_volumes(after.result.print_statistics.support_volumes_per_extruder) > 0.);
    if (operation == "delete_owner" || operation == "delete_follower") {
        CHECK(sum_volumes(after.result.print_statistics.support_volumes_per_extruder) <
              sum_volumes(before.result.print_statistics.support_volumes_per_extruder));
        // Undo deletion follows the same apply/process/export path with the old IDs.
        fixture.model.assign_copy(saved);
        fixture.print.apply(fixture.model, config);
        fixture.print.process();
        ExportedGCode restored;
        restored.run(fixture.print);
        CHECK(restored.receiver_markers() > 0);
        CHECK(sum_volumes(restored.result.print_statistics.support_volumes_per_extruder) ==
              Approx(sum_volumes(before.result.print_statistics.support_volumes_per_extruder)).margin(0.35));
    }
}

TEST_CASE("Deleting an owner also detaches fully shared model layers", "[FlushReceiver][Integration][SharedSupportLifetime]")
{
    auto config = all_native_tree_style_config("tree_slim", 60.);
    OrdinaryShellPrintFixture fixture(config, false, true);
    config.set_deserialize_strict("prime_tower_toolchange_at_start", "0");
    config.set_deserialize_strict("enable_prime_tower", "1");
    config.set_deserialize_strict("wipe_tower_x", "30");
    config.set_deserialize_strict("wipe_tower_y", "30");
    fixture.print.apply(fixture.model, config);
    fixture.print.process();
    const auto follower = std::find_if(fixture.print.objects().begin(), fixture.print.objects().end(),
        [](const PrintObject* object) { return object->get_shared_object() != nullptr; });
    REQUIRE(follower != fixture.print.objects().end());
    REQUIRE_FALSE((*follower)->layers().empty());
    const ObjectID owner_id = (*follower)->get_shared_object()->model_object()->id();
    REQUIRE(fixture.model.delete_object(owner_id));
    fixture.print.apply(fixture.model, config);
    REQUIRE(fixture.print.objects().size() == 2);
    for (const PrintObject* object : fixture.print.objects()) {
        REQUIRE(object->get_shared_object() == nullptr);
        REQUIRE(object->get_shared_support_object() == nullptr);
        for (const auto* layer : object->layers()) REQUIRE(layer->object() == object);
        for (const auto* layer : object->support_layers()) REQUIRE(layer->object() == object);
    }
    fixture.print.process();
    ExportedGCode after;
    after.run(fixture.print);
    CHECK(sum_volumes(after.result.print_statistics.support_volumes_per_extruder) > 0.);
    CHECK(sum_volumes(after.result.print_statistics.model_volumes_per_extruder) > 0.);
}


TEST_CASE("Native arc support remains credited through serialized export", "[FlushReceiver][Integration][ReceiverArcExport]")
{
    const char* style = GENERATE("default", "tree_slim", "tree_hybrid");
    INFO("arc support style=" << style);
    auto config = all_native_tree_style_config(style, .25);
    config.set_deserialize_strict("enable_arc_fitting", "1");
    ReceiverPrintFixture fixture(config);
    const auto budget = check_budget(fixture.print);
    REQUIRE(budget.support > 0.);
    const auto expected = program_export_expectation(fixture.print);
    const auto original = tree_geometry_signature(fixture.print);
    ExportedGCode output;
    output.run(fixture.print);
    check_tree_program_export(output, expected);
    CHECK(tree_geometry_signature(fixture.print) == original);
    std::size_t receiver_arcs = 0;
    bool receiving = false;
    std::istringstream lines(output.text);
    std::string line;
    double x = 0., y = 0.;
    while (std::getline(lines, line)) {
        if (line.find("; FLUSH_RECEIVER_START ") == 0) receiving = true;
        if (line.find("; FLUSH_RECEIVER_END") == 0) receiving = false;
        std::istringstream words(line.substr(0, line.find(';')));
        std::string command, word;
        words >> command;
        if (command != "G0" && command != "G1" && command != "G2" && command != "G3") continue;
        const double previous_x = x, previous_y = y;
        bool extruding = false;
        while (words >> word) {
            if (word[0] == 'X') x = std::stod(word.substr(1));
            if (word[0] == 'Y') y = std::stod(word.substr(1));
            if (word[0] == 'E') extruding = true;
        }
        if (receiving && extruding && (command == "G2" || command == "G3")) {
            ++receiver_arcs;
            CHECK((x != previous_x || y != previous_y));
        }
    }
    REQUIRE(receiver_arcs > 0);
    CHECK(check_budget(fixture.print).support == Approx(budget.support).margin(1e-6));
}


TEST_CASE("Pre-flush slowdown preserves fitted infill deposition and its volume boundary",
          "[FlushReceiver][Integration][PreFlushArcExport]")
{
    const bool relative_e = GENERATE(false, true);
    const double signed_angle = GENERATE(PI * .5, -PI * .5, PI * 1.5, -PI * 1.5);
    const double arc_volume = .08 * 4. * std::abs(signed_angle);
    const size_t volume_case = GENERATE(size_t(0), size_t(1), size_t(2), size_t(3), size_t(4), size_t(5), size_t(6));
    const double volumes[] = {0., .000001, .25, .65, 18., arc_volume, arc_volume - .000001};
    const double preflush = volumes[volume_case];
    CAPTURE(relative_e, signed_angle, preflush);
    auto config = receiver_config();
    for (const auto& setting : std::initializer_list<std::pair<const char*, const char*>>{
        {"enable_support", "0"}, {"enable_arc_fitting", "1"},
        {"sparse_infill_density", "40%"}, {"sparse_infill_speed", "100"},
        {"filament_max_volumetric_speed", "8,8"}, {"filament_pre_flush_speed_ratio", "20,20"},
        {"slow_down_for_layer_cooling", "0,0"}, {"small_area_infill_flow_compensation", "0"}})
        config.set_deserialize_strict(setting.first, setting.second);
    config.set_key_value("filament_pre_flush_volume", new ConfigOptionFloats({preflush, preflush}));
    config.set_deserialize_strict("use_relative_e_distances", relative_e ? "1" : "0");
    ReceiverPrintFixture fixture(config, false, true, false, false, false, 1);

    ExtrusionPath path(erInternalInfill, .08, .44f, .2f);
    for (int i = 0; i <= 12; ++i) {
        const double angle = signed_angle * double(i) / 12.;
        path.polyline.points.push_back(Point::new_scale(4. * std::cos(angle), 4. * std::sin(angle)));
    }
    const bool ccw = signed_angle > 0.;
    path.polyline.fitting_result.push_back({0, 12, ccw ? EMovePathType::Arc_move_ccw : EMovePathType::Arc_move_cw,
        ArcSegment(Point(0, 0), scale_(4.), path.first_point(), path.last_point(),
                   ccw ? ArcDirection::Arc_Dir_CCW : ArcDirection::Arc_Dir_CW)});
    path.polyline.points.push_back(path.last_point() + Point::new_scale(-4., 0.));
    path.polyline.fitting_result.push_back({12, 13, EMovePathType::Linear_move, {}});
    size_t paths = 0;
    for (auto* object : fixture.print.objects())
        for (auto* layer : object->layers())
            for (auto* region : layer->regions()) {
                region->fills.clear();
                ExtrusionEntityCollection group;
                group.no_sort = true;
                group.append(path);
                region->fills.append(std::move(group));
                ++paths;
            }
    REQUIRE(paths > 0);
    ExportedGCode output;
    output.run(fixture.print);

    bool relative = false, infill = false, flushing = false, slowing = false, expect_restored_speed = false;
    double x = 0., y = 0., e = 0., feed = 0., volume = 0., slow_volume = 0., requested = 0., arc_distance = 0.;
    double normal_feed = 0.;
    size_t arcs = 0, slow_arcs = 0, completed_slowdowns = 0, restored_speeds = 0;
    std::istringstream lines(output.text);
    std::string line;
    while (std::getline(lines, line)) {
        if (line.find("; CONFIG_BLOCK_START") == 0) break;
        if (line.find(";TYPE:") == 0) {
            infill = line.find(";TYPE:Sparse infill") == 0;
            if (!infill) expect_restored_speed = false;
        }
        if (line.find("; FLUSH_START") == 0) flushing = true;
        if (line.find("; FLUSH_END") == 0) flushing = false;
        if (line.find("; INFILL_START_SPEED_BEGIN volume_mm3=") == 0) {
            requested = std::stod(line.substr(line.find("volume_mm3=") + 11));
            slow_volume = 0.; slowing = true;
            normal_feed = feed;
            expect_restored_speed = false;
        }
        if (line.find("; INFILL_START_SPEED_END") == 0) {
            const auto remaining = line.find("remaining_volume_mm3=");
            if (remaining != std::string::npos) {
                CHECK(slow_volume == Approx(requested - std::stod(line.substr(remaining + 21))).margin(.0001));
            } else {
                // Sub-resolution splits finish the original arc at low speed;
                // emitting a same-endpoint G2/G3 would command a full circle.
                if (preflush == .000001) CHECK(slow_volume >= requested - .0001);
                else CHECK(slow_volume == Approx(requested).margin(.0001));
                ++completed_slowdowns;
                expect_restored_speed = true;
            }
            slowing = false;
        }
        std::istringstream words(line.substr(0, line.find(';')));
        std::string command, word;
        words >> command;
        if (command == "M82") relative = false;
        if (command == "M83") relative = true;
        if (command != "G0" && command != "G1" && command != "G2" && command != "G3" && command != "G92") continue;
        const double old_x = x, old_y = y;
        double de = 0., i = 0., j = 0.;
        while (words >> word) {
            if (word.size() < 2) continue;
            const double value = std::stod(word.substr(1));
            switch (word.front()) {
            case 'X': x = value; break;
            case 'Y': y = value; break;
            case 'I': i = value; break;
            case 'J': j = value; break;
            case 'F': feed = value; break;
            case 'E':
                if (command != "G92") de = relative ? value : value - e;
                e = command == "G92" || !relative ? value : e + value;
                break;
            default: break;
            }
        }
        if (command == "G92" || flushing || !infill || de <= 0.) continue;
        if (command == "G2" || command == "G3")
            REQUIRE((x != old_x || y != old_y));
        if (x == old_x && y == old_y) continue;
        const double deposited = de * fixture_filament_area;
        volume += deposited;
        if (expect_restored_speed && !slowing) {
            CHECK(feed == Approx(normal_feed).margin(.001));
            expect_restored_speed = false;
            ++restored_speeds;
        }
        if (slowing) {
            slow_volume += deposited;
            CHECK(feed <= 1200.01); // 8 mm3/s * 20% / .08 mm3/mm.
        }
        if (command == "G2" || command == "G3") {
            ++arcs;
            const double end_x = x - old_x - i, end_y = y - old_y - j;
            double sweep = std::atan2(-i * end_y + j * end_x, -i * end_x - j * end_y);
            if (command == "G3" && sweep < 0.) sweep += 2. * PI;
            if (command == "G2" && sweep > 0.) sweep -= 2. * PI;
            arc_distance += std::hypot(i, j) * std::abs(sweep);
            CHECK(std::hypot(i, j) == Approx(4.).margin(.002));
            CHECK(std::hypot(x - old_x - i, y - old_y - j) == Approx(4.).margin(.002));
            if (slowing) ++slow_arcs;
        }
    }
    CHECK(volume == Approx(double(paths) * .08 * (4. * std::abs(signed_angle) + 4.)).margin(paths * .0001));
    CHECK(arc_distance == Approx(double(paths) * 4. * std::abs(signed_angle)).margin(paths * .005));
    REQUIRE(arcs >= paths);
    if (preflush > 0.) REQUIRE(slow_arcs > 0);
    if (preflush > 0. && preflush < 1.) REQUIRE(completed_slowdowns > 0);
    if (preflush > 0. && preflush < arc_volume + .32 - .0001) REQUIRE(restored_speeds > 0);
}

TEST_CASE("One pre-flush allowance covers the 40 and 8 mm3 support handoffs", "[FlushReceiver][SharedPreFlush]")
{
    const bool short_support = GENERATE(false, true);
    InfillStartSpeed counter;
    counter.reset(18., 10., 20.);
    const double first = short_support ? 3. : 7.;
    const double second = short_support ? 5. : 33.;
    const auto a = counter.consume(first, first * 10., 100.);
    const auto b = counter.consume(second, second * 10., 100.);
    CHECK(first * a.fraction + second * b.fraction == Approx(short_support ? 8. : 18.));
    CHECK(a.speed == Approx(20.));
    CHECK(counter.remaining_volume() == Approx(short_support ? 10. : 0.));
    const double infill = short_support ? 92. : 60.;
    const auto c = counter.consume(infill, infill * 10., 100.);
    CHECK(infill * c.fraction == Approx(short_support ? 10. : 0.));
    CHECK_FALSE(counter.active());
}

TEST_CASE("No-tower receiver support and infill share the initial volume across exported tool changes",
          "[FlushReceiver][Integration][SharedPreFlush]")
{
    const char* style = GENERATE("ordinary", "tree_slim", "default", "tree_hybrid");
    const bool relative_e = GENERATE(false, true);
    const int mode = GENERATE(0, 1, 2, 3, 4);
    const double preflush = mode == 0 ? 0. : mode == 2 ? .5 : mode == 4 ? 100. : 18.;
    const bool enabled = preflush > 0. && mode != 3;
    CAPTURE(style, relative_e, preflush, enabled);
    auto config = std::string(style) == "ordinary" ? receiver_config() : all_native_tree_style_config(style, 40.);
    for (const auto& setting : std::initializer_list<std::pair<const char*, const char*>>{
        {"sparse_infill_density", "40%"}, {"minimum_skeleton_infill_density", "40%"},
        {"enable_arc_fitting", "1"}, {"flush_volumes_matrix", "0,20,20,0"},
        {"filament_max_volumetric_speed", "8,8"}, {"filament_pre_flush_speed_ratio", "20,20"},
        {"slow_down_for_layer_cooling", "0,0"}, {"small_area_infill_flow_compensation", "0"},
        {"retraction_length", "0.8"}, {"retract_length_toolchange", "1"}})
        config.set_deserialize_strict(setting.first, setting.second);
    config.set_deserialize_strict("change_filament_gcode", receiver_change_template);
    config.set_deserialize_strict("use_relative_e_distances", relative_e ? "1" : "0");
    config.set_key_value("filament_pre_flush_volume", new ConfigOptionFloats({preflush, preflush}));
    if (mode == 3) config.set_deserialize_strict("filament_pre_flush_speed_ratio", "0,0");
    ReceiverPrintFixture fixture(config);
    const auto budget = check_budget(fixture.print);
    REQUIRE(budget.support > 0.);
    REQUIRE(budget.skeleton > 0.);
    ExportedGCode output;
    output.run(fixture.print);

    struct Event { double support = 0., infill = 0., slow_support = 0., slow_infill = 0.; };
    std::vector<Event> events;
    bool relative = false, flushing = false, receiving_support = false, slowing = false;
    int tool = -1;
    std::string role;
    double x = 0., y = 0., e = 0., debt = 0., feed = 0.;
    size_t ordinary_support_moves = 0, interface_moves = 0, slow_support_arcs = 0;
    std::istringstream lines(output.text);
    std::string line;
    while (std::getline(lines, line)) {
        if (line.find("; CONFIG_BLOCK_START") == 0) break;
        if (line.find(";TYPE:") == 0) role = line.substr(6);
        if (line.find("; FLUSH_START") == 0) flushing = true;
        if (line.find("; FLUSH_END") == 0) flushing = false;
        if (line.find("; FLUSH_RECEIVER_START ") == 0)
            receiving_support = line.find("SUPPORT_BODY") != std::string::npos;
        if (line.find("; FLUSH_RECEIVER_END") == 0) receiving_support = false;
        if (line.find("; INFILL_START_SPEED_BEGIN ") == 0) {
            REQUIRE_FALSE(events.empty());
            CHECK(enabled);
            const auto& event = events.back();
            const double requested = std::stod(line.substr(line.find("volume_mm3=") + 11));
            CHECK(requested == Approx(std::max(0., preflush - event.support - event.infill)).margin(.005));
            slowing = true;
        }
        if (line.find("; INFILL_START_SPEED_END") == 0) slowing = false;
        std::istringstream words(line.substr(0, line.find(';')));
        std::string command, word;
        words >> command;
        if (command == "M82") relative = false;
        if (command == "M83") relative = true;
        if (output.flavor == gcfMarlinLegacy || output.flavor == gcfMarlinFirmware) {
            if (command == "G90") relative = false;
            if (command == "G91") relative = true;
        }
        if (command.size() > 1 && command.front() == 'T' && std::isdigit(static_cast<unsigned char>(command[1]))) {
            const int next = std::stoi(command.substr(1));
            if (tool >= 0 && next != tool) events.emplace_back();
            tool = next;
            debt = 0.;
        }
        if (command != "G0" && command != "G1" && command != "G2" && command != "G3" && command != "G92") continue;
        const double old_x = x, old_y = y;
        double de = 0., i = 0., j = 0.;
        while (words >> word) {
            if (word.size() < 2) continue;
            const double value = std::stod(word.substr(1));
            switch (word.front()) {
            case 'X': x = value; break;
            case 'Y': y = value; break;
            case 'I': i = value; break;
            case 'J': j = value; break;
            case 'F': feed = value; break;
            case 'E':
                if (command != "G92") de = relative ? value : value - e;
                e = command == "G92" || !relative ? value : e + value;
                break;
            default: break;
            }
        }
        if (command == "G92") continue;
        const double deposited = std::max(0., de - debt) * fixture_filament_area;
        debt = std::max(0., debt - de);
        if (flushing || deposited <= 0. || (x == old_x && y == old_y)) continue;
        const bool support = receiving_support && role == "Support";
        const bool infill = role == "Sparse infill";
        if (!support && !infill) {
            CHECK_FALSE(slowing);
            ordinary_support_moves += role == "Support";
            interface_moves += role == "Support interface";
            continue;
        }
        if (events.empty()) { CHECK_FALSE(slowing); continue; }
        auto& event = events.back();
        if (support) {
            CHECK(event.infill == 0.); // Receiver support precedes infill within this tool change.
            event.support += deposited;
            if (slowing) event.slow_support += deposited;
        } else {
            event.infill += deposited;
            if (slowing) event.slow_infill += deposited;
        }
        if (slowing) {
            double distance = std::hypot(x - old_x, y - old_y);
            if (command == "G2" || command == "G3") {
                const double end_x = x - old_x - i, end_y = y - old_y - j;
                double angle = std::atan2(-i * end_y + j * end_x, -i * end_x - j * end_y);
                if (command == "G3" && angle < 0.) angle += 2. * PI;
                if (command == "G2" && angle > 0.) angle -= 2. * PI;
                distance = std::hypot(i, j) * std::abs(angle);
                if (support) ++slow_support_arcs;
            }
            REQUIRE(distance > 0.);
            CHECK(deposited / distance * feed / 60. <= 1.62); // 8 mm3/s at 20%, plus output precision.
        }
    }
    size_t handoffs = 0, exhausted_in_support = 0, support_events = 0;
    for (const auto& event : events) {
        const double allowance = enabled ? preflush : 0.;
        CHECK(event.slow_support == Approx(std::min(allowance, event.support)).margin(.005));
        CHECK(event.slow_infill == Approx(std::min(std::max(0., allowance - event.support), event.infill)).margin(.005));
        if (event.support > .01) {
            ++support_events;
            if (event.infill > .01 && event.support + .01 < allowance) ++handoffs;
            if (event.infill > .01 && event.support > allowance + .01) ++exhausted_in_support;
        }
    }
    CHECK(support_events > 1); // Later tool changes get a fresh allowance.
    CHECK(ordinary_support_moves > 0);
    CHECK(interface_moves > 0);
    if (enabled && mode == 2) CHECK(exhausted_in_support > 0);
    if (enabled && mode == 4) CHECK(handoffs > 0);
    if (enabled && std::string(style) != "ordinary") CHECK(slow_support_arcs > 0);
    CHECK(check_budget(fixture.print).credit == Approx(budget.credit).margin(1e-6));
}

TEST_CASE("Sub-resolution model demand keeps an external budget instead of reserving zero credit", "[FlushReceiver][Integration][ReceiverArcExport]")
{
    auto config = serialization_growth_config(false);
    config.set_deserialize_strict("enable_arc_fitting", "1");
    config.set_deserialize_strict("sparse_infill_density", "40%");
    config.set_deserialize_strict("minimum_skeleton_infill_density", "40%");
    config.set_deserialize_strict("print_flow_ratio", "10");
    config.set_deserialize_strict("flush_volumes_matrix", "0,0.0001,0.0001,0");
    ReceiverPrintFixture fixture(config, false);
    // Isolate a one-primitive source: a many-line root can legitimately spend
    // its larger serialization allowance on a printable prefix instead.
    std::size_t replaced = 0;
    for (const auto* object : fixture.print.objects())
        for (auto* layer : object->layers())
            for (auto* region : layer->regions())
                for (auto* root : region->fills.entities)
                    if (auto* group = dynamic_cast<ExtrusionEntityCollection*>(root);
                        group && group->role() == erInternalInfill) {
                        ExtrusionPath arc(erInternalInfill, 1., .44f, .2f);
                        arc.set_locked_zag_skeleton(true);
                        arc.polyline.points = {Point::new_scale(10., 0.), Point::new_scale(0., 10.)};
                        arc.polyline.fitting_result = {{0, 1, EMovePathType::Arc_move_ccw,
                            ArcSegment(Point(0, 0), scale_(10.), arc.first_point(), arc.last_point(), ArcDirection::Arc_Dir_CCW)}};
                        group->clear(); group->append(arc); ++replaced;
                    }
    REQUIRE(replaced > 0);
    REQUIRE_NOTHROW(replan_probe_fixture(fixture.print));
    const auto budget = check_budget(fixture.print);
    REQUIRE(budget.transitions > 0);
    CHECK(budget.credit == 0.);
    CHECK(budget.external >= budget.required);
    ExportedGCode output;
    output.run(fixture.print);
    CHECK(output.receiver_markers() == 0);
}


namespace {
const char* fixed_receiver_change_template =
    "; FIXED_OUTSIDE_STATION\nG0 X277 Y130\nT[next_extruder]\nM83\n"
    "; FLUSH_START\nG1 E10 F{new_filament_e_feedrate * 0.3}\n"
    "G1 E27 F{new_filament_e_feedrate * 0.8}\n"
    "G1 E-[new_retract_length_toolchange] F1800\n; FLUSH_END\nG90\n";

void check_complete_internal_or_external(const Print& print)
{
    for (const auto& tools : print.tool_ordering())
        for (const auto& event : tools.wiping_extrusions().flush_receiver_plan().transitions) {
            INFO("required=" << event.required_mm3 << " credit=" << event.internal_credit_mm3);
            if (event.receivers.empty()) {
                CHECK(event.internal_credit_mm3 == 0.);
                CHECK(event.external_mm3 == event.required_mm3);
            } else {
                CHECK(event.internal_credit_mm3 == event.required_mm3);
                CHECK(event.external_mm3 == 0.);
            }
        }
}
}

TEST_CASE("Fixed manufacturer purge permits complete matrix-sized internal receivers",
          "[FlushReceiver][Integration][MatrixOnly]")
{
    auto config = receiver_config();
    config.set_deserialize_strict("flush_volumes_matrix", "0,1,1,0");
    config.set_deserialize_strict("change_filament_gcode", fixed_receiver_change_template);
    ReceiverPrintFixture fixed(config);
    REQUIRE(FlushReceiver::allocation_eligibility(fixed.print));
    check_complete_internal_or_external(fixed.print);
    const auto fixed_budget = check_budget(fixed.print);
    REQUIRE(fixed_budget.credit > 0.);
    ExportedGCode output;
    REQUIRE_NOTHROW(output.run(fixed.print));
    CHECK(output.receiver_markers() == fixed_budget.receivers);
    CHECK(output.text.find("route=internal_full_coverage") != std::string::npos);
    CHECK(output.text.find("FLUSH_RECEIVER_TEMPLATE_BUDGET") == std::string::npos);

    config.set_deserialize_strict("change_filament_gcode", receiver_change_template);
    ReceiverPrintFixture adjustable(config);
    const auto adjustable_budget = check_budget(adjustable.print);
    CHECK(fixed_budget.credit == Approx(adjustable_budget.credit));
    CHECK(fixed_budget.receivers == adjustable_budget.receivers);
}

TEST_CASE("Internal purge restores the incoming fan once after the retained tool change",
          "[FlushReceiver][Integration][18720]")
{
    const bool advance = GENERATE(false, true);
    const bool different_speeds = GENERATE(false, true);
    const bool indented_tool = GENERATE(false, true);
    CAPTURE(advance, different_speeds, indented_tool);
    auto config = receiver_config();
    config.set_deserialize_strict("flush_volumes_matrix", "0,1,1,0");
    std::string change_template = fixed_receiver_change_template;
    if (indented_tool)
        change_template.insert(change_template.find("T[next_extruder]"), "  ");
    config.set_deserialize_strict("change_filament_gcode", change_template);
    config.set_deserialize_strict("fan_speedup_time", advance ? "4" : "0");
    config.set_deserialize_strict("fan_kickstart", "0");
    config.set_deserialize_strict("reduce_fan_stop_start_freq", "1,1");
    config.set_deserialize_strict("close_fan_the_first_x_layers", "1,1");
    config.set_deserialize_strict("full_fan_speed_layer", "0,0");
    config.set_deserialize_strict("fan_min_speed", different_speeds ? "60,40" : "40,40");
    config.set_deserialize_strict("fan_max_speed", different_speeds ? "60,40" : "40,40");
    ReceiverPrintFixture fixture(config);
    ExportedGCode output;
    output.run(fixture.print);

    CHECK(output.text.find(";_TOOLCHANGE_FAN") == std::string::npos);
    CHECK(output.text.find(";_FORCE_FAN_SPEED_AFTER_TOOL_CHANGE") == std::string::npos);
    const std::string marker = "; FLUSH_RECEIVER_EXECUTION route=internal_full_coverage ";
    size_t pos = output.text.find(marker);
    REQUIRE(pos != std::string::npos);
    while (pos != std::string::npos) {
        const auto tool = program_comment_fields(output.text.substr(pos, output.text.find('\n', pos) - pos)).at("new");
        const auto start = output.text.find("; FLUSH_RECEIVER_START ", pos);
        REQUIRE(start < output.text.find("; FLUSH_RECEIVER_EVENT ", pos));
        const std::string commands = executable_gcode_lines(output.text.substr(pos, start - pos));
        const std::string expected = different_speeds && tool == "0" ? "M106 S153" : "M106 S102";
        CAPTURE(commands);
        REQUIRE(commands.find("\nT" + tool + "\nM83\n" + expected + "\n") == 0);
        CHECK(commands.find("\nM106 ") == commands.rfind("\nM106 "));
        pos = output.text.find(marker, start);
    }
}

TEST_CASE("Insufficient receivers leave the complete fixed template unchanged even above its purge volume",
          "[FlushReceiver][Integration][MatrixOnly]")
{
    auto config = receiver_config();
    config.set_deserialize_strict("flush_volumes_matrix", "0,500,500,0");
    config.set_deserialize_strict("change_filament_gcode", fixed_receiver_change_template);
    ReceiverPrintFixture fixed(config);
    check_complete_internal_or_external(fixed.print);
    const auto budget = check_budget(fixed.print);
    CHECK(budget.credit == 0.);
    ExportedGCode output;
    REQUIRE_NOTHROW(output.run(fixed.print));
    CHECK(output.receiver_markers() == 0);
    CHECK(output.text.find("FLUSH_RECEIVER_TEMPLATE_BUDGET") == std::string::npos);
    std::size_t blocks = 0;
    double forward_e = 0.;
    bool inside = false;
    std::istringstream lines(output.text);
    std::string line;
    while (std::getline(lines, line)) {
        if (line == "; CONFIG_BLOCK_START") break;
        if (line.find("; FLUSH_START") == 0) { inside = true; forward_e = 0.; }
        if (inside && line.find("G1 E") == 0) {
            const double e = std::stod(line.substr(4));
            if (e > 0.) { CHECK((e == 10. || e == 27.)); forward_e += e; }
        }
        if (line.find("; FLUSH_END") == 0) {
            CHECK(forward_e == 37.);
            inside = false;
            ++blocks;
        }
    }
    CHECK(blocks >= budget.transitions);
    CHECK(output.external_mm3() == Approx(blocks * 37. * fixture_filament_area).margin(.001));
    CHECK(output.external_mm3() < budget.required);
}

TEST_CASE("Matrix-only allocation never retains a partial adjustable-template receiver",
          "[FlushReceiver][Integration][MatrixOnly]")
{
    auto config = receiver_config();
    config.set_deserialize_strict("flush_volumes_matrix", "0,500,500,0");
    ReceiverPrintFixture fixture(config);
    check_complete_internal_or_external(fixture.print);
    CHECK(check_budget(fixture.print).credit == 0.);
}

TEST_CASE("An insufficient earlier matrix event returns shared model capacity to later changes",
          "[FlushReceiver][Integration][MatrixOnly]")
{
    auto config = partition_three_material_config(serialization_growth_config(false));
    config.set_deserialize_strict("sparse_infill_density", "40%");
    config.set_deserialize_strict("minimum_skeleton_infill_density", "40%");
    ReceiverPrintFixture fixture(config, false);
    bool selected = false;
    for (const auto& tools : fixture.print.tool_ordering()) {
        const auto& events = tools.wiping_extrusions().flush_receiver_plan().transitions;
        if (events.size() < 2 || events[0].receivers.empty() || events[1].receivers.empty()) continue;
        auto& matrix = const_cast<PrintConfig&>(fixture.print.config()).flush_volumes_matrix.values;
        matrix[events[0].old_filament_id * 3 + events[0].new_filament_id] = 500.;
        selected = true;
        break;
    }
    REQUIRE(selected);
    replan_probe_fixture(fixture.print);
    std::size_t recovered_windows = 0;
    for (const auto& tools : fixture.print.tool_ordering()) {
        bool earlier_failed = false;
        for (const auto& event : tools.wiping_extrusions().flush_receiver_plan().transitions) {
            if (event.required_mm3 == 500.) {
                CHECK(event.receivers.empty());
                CHECK(event.internal_credit_mm3 == 0.);
                earlier_failed = true;
            } else if (earlier_failed && event.internal_credit_mm3 == event.required_mm3 &&
                       !event.receivers.empty()) ++recovered_windows;
        }
        CHECK(FlushReceiver::validate_receiver_partitions(fixture.print, tools,
              tools.wiping_extrusions().flush_receiver_plan()));
    }
    std::ostringstream observed;
    for (const auto& tools : fixture.print.tool_ordering()) {
        observed << " z=" << tools.print_z;
        for (const auto& event : tools.wiping_extrusions().flush_receiver_plan().transitions)
            observed << " [" << event.old_filament_id << "->" << event.new_filament_id
                     << " Q=" << event.required_mm3 << " C=" << event.internal_credit_mm3 << "]";
    }
    INFO(observed.str());
    CHECK(recovered_windows > 0);
    check_complete_internal_or_external(fixture.print);
}

TEST_CASE("A failed model forecast returns capacity for a later density target",
          "[FlushReceiver][Integration][MatrixOnly][DensityForecast]")
{
    auto config = partition_three_material_config(serialization_growth_config(false));
    config.set_deserialize_strict("sparse_infill_density", "40%");
    config.set_deserialize_strict("minimum_skeleton_infill_density", "40%");
    ReceiverPrintFixture fixture(config, false);
    double z = 0.;
    bool selected = false;
    for (const auto& tools : fixture.print.tool_ordering()) {
        const auto& events = tools.wiping_extrusions().flush_receiver_plan().transitions;
        if (events.size() < 2 || !events[0].full_internal_coverage() || !events[1].full_internal_coverage()) continue;
        auto& matrix = const_cast<PrintConfig&>(fixture.print.config()).flush_volumes_matrix.values;
        matrix[events[0].old_filament_id * 3 + events[0].new_filament_id] = 1000000.;
        matrix[events[1].old_filament_id * 3 + events[1].new_filament_id] = 77.;
        z = tools.print_z;
        selected = true;
        break;
    }
    REQUIRE(selected);
    bool checked = false;
    for (const auto& context : FlushReceiver::density_planning_layers(fixture.print, fixture.print.tool_ordering())) {
        if (context.print_z() != z) continue;
        LockedZagSkeletonGroupsByRegion small, large;
        for (const auto* region : context.model_regions()) {
            small[region] = {{10., 1., 8}};
            large[region] = {{1000., 100., 8}};
        }
        const auto before = context.evaluate(small);
        const auto after = context.evaluate(large);
        REQUIRE(after.transitions.size() >= 2);
        CHECK(after.transitions[0].internal_credit_mm3 > 0.);
        CHECK_FALSE(after.transitions[0].full_internal_coverage());
        CHECK_FALSE(before.transitions[1].full_internal_coverage());
        CHECK(after.transitions[1].full_internal_coverage());
        CHECK(after.transitions[1].internal_credit_mm3 == 77.);
        checked = true;
    }
    REQUIRE(checked);
}

TEST_CASE("Failed native program forecasts cannot take a later owner's structural tail",
          "[FlushReceiver][Integration][MatrixOnly][DensityForecast]")
{
    OrdinaryShellPrintFixture fixture(partition_three_material_config(ordinary_shell_program_config(1, false, 2)));
    double z = 0.;
    bool selected = false;
    for (const auto& tools : fixture.print.tool_ordering()) {
        const auto& events = tools.wiping_extrusions().flush_receiver_plan().transitions;
        if (events.size() < 2 || !events[0].full_internal_coverage() || !events[1].full_internal_coverage()) continue;
        auto& matrix = const_cast<PrintConfig&>(fixture.print.config()).flush_volumes_matrix.values;
        matrix[events[0].old_filament_id * 3 + events[0].new_filament_id] = 1000000.;
        z = tools.print_z;
        selected = true;
        break;
    }
    REQUIRE(selected);
    replan_probe_fixture(fixture.print);
    bool checked = false;
    for (const auto& context : FlushReceiver::density_planning_layers(fixture.print, fixture.print.tool_ordering())) {
        if (context.print_z() != z) continue;
        const auto forecast = context.evaluate({});
        const auto actual = context.evaluate_current_model();
        REQUIRE(forecast.transitions.size() >= 2);
        CHECK(forecast.transitions[0].internal_credit_mm3 > 0.);
        CHECK(actual.transitions[0].receivers.empty());
        CHECK(forecast.transitions[1].full_internal_coverage());
        CHECK(actual.transitions[1].full_internal_coverage());
        const auto& predicted = forecast.transitions[1].receivers;
        const auto& committed = actual.transitions[1].receivers;
        REQUIRE(predicted.size() == committed.size());
        std::size_t tails = 0;
        for (std::size_t i = 0; i < predicted.size(); ++i) {
            REQUIRE(predicted[i].support_members.size() == committed[i].support_members.size());
            for (std::size_t j = 0; j < predicted[i].support_members.size(); ++j) {
                CHECK(predicted[i].support_members[j].entity == committed[i].support_members[j].entity);
                CHECK(predicted[i].support_members[j].credit_mm3 == committed[i].support_members[j].credit_mm3);
                tails += committed[i].support_members[j].credit_mm3 == 0.;
            }
        }
        CHECK(tails > 0);
        checked = true;
    }
    REQUIRE(checked);
    ExportedGCode output;
    REQUIRE_NOTHROW(output.run(fixture.print));
    check_actual_template_routes(output, fixture.print);
}

TEST_CASE("Losing one receiver at export refunds the complete event before withholding",
          "[FlushReceiver][Integration][MatrixOnly][Preflight]")
{
    auto config = receiver_config();
    config.set_deserialize_strict("change_filament_gcode", fixed_receiver_change_template);
    ReceiverPrintFixture fixture(config);
    FlushReceiver::DensityEventKey lost;
    bool damaged = false;
    for (const auto& tools : fixture.print.tool_ordering()) {
        auto& plan = const_cast<FlushReceiver::LayerPlan&>(tools.wiping_extrusions().flush_receiver_plan());
        const bool partitioned = !plan.remainders.empty() || std::any_of(
            plan.transitions.begin(), plan.transitions.end(), [](const auto& event) {
                return std::any_of(event.receivers.begin(), event.receivers.end(), [](const auto& receiver) {
                    return bool(receiver.output) || receiver.previous_part || receiver.support_member_begin != 0;
                });
            });
        if (partitioned) continue;
        for (auto& event : plan.transitions) {
            if (damaged || !event.full_internal_coverage() || event.receivers.size() < 2) continue;
            lost = FlushReceiver::make_density_event_key(event.print_z, event.old_filament_id,
                                                       event.new_filament_id, event.occurrence);
            event.receivers.front().expected_print_mm3 = 0.;
            REQUIRE(FlushReceiver::validate_receiver_partitions(fixture.print, tools, plan));
            damaged = true;
        }
    }
    REQUIRE(damaged);
    ExportedGCode received;
    REQUIRE_NOTHROW(received.run(fixture.print));
    bool refunded = false;
    std::istringstream lines(received.text);
    std::string line;
    while (std::getline(lines, line)) {
        if (line.find("; FLUSH_RECEIVER_EVENT ") != 0) continue;
        const auto fields = program_comment_fields(line);
        if (std::stoll(fields.at("z_key")) != lost.print_z ||
            std::stoul(fields.at("old")) != lost.old_extruder ||
            std::stoul(fields.at("new")) != lost.new_extruder ||
            std::stoull(fields.at("occurrence")) != lost.occurrence) continue;
        CHECK(std::stod(fields.at("credit_mm3")) == 0.);
        CHECK(std::stod(fields.at("actual_internal_mm3")) == 0.);
        CHECK(std::stod(fields.at("actual_external_mm3")) == Approx(37. * fixture_filament_area).margin(.001));
        refunded = true;
    }
    REQUIRE(refunded);
    refund_all_test_receivers(fixture.print);
    ExportedGCode normal;
    REQUIRE_NOTHROW(normal.run(fixture.print));
    check_ordinary_shell_totals(received, normal);
}

TEST_CASE("The complete fixed i8 template uses matrix volume and multiplier only for internal routing",
          "[FlushReceiver][Integration][MatrixOnly][FixedI8]")
{
    const bool reachable = GENERATE(false, true);
    auto config = receiver_config();
    config.set_deserialize_strict("gcode_flavor", "klipper");
    config.set_deserialize_strict("use_relative_e_distances", "1");
    config.set_deserialize_strict("flush_volumes_matrix", "0,500,500,0");
    config.set_deserialize_strict("flush_multiplier", reachable ? "0.002" : "1");
    const auto file = boost::filesystem::path(TEST_DATA_DIR) / "flush_receiver" / "i8_fixed37_change_filament.gcode";
    std::ifstream input(file.string(), std::ios::binary);
    REQUIRE(input.good());
    const std::string raw{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    config.set_deserialize_strict("change_filament_gcode", raw);
    ReceiverPrintFixture fixture(config);
    for (const auto& tools : fixture.print.tool_ordering())
        for (const auto& event : tools.wiping_extrusions().flush_receiver_plan().transitions)
            CHECK(event.required_mm3 == Approx(reachable ? 1. : 500.));
    check_complete_internal_or_external(fixture.print);
    ExportedGCode output;
    REQUIRE_NOTHROW(output.run(fixture.print));
    const auto routes = check_actual_template_routes(output, fixture.print);
    if (reachable) CHECK(routes.full > 0);
    else { CHECK(routes.full == 0); CHECK(output.receiver_markers() == 0); }
    CHECK(routes.external_mm3 == Approx(routes.external * 37. * fixture_filament_area).margin(.001));
    CHECK(fixture.print.config().change_filament_gcode.value == raw);
    CHECK(output.text.find("FLUSH_RECEIVER_TEMPLATE_BUDGET") == std::string::npos);
}


TEST_CASE("Timed flushing preserves audited receiver toolchanges", "[FlushReceiver][Integration][TimeFlushBoundary]")
{
    const bool internal = GENERATE(false, true);
    auto config = receiver_config();
    config.set_deserialize_strict("flush_volumes_matrix", internal ? "0,1,1,0" : "0,500,500,0");
    config.set_deserialize_strict("sparse_infill_density", "20%");
    config.set_deserialize_strict("time_flush_interval", "0.001");
    config.set_deserialize_strict("change_filament_gcode",
        std::string("{if !time_flush_has_toolchange}\n") + receiver_change_template + "{endif}\n");
    config.set_deserialize_strict("time_flush_gcode",
        "{if time_flush_has_toolchange}\nT[next_extruder]\nG4 P19\n{else}\nG4 P17\n{endif}\n");
    ReceiverPrintFixture fixture(config);
    const auto budget = check_budget(fixture.print);
    REQUIRE((budget.credit > 0.) == internal);
    ExportedGCode output;
    REQUIRE_NOTHROW(output.run(fixture.print));
    CHECK(output.receiver_markers() == budget.receivers);
    CHECK(output.text.find(internal ? "route=internal_full_coverage" : "route=full_template_external") != std::string::npos);
    CHECK(output.text.find(";TIME_FLUSH_MODEL") == std::string::npos);
    CHECK(output.text.find(";TIME_FLUSH_TOOLCHANGE") == std::string::npos);
    const std::string commands = executable_gcode_lines(output.text);
    CHECK(commands.find("\nG4 P17\n") != std::string::npos);
    CHECK(commands.find("\nG4 P19\n") == std::string::npos);
    CHECK(output.external_mm3() + .001 * budget.transitions >= budget.external);
    CHECK(fixture.print.print_statistics().no_tower_external_flush_count > 0);
    const size_t first_external_count = fixture.print.print_statistics().no_tower_external_flush_count;
    ExportedGCode repeated;
    REQUIRE_NOTHROW(repeated.run(fixture.print));
    CHECK(repeated.text.find(";TIME_FLUSH_MODEL") == std::string::npos);
    CHECK(fixture.print.print_statistics().no_tower_external_flush_count == first_external_count);
}


TEST_CASE("Four-channel timed flushing counts completed internal receivers",
          "[FlushReceiver][Integration][TimeFlushBoundary][ReceiverChannelTimer]")
{
    auto config = receiver_config();
    config.set_num_filaments(4);
    config.set_deserialize_strict("filament_diameter", "1.75,1.75,1.75,1.75");
    config.set_deserialize_strict("printer_model", "SPARKX i8");
    config.set_deserialize_strict("filament_map", "1,1,1,1");
    config.set_deserialize_strict("filament_map_2", "0,0,0,0");
    config.set_deserialize_strict("flush_volumes_matrix", "0,1,1,1,1,0,1,1,1,1,0,1,1,1,1,0");
    config.set_deserialize_strict("enable_support", "0");
    config.set_deserialize_strict("sparse_infill_density", "20%");
    config.set_deserialize_strict("time_flush_interval", "120");
    config.set_deserialize_strict("time_flush_gcode", "M9500\n");
    ReceiverPrintFixture fixture(config, false, true, false, false, false, 1);
    for (int filament = 3; filament <= 4; ++filament) {
        auto* object = fixture.model.add_object();
        object->add_volume(make_cube(10., 10., 3.8))->config.set_key_value("extruder", new ConfigOptionInt(filament));
        object->add_instance()->set_offset(Vec3d(150. + 20. * (filament - 3), 30., 0.));
        object->ensure_on_bed();
    }
    fixture.print.apply(fixture.model, config);
    fixture.print.process();
    std::set<unsigned> receiver_tools;
    for (const auto& layer : fixture.print.tool_ordering())
        for (const auto& transition : layer.wiping_extrusions().flush_receiver_plan().transitions)
            if (transition.full_internal_coverage()) receiver_tools.insert(transition.new_filament_id);
    REQUIRE(receiver_tools == std::set<unsigned>{0, 1, 2, 3});
    ExportedGCode output;
    REQUIRE_NOTHROW(output.run(fixture.print));
    REQUIRE(output.result.print_statistics.modes[static_cast<size_t>(PrintEstimatedStatistics::ETimeMode::Normal)].time > 120.);
    // Every channel is cleaned again within the interval. Total job duration
    // alone must not send this all-internal middle section to the flush station.
    CHECK(executable_gcode_lines(output.text).find("\nM9500\n") == std::string::npos);
}

TEST_CASE("Ordinary no-tower changes retain combined timed flushing", "[FlushReceiver][Integration][TimeFlushBoundary]")
{
    auto config = receiver_config();
    config.set_deserialize_strict("prime_tower_toolchange_at_start", "0");
    config.set_deserialize_strict("sparse_infill_density", "20%");
    config.set_deserialize_strict("time_flush_interval", "0.001");
    config.set_deserialize_strict("change_filament_gcode",
        std::string("{if !time_flush_has_toolchange}\n") + receiver_change_template + "{endif}\n");
    config.set_deserialize_strict("time_flush_gcode",
        "{if time_flush_has_toolchange}\nT[next_extruder]\nG4 P19\n{else}\nG4 P17\n{endif}\n");
    ReceiverPrintFixture fixture(config, false, false);
    ExportedGCode output;
    REQUIRE_NOTHROW(output.run(fixture.print));
    CHECK(executable_gcode_lines(output.text).find("\nG4 P19\n") != std::string::npos);
}

TEST_CASE("Revoked receiver permissions reject a stale export plan", "[FlushReceiver][Integration][SourcePreflight][SelectionPreflight]")
{
    const bool revoke_support = GENERATE(false, true);
    auto config = joint_density_config();
    ReceiverPrintFixture fixture(config);
    const Budget before = check_budget(fixture.print);
    REQUIRE(before.receivers > 0);
    // Deliberately simulate a stale plan at the consumer boundary without apply().
    for (const PrintObject* object : fixture.print.objects()) {
        auto& current = const_cast<PrintObjectConfig&>(object->config());
        if (revoke_support) current.flush_into_support.value = false;
        else {
            current.flush_into_skeleton.value = false;
            current.flush_into_infill.value = true; // Must not rescue the stale model plan.
        }
    }
    ExportedGCode output;
    REQUIRE_NOTHROW(output.run(fixture.print));
    const auto& stats = output.result.print_statistics;
    CHECK(sum_volumes(revoke_support ? stats.support_receiver_volumes_per_extruder :
                                     stats.skeleton_receiver_volumes_per_extruder) == Approx(0.).margin(1e-6));
}

TEST_CASE("Receiver source edits rebuild the same geometry and budget as a fresh slice",
          "[FlushReceiver][Integration][SourceInvalidation][SelectionInvalidation]")
{
    auto config = joint_density_config();
    ReceiverPrintFixture fixture(config);
    for (const char* key : {"flush_into_support", "flush_into_skeleton"}) {
        config.set_deserialize_strict(key, "0");
        fixture.print.apply(fixture.model, config);
        fixture.print.process();
        ReceiverPrintFixture fresh(config);
        const Budget incremental = check_budget(fixture.print);
        const Budget expected = check_budget(fresh.print);
        CHECK(incremental.credit == Approx(expected.credit).margin(1e-6));
        CHECK(incremental.receivers == expected.receivers);
        CHECK(generated_skeleton_volume(fixture.print) == Approx(generated_skeleton_volume(fresh.print)).margin(1e-6));
    }
    CHECK(check_budget(fixture.print).receivers == 0);
}

TEST_CASE("Object overrides cannot lend another object's permissions", "[FlushReceiver][Integration][SourceOverrides]")
{
    auto config = joint_density_config();
    ReceiverPrintFixture fixture(config);
    auto* disabled = fixture.model.objects.front();
    disabled->config.set_key_value("flush_into_skeleton", new ConfigOptionBool(false));
    disabled->config.set_key_value("flush_into_infill", new ConfigOptionBool(true));
    disabled->config.set_key_value("flush_into_support", new ConfigOptionBool(false));
    fixture.print.apply(fixture.model, config);
    fixture.print.process();
    for (const auto& layer : fixture.print.tool_ordering())
        for (const auto& transition : layer.wiping_extrusions().flush_receiver_plan().transitions)
            for (const auto& receiver : transition.receivers)
                CHECK(receiver.object->model_object()->id() != disabled->id());
    ExportedGCode output;
    REQUIRE_NOTHROW(output.run(fixture.print));
}

TEST_CASE("A disabled printer does not receive through saved legacy selections", "[FlushReceiver][Integration][DisabledPrinter]")
{
    auto config = joint_density_config();
    config.set_deserialize_strict("prime_tower_toolchange_at_start", "0");
    config.set_deserialize_strict("flush_into_skeleton", "1");
    config.set_deserialize_strict("flush_into_solid_skeleton", "1");
    config.set_deserialize_strict("filament_minimal_purge_on_wipe_tower", "0,0");
    ReceiverPrintFixture fixture(config, true, false);
    CHECK_FALSE(FillTower::model_density_mode_enabled(fixture.print));
    CHECK_FALSE(fixture.print.has_prime_volume_solid_skeleton());
    for (const auto& layer : fixture.print.tool_ordering())
        CHECK(layer.wiping_extrusions().flush_receiver_plan().transitions.empty());
    ExportedGCode output;
    REQUIRE_NOTHROW(output.run(fixture.print));
    CHECK(output.receiver_markers() == 0);
}

TEST_CASE("Retired solid-skeleton project flag cannot block explicit native receiving", "[FlushReceiver][Integration][LegacyProject]")
{
    auto config = receiver_config();
    config.set_deserialize_strict("flush_into_solid_skeleton", "1");
    ReceiverPrintFixture fixture(config);
    CHECK(FlushReceiver::allocation_eligibility(fixture.print));
    CHECK_FALSE(fixture.print.has_prime_volume_solid_skeleton());
    CHECK(check_budget(fixture.print).receivers > 0);
}

TEST_CASE("No-tower native tool ordering retains a distinct infill filament", "[FlushReceiver][NativeToolSelection]")
{
    auto config = receiver_config();
    config.set_deserialize_strict("enable_support", "0");
    config.set_deserialize_strict("sparse_infill_density", "20%");
    config.set_deserialize_strict("top_shell_layers", "0");
    config.set_deserialize_strict("bottom_shell_layers", "0");
    config.set_deserialize_strict("flush_into_support", "0");
    ReceiverPrintFixture fixture(config, false);
    fixture.model.delete_object(size_t(1));
    fixture.model.objects.front()->volumes.front()->config.set_key_value("extruder", new ConfigOptionInt(1));
    fixture.model.objects.front()->volumes.front()->config.set_key_value("sparse_infill_filament", new ConfigOptionInt(2));
    config.set_deserialize_strict("skin_infill_depth", "0");
    fixture.print.apply(fixture.model, config);
    fixture.print.process();
    REQUIRE(fixture.print.used_physical_extruders().size() == 2);
    bool checked = false;
    for (const auto& layer : fixture.print.tool_ordering()) {
        if (!layer.has_object || layer.print_z < 0.6) continue;
        checked = true;
        CHECK(layer.has_extruder(1)); // zero-based physical filament 2
        for (const auto* object : fixture.print.objects())
            if (const auto* native = object->get_layer_at_printz(layer.print_z, EPSILON))
                for (const auto* region : native->regions())
                    for (const auto* entity : region->fills.entities)
                        if (const auto* group = dynamic_cast<const ExtrusionEntityCollection*>(entity))
                            CHECK_FALSE(layer.wiping_extrusions().is_overriddable(*group, fixture.print.config(), *object, region->region()));
    }
    CHECK(checked);
}

TEST_CASE("A camera tower cannot revive disabled in-plate flushing", "[FlushReceiver][SelectionGate][CameraTowerGate]")
{
    auto config = receiver_config();
    config.set_deserialize_strict("printer_model", "Creality K2");
    config.set_deserialize_strict("prime_tower_toolchange_at_start", "0");
    config.set_deserialize_strict("sparse_infill_density", "20%");
    config.set_key_value("timelapse_type", new ConfigOptionEnum<TimelapseType>(tlSmooth));
    config.set_deserialize_strict("time_lapse_gcode", "G4 P0\n");
    ReceiverPrintFixture fixture(config, true, false);
    REQUIRE(fixture.print.needs_timelapse_tower());
    for (const auto& layer : fixture.print.tool_ordering())
        CHECK_FALSE(layer.wiping_extrusions().is_anything_overridden());
}


TEST_CASE("A camera tower cannot authorize stale ordinary infill flushing",
          "[FlushReceiver][SkeletonOnly][CameraTowerGate]")
{
    auto config = receiver_config();
    config.set_deserialize_strict("flush_into_skeleton", "0");
    config.set_deserialize_strict("flush_into_support", "0");
    config.set_deserialize_strict("flush_into_infill", "1");
    config.set_deserialize_strict("printer_model", "Creality K2");
    config.set_deserialize_strict("sparse_infill_density", "20%");
    config.set_key_value("timelapse_type", new ConfigOptionEnum<TimelapseType>(tlSmooth));
    config.set_deserialize_strict("time_lapse_gcode", "G4 P0\n");
    ReceiverPrintFixture fixture(config, false, false);
    REQUIRE(fixture.print.needs_timelapse_tower());
    bool checked = false;
    for (const auto& layer : fixture.print.tool_ordering()) {
        CHECK_FALSE(layer.wiping_extrusions().is_anything_overridden());
        for (const auto* object : fixture.print.objects())
            if (const auto* native = object->get_layer_at_printz(layer.print_z, EPSILON))
                for (const auto* region : native->regions())
                    for (const auto* entity : region->fills.entities)
                        if (const auto* group = dynamic_cast<const ExtrusionEntityCollection*>(entity)) {
                            if (group->role() != erInternalInfill) continue;
                            checked = true;
                            CHECK_FALSE(layer.wiping_extrusions().is_overriddable(*group, fixture.print.config(), *object, region->region()));
                            CHECK_FALSE(layer.wiping_extrusions().is_obj_overriddable(*group, *object, region->region()));
                        }
    }
    CHECK(checked);
}

TEST_CASE("Bug18845 repaired Organic project preserves guarded paths while receiving on independent islands",
          "[FlushReceiver][Integration][OrganicRepairCompatibility][Bug18845]")
{
    struct QuietLog {
        unsigned previous = get_logging_level();
        QuietLog() { set_logging_level(0); }
        ~QuietLog() { set_logging_level(previous); }
    } quiet_log;
    const auto resources = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources";
    set_resources_dir(resources.string());
    const auto path = boost::filesystem::path(TEST_DATA_DIR) / "flush_receiver" / "bug18845-organic-repair.3mf";
    DynamicPrintConfig config = receiver_project_defaults();
    Model model;
    struct ProjectData {
        PlateDataPtrs plates;
        std::vector<Preset*> presets;
        ~ProjectData() {
            release_PlateData_list(plates);
            for (Preset* preset : presets) delete preset;
        }
    } project;
    ConfigSubstitutionContext substitutions(ForwardCompatibilitySubstitutionRule::EnableSilent);
    bool native_project = false;
    Semver version;
    REQUIRE(load_bbs_3mf(path.string().c_str(), &config, &substitutions, &model, &project.plates,
        &project.presets, &native_project, &version, nullptr,
        LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::Silence));
    REQUIRE(project.plates.size() == 1);
    config.apply(project.plates.front()->config, true);
    for (ModelObject* object : model.objects) {
        object->ensure_on_bed(true);
        object->ensure_on_bed(true);
    }
    Print print;
    print.apply(model, config);
    print.set_status_silent();
    print.process();
    const auto geometry = tree_geometry_signature(print);
    std::set<const ExtrusionEntity*> guards;
    std::size_t patches = 0;
    for (const auto* object : print.objects()) {
        REQUIRE(SupportParameters(*object).support_style == smsTreeOrganic);
        REQUIRE(object->config().tree_support_organic_validate_repair.value);
        for (const auto* layer : object->support_layers()) {
            if (layer->organic_receiver_metadata) {
                const auto& metadata = *layer->organic_receiver_metadata;
                guards.insert(metadata.repair_protected_roots.begin(), metadata.repair_protected_roots.end());
                guards.insert(metadata.excluded_producer_roots.begin(), metadata.excluded_producer_roots.end());
            }
            for (std::size_t i = 0; i < layer->support_fills.size(); ++i)
                if (layer->support_fills.support_flush_source(i) == SupportFlushPathSource::TreeRepair) {
                    ++patches;
                    CHECK(guards.count(layer->support_fills.entities[i]) == 1);
                }
        }
    }
    REQUIRE(patches > 0);
    REQUIRE_FALSE(guards.empty());
    REQUIRE(check_budget(print).support > 0.);
    std::size_t reserved_members = 0;
    for (const auto& tools : print.tool_ordering())
        for (const auto& transition : tools.wiping_extrusions().flush_receiver_plan().transitions)
            for (const auto& receiver : transition.receivers) {
                if (receiver.support_source != FlushReceiver::SupportReceiverSource::OrganicShellProgram) continue;
                for (const auto& member : receiver.support_members) {
                    ++reserved_members;
                    CHECK(guards.count(member.entity) == 0);
                }
            }
    REQUIRE(reserved_members > 0);
    ExportedGCode received;
    REQUIRE_NOTHROW(received.run(print));
    std::size_t completed_members = 0;
    std::istringstream lines(received.text);
    std::string line;
    while (std::getline(lines, line))
        if (line.find("; ORGANIC_SUPPORT_PROGRAM_MEMBER_COMPLETE ") == 0) {
            ++completed_members;
            const auto fields = program_comment_fields(line);
            CHECK(std::stod(fields.at("motion_mm3")) + 1e-5 >= std::stod(fields.at("credit_mm3")));
        }
    CHECK(completed_members == reserved_members);
    CHECK(tree_geometry_signature(print) == geometry);
    refund_all_test_receivers(print);
    ExportedGCode normal;
    REQUIRE_NOTHROW(normal.run(print));
    CHECK(normal.receiver_markers() == 0);
    CHECK(tree_geometry_signature(print) == geometry);
    check_ordinary_shell_totals(received, normal);
}

TEST_CASE("Bug18844 ordinary transitions keep dependent components normal while independent bodies receive",
          "[FlushReceiver][Integration][OrdinarySupportProgram][Bug18844]")
{
    const unsigned walls = GENERATE(1u, 2u);
    INFO("ordinary support walls=" << walls);
    struct QuietLog {
        unsigned previous = get_logging_level();
        QuietLog() { set_logging_level(0); }
        ~QuietLog() { set_logging_level(previous); }
    } quiet_log;
    const auto resources = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources";
    set_resources_dir(resources.string());
    const auto path = boost::filesystem::path(TEST_DATA_DIR) / "flush_receiver" / "bug18844-ordinary-walls.3mf";
    DynamicPrintConfig config = receiver_project_defaults();
    Model model;
    struct ProjectData {
        PlateDataPtrs plates;
        std::vector<Preset*> presets;
        ~ProjectData() {
            release_PlateData_list(plates);
            for (Preset* preset : presets) delete preset;
        }
    } project;
    ConfigSubstitutionContext substitutions(ForwardCompatibilitySubstitutionRule::EnableSilent);
    bool native_project = false;
    Semver version;
    REQUIRE(load_bbs_3mf(path.string().c_str(), &config, &substitutions, &model, &project.plates,
        &project.presets, &native_project, &version, nullptr,
        LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::Silence));
    REQUIRE(project.plates.size() == 1);
    config.apply(project.plates.front()->config, true);
    config.set_deserialize_strict("tree_support_wall_count", std::to_string(walls));
    for (ModelObject* object : model.objects) {
        object->ensure_on_bed(true);
        object->ensure_on_bed(true);
    }
    Print print;
    print.apply(model, config);
    print.set_status_silent();
    print.process();
    REQUIRE(check_budget(print).support > 0.);
    const auto geometry = tree_geometry_signature(print);
    std::set<const ExtrusionEntity*> guards;
    SupportLayer* transition_layer = nullptr;
    const SupportLayer* receiving_layer = nullptr;
    std::size_t guarded_body_roots = 0, guarded_transition_roots = 0, local_transition_layers = 0;
    for (const auto* object : print.objects()) {
        REQUIRE_FALSE(is_tree(object->config().support_type));
        REQUIRE(object->config().tree_support_wall_count.value == walls);
        for (auto* layer : object->support_layers()) {
            if (!layer->ordinary_receiver_metadata) continue;
            const auto& metadata = *layer->ordinary_receiver_metadata;
            REQUIRE(metadata.native_snapshot != nullptr);
            REQUIRE(metadata.source_generation != 0);
            if (!metadata.programs.empty()) receiving_layer = layer;
            if (!metadata.excluded_producer_roots.empty()) {
                CHECK(metadata.programs.empty());
                CHECK(FlushReceiver::collect_ordinary_support_receiver_programs(*object, *layer).empty());
                guards.insert(metadata.excluded_producer_roots.begin(), metadata.excluded_producer_roots.end());
            }
            if (!metadata.ordinary_transition_roots.empty()) {
                ++local_transition_layers;
                transition_layer = layer;
                const auto* dependencies = FlushReceiver::ordinary_support_dependencies(*object, *layer);
                REQUIRE(dependencies != nullptr);
                REQUIRE(dependencies->region_scoped);
                guards.insert(metadata.ordinary_transition_roots.begin(), metadata.ordinary_transition_roots.end());
                for (std::size_t i = 0; i < layer->support_fills.size(); ++i)
                    if (dependencies->interface_protected_components[dependencies->root_components[i]])
                        guards.insert(layer->support_fills.entities[i]);
            }
            for (std::size_t i = 0; i < layer->support_fills.size(); ++i) {
                if (guards.count(layer->support_fills.entities[i]) == 0) continue;
                const auto source = layer->support_fills.support_flush_source(i);
                guarded_body_roots += source == SupportFlushPathSource::BodyShell;
                guarded_transition_roots += source == SupportFlushPathSource::BaseInterface;
            }
        }
    }
    REQUIRE(local_transition_layers > 0);
    REQUIRE(transition_layer != nullptr);
    REQUIRE(receiving_layer != nullptr);
    REQUIRE(guarded_body_roots > 0);
    REQUIRE(guarded_transition_roots > 0);
    const auto expected = program_export_expectation(print);
    REQUIRE(expected.programs > 0);
    std::size_t locally_received = 0;
    for (const auto& tools : print.tool_ordering())
        for (const auto& transition : tools.wiping_extrusions().flush_receiver_plan().transitions)
            for (const auto& receiver : transition.receivers) {
                if (receiver.kind != FlushReceiver::ReceiverKind::SupportBody) continue;
                REQUIRE(receiver.support_layer->ordinary_receiver_metadata->excluded_producer_roots.empty());
                locally_received += !receiver.support_layer->ordinary_receiver_metadata->ordinary_transition_roots.empty();
                for (const auto& member : receiver.support_members)
                    CHECK(guards.count(member.entity) == 0);
            }
    REQUIRE(locally_received > 0);
    ExportedGCode received;
    REQUIRE_NOTHROW(received.run(print));
    // The real project also receives into skeletons and uses its vendor change
    // script. Validate native members against the plan finalized during export,
    // without assuming that every receiver motion has the Support role.
    const auto exported = program_export_expectation(print);
    std::set<ProgramMemberIdentity> completed;
    using ProgramOwner = std::tuple<std::size_t, std::size_t, std::size_t, std::size_t, std::uint64_t>;
    std::map<ProgramOwner, std::size_t> next_member;
    std::istringstream lines(received.text);
    std::string line;
    while (std::getline(lines, line)) {
        if (line.find("; ORDINARY_SUPPORT_PROGRAM_MEMBER_COMPLETE ") != 0) continue;
        const auto fields = program_comment_fields(line);
        auto integer = [&](const char* key) { return std::stoull(fields.at(key)); };
        const ProgramMemberIdentity identity{integer("object"), integer("instance"), integer("layer"),
            integer("program"), integer("member"), integer("root"), integer("gen")};
        const auto found = exported.members.find(identity);
        REQUIRE(found != exported.members.end());
        CHECK(completed.insert(identity).second);
        CHECK(integer("tool") == found->second.tool);
        CHECK(std::stod(fields.at("credit_mm3")) == Approx(found->second.credit).margin(1e-6));
        CHECK(std::stod(fields.at("motion_mm3")) + 1e-5 >= found->second.credit);
        const ProgramOwner owner{integer("object"), integer("instance"), integer("layer"),
            integer("program"), integer("gen")};
        CHECK(integer("member") == next_member[owner]++);
    }
    CHECK(completed.size() == exported.members.size());
    CHECK(received.text.find("; ORDINARY_SUPPORT_PROGRAM_MEMBER_COMPLETE ") != std::string::npos);
    CHECK(tree_geometry_signature(print) == geometry);
    refund_all_test_receivers(print);
    ExportedGCode normal;
    REQUIRE_NOTHROW(normal.run(print));
    CHECK(normal.receiver_markers() == 0);
    CHECK(tree_geometry_signature(print) == geometry);
    check_ordinary_shell_totals(received, normal);

    // Transition ownership is frozen evidence, even on a different stack layer.
    // A change on another protected layer must invalidate the receiving program.
    const auto& program = receiving_layer->ordinary_receiver_metadata->programs.front();
    auto valid = [&] {
        return FlushReceiver::validate_ordinary_support_program(*receiving_layer->object(), *receiving_layer,
            program.program_id, program.source_generation, program.geometry_fingerprint);
    };
    REQUIRE(valid());
    auto& excluded = transition_layer->ordinary_receiver_metadata->ordinary_transition_roots;
    const auto saved = excluded;
    excluded.pop_back();
    CHECK_FALSE(valid());
    excluded = saved;
    REQUIRE(valid());
    excluded.push_back(excluded.front());
    CHECK_FALSE(valid());
    excluded = saved;
    REQUIRE(valid());
    auto& fills = transition_layer->support_fills;
    const auto found = std::find(fills.entities.begin(), fills.entities.end(), excluded.front());
    REQUIRE(found != fills.entities.end());
    const auto index = std::size_t(found - fills.entities.begin());
    fills.set_support_flush_source(index, index + 1, SupportFlushPathSource::Unknown);
    CHECK_FALSE(valid());
}


TEST_CASE("Rafts protect their own paths without disabling eligible support above them",
          "[FlushReceiver][Integration][Bug18843]")
{
    const auto raft_count = GENERATE(1, 10);
    const auto style = GENERATE(0, 1, 2, 3); // Ordinary, sheathed ordinary, Hybrid, Organic.
    CAPTURE(raft_count, style);
    auto config = receiver_config();
    config.set_deserialize_strict("raft_layers", std::to_string(raft_count));
    config.set_deserialize_strict("raft_contact_distance", "0.1");
    config.set_deserialize_strict("flush_into_skeleton", "0");
    if (style == 1) config.set_deserialize_strict("tree_support_wall_count", "1");
    if (style >= 2) {
        config.set_deserialize_strict("support_type", "tree(auto)");
        config.set_deserialize_strict("support_style", style == 2 ? "tree_hybrid" : "organic");
        config.set_deserialize_strict("support_base_pattern_tree", "hollow");
        config.set_deserialize_strict("tree_support_wall_count_tree", "2");
        config.set_deserialize_strict("tree_support_organic_validate_repair", "0");
        config.set_deserialize_strict("tree_support_branch_diameter", "4");
    }
    ReceiverPrintFixture fixture(config, true, true, false, false, false, 1, 8., 24.);
    auto& print = fixture.print;
    const auto geometry = tree_geometry_signature(print);
    std::size_t raft_roots = 0, support_roots = 0;
    for (const auto* object : print.objects())
        for (const auto* layer : object->support_layers())
            for (std::size_t i = 0; i < layer->support_fills.size(); ++i)
                raft_roots += layer->support_fills.support_flush_source(i) == SupportFlushPathSource::Raft ||
                              layer->id() < object->slicing_parameters().raft_layers();
    REQUIRE(raft_roots > 0);
    REQUIRE(check_budget(print).support > 0.);
    for (const auto& tools : print.tool_ordering())
        for (const auto& transition : tools.wiping_extrusions().flush_receiver_plan().transitions)
            for (const auto& receiver : transition.receivers) {
                if (receiver.kind != FlushReceiver::ReceiverKind::SupportBody) continue;
                const auto inspect = [&](std::size_t root, const ExtrusionEntity* entity) {
                    ++support_roots;
                    REQUIRE(entity != nullptr);
                    const auto source = receiver.support_layer->support_fills.support_flush_source(root);
                    CHECK((source == SupportFlushPathSource::BodyInfill || source == SupportFlushPathSource::BodyShell ||
                           source == SupportFlushPathSource::TreeBodyInfill || source == SupportFlushPathSource::TreeBranchShell ||
                           source == SupportFlushPathSource::OrganicContour));
                    std::size_t leaves = 0;
                    probe_leaf_paths(*entity, [&](const ExtrusionPath& path) {
                        ++leaves;
                        CHECK(receiver.support_layer->print_z - path.height >
                              receiver.object->slicing_parameters().raft_contact_top_z + EPSILON);
                    });
                    CHECK(leaves > 0);
                };
                if (FlushReceiver::is_support_program_source(receiver.support_source))
                    for (const auto& member : receiver.support_members) inspect(member.root_index, member.entity);
                else inspect(receiver.source_entity_index, receiver.entity);
            }
    REQUIRE(support_roots > 0);
    ExportedGCode received;
    REQUIRE_NOTHROW(received.run(print));
    CHECK(received.receiver_markers() > 0);
    CHECK(tree_geometry_signature(print) == geometry);
    refund_all_test_receivers(print);
    ExportedGCode normal;
    REQUIRE_NOTHROW(normal.run(print));
    CHECK(normal.receiver_markers() == 0);
    CHECK(tree_geometry_signature(print) == geometry);
    check_ordinary_shell_totals(received, normal);
}

TEST_CASE("Raft protection uses actual leaf bottoms and native tree raft height",
          "[FlushReceiver][Integration][Bug18843][RaftBoundary]")
{
    const bool tree = GENERATE(false, true);
    auto config = receiver_config();
    config.set_deserialize_strict("raft_layers", "1");
    config.set_deserialize_strict("flush_into_skeleton", "0");
    if (tree) {
        config.set_deserialize_strict("support_type", "tree(auto)");
        config.set_deserialize_strict("support_style", "tree_hybrid");
    }
    ReceiverPrintFixture fixture(config);
    const auto& object = *fixture.print.objects().front();
    REQUIRE_FALSE(object.support_layers().empty());
    const double raft_top = object.support_layers().front()->print_z;
    const Flow flow(0.42f, 0.2f, 0.4f);
    ExtrusionPath path(erSupportMaterial, flow.mm3_per_mm(), flow.width(), flow.height());
    path.polyline = Polyline(Points{Point::new_scale(1., 1.), Point::new_scale(2., 1.)});
    // The container has a thin minimum height. A different native leaf can
    // still cross the raft, so container.height cannot authorize the group.
    auto* mutable_object = fixture.print.get_object(std::size_t(0));
    const auto& layer = *(tree ? mutable_object->add_tree_support_layer(99, 0.1, raft_top + 0.4, -1.) :
                               mutable_object->add_support_layer(99, 99, 0.1, raft_top + 0.4));
    REQUIRE(FlushReceiver::support_receiver_above_raft(path, layer, object));
    ExtrusionEntityCollection group;
    group.append(path);
    CHECK(FlushReceiver::support_receiver_above_raft(group, layer, object));
    path.height = 0.4f; // Touches the actual raft top.
    CHECK_FALSE(FlushReceiver::support_receiver_above_raft(path, layer, object));
    group.append(path);
    CHECK_FALSE(FlushReceiver::support_receiver_above_raft(group, layer, object));
    path.height = 0.5f; // Straddles the raft top.
    CHECK_FALSE(FlushReceiver::support_receiver_above_raft(path, layer, object));
    ExtrusionLoop loop(path);
    CHECK_FALSE(FlushReceiver::support_receiver_above_raft(loop, layer, object));
    path.height = std::numeric_limits<float>::quiet_NaN();
    CHECK_FALSE(FlushReceiver::support_receiver_above_raft(path, layer, object));
}

TEST_CASE("Tree raft export rejects an expired anchor before reading its geometry",
          "[FlushReceiver][Integration][Bug18843][RaftSourceIdentity]")
{
    const bool sealed = GENERATE(false, true);
    auto config = receiver_config();
    config.set_deserialize_strict("raft_layers", "1");
    config.set_deserialize_strict("flush_into_skeleton", "0");
    config.set_deserialize_strict("support_type", "tree(auto)");
    config.set_deserialize_strict("support_style", "tree_hybrid");
    config.set_deserialize_strict("support_base_pattern_tree", "hollow");
    config.set_deserialize_strict("tree_support_wall_count_tree", "2");
    config.set_deserialize_strict("tree_support_organic_validate_repair", "0");
    config.set_deserialize_strict("tree_support_branch_diameter", "4");
    ReceiverPrintFixture fixture(config, true, true, false, false, false, 1, 8., 24.);
    for (const auto& tools : fixture.print.tool_ordering())
        for (const auto& transition : tools.wiping_extrusions().flush_receiver_plan().transitions)
            for (const auto& receiver : transition.receivers) {
                if (receiver.support_source != FlushReceiver::SupportReceiverSource::TreeProgram) continue;
                REQUIRE(FlushReceiver::validate_tree_protection_reservation(fixture.print, tools, receiver,
                    transition.new_filament_id, sealed));
                auto expired = receiver;
                expired.source_entity_index = receiver.support_layer->support_fills.size();
                CHECK_FALSE(FlushReceiver::validate_tree_protection_reservation(fixture.print, tools, expired,
                    transition.new_filament_id, sealed));
                // An expired borrow must be rejected by live ownership before
                // dereference. Use an inaccessible sentinel instead of relying
                // on allocator-specific contents of a freed extrusion object.
                expired = receiver;
                expired.entity = reinterpret_cast<const ExtrusionEntity*>(std::uintptr_t(1));
                CHECK_FALSE(FlushReceiver::validate_tree_protection_reservation(fixture.print, tools, expired,
                    transition.new_filament_id, sealed));
                return;
            }
    FAIL("The real Hybrid raft fixture must have a tree program reservation");
}
