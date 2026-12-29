#include <catch2/catch.hpp>

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Exception.hpp"
#include "libslic3r/FDM/FlushReceiver/Plan.hpp"
#include "libslic3r/FDM/NoWipeTowerMaterialChange.hpp"
#include "libslic3r/FDM/WipeTowerTiming.hpp"
#include "libslic3r/FDM/WipeTowerCreality.hpp"
#include "libslic3r/Fill/Tower/FillLayerFilamentWipePacking.hpp"
#include "libslic3r/Fill/Fill.hpp"
#include "libslic3r/GCode.hpp"
#include "libslic3r/GCode/IdlePurgeReplay.hpp"
#include "libslic3r/GCode/IdlePurgeMotion.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/ToolOrdering.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/TextureMapping.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Utils.hpp"

#include <boost/filesystem.hpp>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::FlushReceiver;

namespace {
// Inspect native infill before whole-print density planning and regeneration.
struct InitialInfillStage {
    using Type = void (PrintObject::*)();
    friend Type initial_infill_stage(InitialInfillStage);
};
struct InitialPerimeterStage {
    using Type = void (PrintObject::*)();
    friend Type initial_infill_stage(InitialPerimeterStage);
};
template <class Tag, typename Tag::Type Member>
struct InitialInfillAccess {
    friend typename Tag::Type initial_infill_stage(Tag) { return Member; }
};
template struct InitialInfillAccess<InitialInfillStage, &PrintObject::infill>;
template struct InitialInfillAccess<InitialPerimeterStage, &PrintObject::make_perimeters>;

constexpr double automatic_test_filament_area = PI * 1.75 * 1.75 / 4.;

DynamicPrintConfig automatic_config(bool support = false)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict("prime_tower_toolchange_at_start", "1");
    config.set_num_filaments(2);
    const std::initializer_list<std::pair<const char*, const char*>> settings = {
        {"enable_prime_tower", "0"}, {"flush_into_solid_skeleton", "0"},
        {"single_extruder_multi_material", "1"}, {"multicolor_method", "0"},
        {"nozzle_diameter", "0.4"}, {"filament_diameter", "1.75,1.75"},
        {"filament_map", "1,1"}, {"filament_map_2", "0,0"}, {"filament_map_mode", "Manual"},
        {"filament_type", "PLA;PLA"}, {"filament_soluble", "0,0"}, {"filament_is_support", "0,0"},
        {"filament_colour", "#FFFFFF;#FFFF00"},
        {"filament_flow_ratio", "1,1"}, {"print_flow_ratio", "1"}, {"printer_model", "AutomaticPackingTest"},
        {"nozzle_temperature", "210,210"}, {"nozzle_temperature_initial_layer", "210,210"},
        {"gcode_flavor", "marlin2"}, {"print_sequence", "by layer"}, {"use_relative_e_distances", "1"},
        {"timelapse_type", "-1"}, {"time_lapse_gcode", ""}, {"exclude_object", "0"},
        {"layer_height", "0.2"}, {"initial_layer_print_height", "0.2"},
        {"top_shell_layers", "2"}, {"bottom_shell_layers", "2"},
        {"sparse_infill_density", "5%"}, {"minimum_skeleton_infill_density", "5%"}, {"skin_infill_depth", "0.8"},
        {"locked_skeleton_infill_pattern", "grid"}, {"locked_skin_infill_pattern", "concentric"},
        {"flush_into_objects", "0"}, {"flush_into_infill", "0"},
        {"flush_into_support", support ? "1" : "0"}, {"flush_into_skeleton", "1"}, {"prime_volume", "0"},
        {"enable_support", support ? "1" : "0"}, {"support_type", "normal(auto)"}, {"support_style", "grid"},
        {"support_filament", "0"}, {"support_interface_filament", "0"},
        {"support_interface_top_layers", "2"}, {"support_interface_bottom_layers", "2"},
        {"support_top_z_distance", "0.2"}, {"support_bottom_z_distance", "0.2"},
        {"independent_support_layer_height", "0"}, {"support_base_pattern_spacing", "2"},
        {"support_threshold_angle", "45"}, {"support_critical_regions_only", "0"}, {"tree_support_wall_count", "0"},
        {"raft_layers", "0"}, {"brim_type", "no_brim"}, {"skirt_loops", "0"},
        {"enable_arc_fitting", "0"}, {"wipe", "0"}, {"retraction_length", "0"},
        {"retract_length_toolchange", "0"}, {"z_hop", "0"},
        {"flush_volumes_matrix", "0,80,80,0"}, {"flush_multiplier", "1"},
        {"transmittance_matrix", "0,0.8,0.8,0"},
        // A nonzero tower floor is deliberately present. Automatic full-Q
        // receiving must not inherit a floor belonging to a disabled tower.
        {"filament_minimal_purge_on_wipe_tower", "15,15"},
        {"machine_start_gcode", "G90\nM83\nG92 E0\n"}, {"machine_end_gcode", "M400\n"},
        {"before_layer_change_gcode", "; automatic fixture\n"}, {"layer_change_gcode", ""},
        // Keep the external purge rate explicit for physical E accounting.
        {"change_filament_gcode", "T[next_extruder]\nM221 S100\nM200 D0\nG17\nM83\n; FLUSH_START\nG1 E[flush_length] F30\n; FLUSH_END\nG90\nM83\nG92 E0\n"}
    };
    for (const auto& setting : settings) {
        INFO("automatic fixture option " << setting.first);
        REQUIRE(print_config_def.get(setting.first) != nullptr);
        config.set_deserialize_strict(setting.first, setting.second);
    }
    return config;
}

std::string fill_geometry(const Print& print);

// Two independently generated native objects, with no injected paths, receiver
// tags or proof metadata. The optional cantilever is the verified small normal
// support positive; the large cubes leave room for genuine model-density growth.
struct AutomaticPrintFixture {
    Model model;
    Print print;
    explicit AutomaticPrintFixture(const DynamicPrintConfig& config, bool cantilever = false, bool expected_auto = true,
                                   std::string* native_snapshot = nullptr)
    {
        const auto resources = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources";
        REQUIRE(boost::filesystem::is_directory(resources));
        set_resources_dir(resources.string());
        ModelObject* first = model.add_object();
        first->name = "automatic-first";
        TriangleMesh mesh = cantilever ? make_cube(4., 14., 3.) : make_cube(30., 30., 3.8);
        if (cantilever) {
            mesh.translate(Vec3f(10.f, 0.f, 0.f));
            TriangleMesh roof = make_cube(24., 14., 0.8);
            roof.translate(Vec3f(0.f, 0.f, 3.f));
            mesh.merge(roof);
        }
        first->add_volume(mesh)->config.set_key_value("extruder", new ConfigOptionInt(1));
        first->add_instance()->set_offset(Vec3d(30., 30., 0.));
        if (cantilever)
            first->add_instance()->set_offset(Vec3d(70., 30., 0.));
        first->ensure_on_bed();
        ModelObject* second = model.add_object();
        second->name = "automatic-second";
        second->add_volume(make_cube(30., 30., 3.8))->config.set_key_value("extruder", new ConfigOptionInt(2));
        second->add_instance()->set_offset(Vec3d(cantilever ? 120. : 90., 30., 0.));
        second->ensure_on_bed();
        print.apply(model, config);
        print.set_status_silent();
        bool captured_native = false;
        if (native_snapshot != nullptr)
            print.set_status_callback([&](const PrintBase::SlicingStatus& status) {
                // This public checkpoint follows native simplification and
                // precedes every density trial. Read only; no path injection.
                if (!captured_native && status.percent == 75 &&
                    status.text == "Planning flushing into infill and support") {
                    *native_snapshot = fill_geometry(print);
                    captured_native = true;
                }
            });
        print.process();
        print.set_status_silent(); // Never retain a callback borrowing constructor locals.
        if (native_snapshot != nullptr) REQUIRE(captured_native);
        REQUIRE(automatic_no_wipe_tower_mode_enabled(print) == expected_auto);
        REQUIRE(allocation_eligibility(print) == expected_auto);
        REQUIRE(print.used_physical_extruders().size() == 2);
        for (const PrintObject* object : print.objects()) {
            CHECK_FALSE(object->config().flush_into_objects.value);
            CHECK(object->config().flush_into_infill.value == config.opt_bool("flush_into_infill"));
            CHECK(object->config().flush_into_support.value == config.opt_bool("flush_into_support"));
            CHECK(object->config().flush_into_skeleton.value == config.opt_bool("flush_into_skeleton"));
        }
    }
};

struct AutomaticBudget {
    double required = 0., external = 0., support = 0., model = 0.;
    std::size_t transitions = 0, receivers = 0, full_events = 0;
};

AutomaticBudget automatic_budget(const Print& print)
{
    AutomaticBudget result;
    for (const LayerTools& tools : print.tool_ordering()) {
        std::set<ReceiverKey> claimed;
        for (const TransitionPlan& transition : tools.wiping_extrusions().flush_receiver_plan().transitions) {
            ++result.transitions;
            CHECK(transition.required_mm3 == Approx(80.));
            CHECK(transition.external_min_mm3 == Approx(0.));
            CHECK(transition.external_mm3 + transition.internal_credit_mm3 == Approx(transition.required_mm3).margin(1e-6));
            CHECK(transition.support_credit_mm3() + transition.skeleton_credit_mm3() == Approx(transition.internal_credit_mm3).margin(1e-6));
            result.required += transition.required_mm3;
            result.external += transition.external_mm3;
            result.support += transition.support_credit_mm3();
            result.model += transition.skeleton_credit_mm3();
            if (transition.remaining_credit_mm3() <= 1e-6) ++result.full_events;
            for (const ReceiverReservation& receiver : transition.receivers) {
                ++result.receivers;
                REQUIRE(receiver.entity != nullptr);
                CHECK(claimed.insert(receiver.key()).second);
                CHECK(receiver.credit_mm3 > 0.);
                CHECK(receiver.credit_mm3 <= receiver.expected_print_mm3);
            }
        }
    }
    REQUIRE(result.transitions > 0);
    return result;
}

std::string fill_geometry(const Print& print)
{
    std::ostringstream text;
    text << std::setprecision(17);
    for (const PrintObject* object : print.objects())
        for (const Layer* layer : object->layers()) {
            text << "z=" << layer->print_z << ':' << layer->height << ';';
            for (const LayerRegion* region : layer->regions())
                for (const ExtrusionEntity* entity : region->fills.entities) {
                    text << int(entity->role()) << ':' << entity->total_volume() << ':';
                    Polylines paths;
                    entity->collect_polylines(paths);
                    for (const Polyline& path : paths) {
                        for (const Point& point : path.points) text << point.x() << ',' << point.y() << ';';
                        text << '|';
                    }
                }
        }
    return text.str();
}

std::string first_geometry_difference(const std::string& incremental, const std::string& fresh, const char* subject = "fill")
{
    const auto difference = std::mismatch(incremental.begin(), incremental.end(), fresh.begin(), fresh.end());
    const std::size_t offset = std::size_t(difference.first - incremental.begin());
    const std::size_t begin = offset > 100 ? offset - 100 : 0;
    std::ostringstream text;
    text << "first " << subject << " difference offset=" << offset << " incremental_size=" << incremental.size()
         << " fresh_size=" << fresh.size() << "\nincremental=" << incremental.substr(begin, 240)
         << "\nfresh=" << fresh.substr(std::min(begin, fresh.size()), 240);
    return text.str();
}

// Compare observable density choices and per-surface overrides by stable
// geometry order, never by Surface/LayerRegion addresses belonging to a Print.
std::string automatic_density_choices(const Print& print)
{
    std::ostringstream text;
    text << std::setprecision(17);
    for (const EventDensityTarget& target : print.flush_receiver_density_targets())
        text << target.key.print_z << ':' << target.key.old_extruder << ':' << target.key.new_extruder << ':'
             << target.key.occurrence << ':' << target.requested_density << ':' << target.selected_target << ':'
             << target.targeted_for_growth << ':' << target.maximum_density_fallback << ';';
    for (const PrintObject* object : print.objects())
        for (const Layer* layer : object->layers())
            for (const LayerRegion* region : layer->regions())
                for (const Surface& surface : region->fill_surfaces.surfaces)
                    if (surface.surface_type == stInternal) {
                        text << "z=" << layer->print_z << ':';
                        if (const float* density = print.layer_filament_wipe_packing_sparse_infill_density(*region, surface))
                            text << *density;
                        else
                            text << "native";
                        text << ';';
                    }
    return text.str();
}

// Inspect actual leaves, not an aggregate collection role: a mixed wrapper
// returns erMixed and otherwise hides its skin children from a volume sum.
template<class Visitor>
void visit_automatic_extrusion_leaves(const ExtrusionEntity& entity, const Visitor& visitor)
{
    if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&entity)) {
        for (const ExtrusionEntity* child : collection->entities) {
            REQUIRE(child != nullptr);
            visit_automatic_extrusion_leaves(*child, visitor);
        }
    } else if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(&entity)) {
        for (const ExtrusionPath& path : multi->paths) visitor(path);
    } else if (const auto* loop = dynamic_cast<const ExtrusionLoop*>(&entity)) {
        for (const ExtrusionPath& path : loop->paths) visitor(path);
    } else if (const auto* path = dynamic_cast<const ExtrusionPath*>(&entity)) {
        visitor(*path);
    } else {
        FAIL("Unexpected native extrusion type in the automatic test fixture.");
    }
}

double automatic_skin_volume(const Print& print)
{
    double volume = 0.;
    for (const PrintObject* object : print.objects())
        for (const Layer* layer : object->layers())
            for (const LayerRegion* region : layer->regions())
                for (const ExtrusionEntity* entity : region->fills.entities)
                    visit_automatic_extrusion_leaves(*entity, [&](const ExtrusionPath& path) {
                        if (path.role() == erSkinInfill) volume += path.total_volume();
                    });
    return volume;
}

// This fixture is a simple rectangular cube. Measure its ACTUAL tagged core at
// a middle sparse layer against the native stInternal domain. A UI-band increase
// must move the core boundary inward. This is a geometric protection assertion,
// independent of total erSkin path length, loop clipping, density regrouping or
// the number of separately generated concentric parts.
double automatic_middle_core_clearance(const Print& print)
{
    REQUIRE_FALSE(print.objects().empty());
    const auto& layers = print.objects().front()->layers();
    REQUIRE(layers.size() > 4);
    const Layer& layer = *layers[layers.size() / 2];
    BoundingBox internal_bounds, core_bounds;
    for (const LayerRegion* region : layer.regions()) {
        for (const Surface& surface : region->fill_surfaces.surfaces)
            if (surface.surface_type == stInternal)
                for (const Point& point : surface.expolygon.contour.points)
                    internal_bounds.merge(point);
        for (const ExtrusionEntity* entity : region->fills.entities)
            visit_automatic_extrusion_leaves(*entity, [&](const ExtrusionPath& path) {
                if (path.role() == erInternalInfill && path.is_locked_zag_skeleton())
                    for (const Point& point : path.polyline.points)
                        core_bounds.merge(point);
            });
    }
    REQUIRE(internal_bounds.defined);
    REQUIRE(core_bounds.defined);
    const coord_t clearance = std::min({core_bounds.min.x() - internal_bounds.min.x(),
        core_bounds.min.y() - internal_bounds.min.y(), internal_bounds.max.x() - core_bounds.max.x(),
        internal_bounds.max.y() - core_bounds.max.y()});
    return unscale<double>(clearance);
}

// Configuration comments legitimately differ when an unused optical matrix
// changes. Compare the emitted executable command stream instead of stripping
// arbitrary numeric differences or relying only on internal planner metadata.
std::string automatic_executable_commands(const std::string& gcode)
{
    std::ostringstream output;
    std::istringstream lines(gcode);
    std::string line;
    while (std::getline(lines, line)) {
        line.resize(line.find(';') == std::string::npos ? line.size() : line.find(';'));
        const auto first = line.find_first_not_of(" \t\r");
        if (first == std::string::npos) continue;
        const auto last = line.find_last_not_of(" \t\r");
        output << line.substr(first, last - first + 1) << '\n';
    }
    return output.str();
}

void check_same_automatic_budget(const AutomaticBudget& actual, const AutomaticBudget& expected)
{
    CHECK(actual.transitions == expected.transitions);
    CHECK(actual.receivers == expected.receivers);
    CHECK(actual.full_events == expected.full_events);
    CHECK(actual.required == Approx(expected.required).margin(1e-6));
    CHECK(actual.external == Approx(expected.external).margin(1e-6));
    CHECK(actual.model == Approx(expected.model).margin(1e-6));
    CHECK(actual.support == Approx(expected.support).margin(1e-6));
}

struct ExecutedAutomaticEvent {
    bool full = false;
    std::size_t external_blocks = 0, receivers = 0;
    double required = 0., external = 0., internal = 0.;
};

struct AutomaticGCode {
    boost::filesystem::path path = boost::filesystem::temp_directory_path() /
        boost::filesystem::unique_path("automatic-packing-%%%%-%%%%.gcode");
    GCodeProcessorResult result;
    std::string text;
    ~AutomaticGCode()
    {
        boost::system::error_code error;
        boost::filesystem::remove(path, error);
        boost::filesystem::remove(boost::filesystem::path(path.string() + ".tmp"), error);
    }
    void run(Print& print)
    {
        print.export_gcode(path.string(), &result);
        print.wait_for_gcode_write();
        std::ifstream input(path.string(), std::ios::binary);
        REQUIRE(input.good());
        text.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
        REQUIRE_FALSE(text.empty());
    }
    // Independently integrate emitted E, including mode changes and retract
    // recovery. Generated audit volumes are not used as the measured result.
    std::vector<ExecutedAutomaticEvent> events() const
    {
        std::vector<ExecutedAutomaticEvent> events;
        ExecutedAutomaticEvent current;
        bool active = false, in_external = false, in_receiver = false, relative_e = false;
        double e_position = 0., debt = 0.;
        std::istringstream lines(text);
        std::string line;
        while (std::getline(lines, line)) {
            if (line.find("; FLUSH_RECEIVER_EXECUTION ") == 0) {
                REQUIRE_FALSE(active);
                current = {};
                current.full = line.find("route=internal_full_coverage") != std::string::npos;
                active = true;
            } else if (line.find("; FLUSH_RECEIVER_EVENT ") == 0) {
                REQUIRE(active);
                REQUIRE_FALSE(in_external);
                REQUIRE_FALSE(in_receiver);
                const auto position = line.find(" required_mm3=");
                REQUIRE(position != std::string::npos);
                current.required = std::stod(line.substr(position + std::string(" required_mm3=").size()));
                events.push_back(current);
                active = false;
            } else if (line.find("; FLUSH_START") == 0) {
                in_external = true;
                if (active) ++current.external_blocks;
            } else if (line.find("; FLUSH_END") == 0) {
                in_external = false;
            } else if (line.find("; FLUSH_RECEIVER_START ") == 0) {
                REQUIRE(active);
                in_receiver = true;
                ++current.receivers;
            } else if (line.find("; FLUSH_RECEIVER_END") == 0) {
                in_receiver = false;
            }
            std::istringstream words(line.substr(0, line.find(';')));
            std::string command, word;
            words >> command;
            if (command == "M82" || command == "G90") relative_e = false; // This fixture uses Marlin.
            if (command == "M83" || command == "G91") relative_e = true;
            bool has_e = false;
            double e_value = 0.;
            while (words >> word)
                if (word.size() > 1 && word[0] == 'E') {
                    e_value = std::stod(word.substr(1));
                    has_e = true;
                }
            if (command == "G92" && has_e) e_position = e_value;
            if (command != "G1" || !has_e) continue;
            const double delta = relative_e ? e_value : e_value - e_position;
            e_position = relative_e ? e_position + e_value : e_value;
            if (delta < 0.) { debt -= delta; continue; }
            const double deposited = std::max(0., delta - debt);
            debt = std::max(0., debt - delta);
            if (active && in_external) current.external += deposited * automatic_test_filament_area;
            if (active && in_receiver) current.internal += deposited * automatic_test_filament_area;
        }
        REQUIRE_FALSE(active);
        return events;
    }
};

void check_executed_budget(const AutomaticGCode& output, const AutomaticBudget& budget)
{
    const auto events = output.events();
    REQUIRE(events.size() == budget.transitions);
    std::size_t full = 0, receivers = 0;
    for (const auto& event : events) {
        CHECK(event.required == Approx(80.));
        if (!event.full) {
            CHECK(event.receivers == 0);
            CHECK(event.internal == 0.);
            CHECK(event.external_blocks > 0);
        }
        receivers += event.receivers;
        if (event.full) {
            ++full;
            CHECK(event.external_blocks == 0);
            CHECK(event.external == Approx(0.).margin(1e-9));
            CHECK(event.internal + 1e-5 >= event.required);
        }
    }
    CHECK(full == budget.full_events);
    CHECK(receivers == budget.receivers);
}
} // namespace

TEST_CASE("Disabling all receivers leaves native geometry outside the flush ledger",
          "[FlushReceiver][SourceSelection][SelectionDensity]")
{
    auto config = automatic_config(true);
    config.set_deserialize_strict("flush_into_infill", "0");
    config.set_deserialize_strict("flush_into_skeleton", "0");
    config.set_deserialize_strict("flush_into_support", "0");
    AutomaticPrintFixture fixture(config, true);
    const auto budget = automatic_budget(fixture.print);
    CHECK(budget.support == Approx(0.));
    CHECK(budget.model == Approx(0.));
    CHECK(budget.receivers == 0);
    CHECK(budget.external == Approx(budget.required));
    CHECK_FALSE(FillTower::model_density_mode_enabled(fixture.print));
    CHECK(fixture.print.flush_receiver_density_targets().empty());
}

TEST_CASE("Selected infill plans and executes full-Q automatic model packing", "[FlushReceiver][AutomaticNoTower][ModelOnly]")
{
    AutomaticPrintFixture fixture(automatic_config());
    REQUIRE(FillTower::model_density_mode_enabled(fixture.print));
    for (const PrintObject* object : fixture.print.objects()) CHECK(object->support_layers().empty());
    const auto budget = automatic_budget(fixture.print);
    REQUIRE(budget.model > 0.);
    REQUIRE(budget.full_events > 0);
    CHECK(budget.support == Approx(0.));
    REQUIRE_FALSE(fixture.print.flush_receiver_density_targets().empty());
    AutomaticGCode output;
    output.run(fixture.print);
    check_same_automatic_budget(automatic_budget(fixture.print), budget);
    check_executed_budget(output, budget);
    CHECK(output.text.find("; FLUSH_RECEIVER_START SKELETON") != std::string::npos);
}


TEST_CASE("Texture mapped skeletons retain their physical host through planning and export",
          "[FlushReceiver][AutomaticNoTower][TextureReceiver]")
{
    auto config = automatic_config();
    const bool white_mapped_host = GENERATE(false, true);
    const bool legacy_volume_mapping = GENERATE(false, true);
    CAPTURE(white_mapped_host, legacy_volume_mapping);
    if (legacy_volume_mapping) {
        config.set_deserialize_strict("sparse_infill_density", "50%");
        config.set_deserialize_strict("minimum_skeleton_infill_density", "50%");
    }
    config.set_deserialize_strict("filament_colour", white_mapped_host ? "#202020;#FFFFFF" : "#202020;#404040");
    TextureMappingZone zone;
    zone.stable_id = 101;
    zone.component_ids = {1, 2};
    zone.sidewall_options.modulation_mode = TextureMappingModulationMode::LineWidth;
    zone.sidewall_options.td_calibration_mode = TextureMappingTDCalibrationMode::None;
    TextureMappingManager manager;
    REQUIRE(manager.try_replace_zones({zone}, TextureMappingIdContext{2, 0}));
    config.set("texture_mapping_definitions", manager.serialize_definitions());
    const auto resources = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources";
    set_resources_dir(resources.string());
    Model model;
    auto* mapped = model.add_object();
    mapped->name = "mapped-receiver";
    auto* volume = mapped->add_volume(make_cube(30., 30., 3.8));
    mapped->config.set("extruder", 1);
    if (legacy_volume_mapping) {
        const auto runtime_id = manager.runtime_id_for_stable_id(zone.stable_id);
        REQUIRE(runtime_id.has_value());
        volume->config.set("wall_filament", int(*runtime_id));
        auto sibling_mesh = make_cube(30., 30., 3.8);
        sibling_mesh.translate(36., 0., 0.);
        auto* sibling = mapped->add_volume(sibling_mesh);
        sibling->config.set("wall_filament", 1);
    } else {
        REQUIRE(set_texture_mapping_object_binding(mapped->config, zone.stable_id));
    }
    ImageTextureData texture;
    texture.image.width = texture.image.height = 1;
    texture.image.alpha_mode = RgbaRasterAlphaMode::Straight;
    texture.image.pixels_rgba = {0, 0, 0, 0};
    texture.triangle_uvs.resize(volume->mesh().its.indices.size());
    for (auto& uv : texture.triangle_uvs) {
        uv.valid = 1;
        uv.uv = {Vec2f(.5f, .5f), Vec2f(.5f, .5f), Vec2f(.5f, .5f)};
    }
    REQUIRE(volume->surface_color_data.replace_image_texture(std::move(texture), volume->mesh().its));
    mapped->add_instance()->set_offset(Vec3d(30., 30., 0.));
    mapped->ensure_on_bed();
    auto* other = model.add_object();
    other->add_volume(make_cube(30., 30., 3.8))->config.set("extruder", 1);
    other->add_instance()->set_offset(Vec3d(90., 30., 0.));
    other->ensure_on_bed();
    Print print;
    print.apply(model, config);
    print.set_status_silent();
    // Check the first native fill pass, before density planning can mask a
    // wrong host colour by regenerating the complete object's infill.
    for (const auto* object : print.objects()) {
        (const_cast<PrintObject*>(object)->*initial_infill_stage(InitialPerimeterStage{}))();
        (const_cast<PrintObject*>(object)->*initial_infill_stage(InitialInfillStage{}))();
    }
    if (legacy_volume_mapping && white_mapped_host) {
        std::size_t initial_white_siblings = 0;
        for (const auto* object : print.objects())
            for (const auto* layer : object->layers()) {
                if (layer->id() < 3 || layer->id() + 3 >= object->layers().size()) continue;
                for (const auto* region : layer->regions()) {
                    if (region->region().config().wall_filament.value != 1 ||
                        region->perimeters.texture_mapping_extruder_override != 1) continue;
                    ++initial_white_siblings;
                    double skin = 0.;
                    for (const auto* entity : region->fills.entities)
                        visit_automatic_extrusion_leaves(*entity, [&](const ExtrusionPath& path) {
                            if (path.role() == erSkinInfill) skin += path.total_volume();
                        });
                    CHECK(skin > 0.);
                }
            }
        REQUIRE(initial_white_siblings > 0);
    }
    print.process();
    REQUIRE(automatic_no_wipe_tower_mode_enabled(print));
    std::size_t mapped_receivers = 0;
    std::size_t remapped_receivers = 0;
    std::size_t receiving_white_siblings = 0;
    for (const LayerTools& tools : print.tool_ordering())
        for (const auto& event : tools.wiping_extrusions().flush_receiver_plan().transitions)
            for (const auto& receiver : event.receivers) {
                if (receiver.kind != ReceiverKind::Skeleton ||
                    receiver.region->fills.texture_mapping_extruder_override < 0)
                    continue;
                ++mapped_receivers;
                if (receiver.original_extruder != 0) ++remapped_receivers;
                const int host = receiver.region->perimeters.texture_mapping_extruder_override;
                CHECK(no_wipe_tower_host_wall_filament(*receiver.region) == host + 1);
                CHECK(no_wipe_tower_skin_infill_depth(print.config(), *receiver.region) ==
                      Approx(white_mapped_host && host == 1 ? .8 : 0.));
                CHECK(receiver.original_extruder ==
                      unsigned(receiver.region->fills.texture_mapping_extruder_override));
                double skin = 0.;
                for (const auto* entity : receiver.region->fills.entities)
                    visit_automatic_extrusion_leaves(*entity, [&](const ExtrusionPath& path) {
                        if (path.role() == erSkinInfill) skin += path.total_volume();
                    });
                if (white_mapped_host && host == 1) {
                    CHECK(skin > 0.);
                    if (receiver.region->region().config().wall_filament.value == 1)
                        ++receiving_white_siblings;
                } else {
                    CHECK(skin == Approx(0.));
                }
            }
    REQUIRE(mapped_receivers > 0);
    REQUIRE(remapped_receivers > 0);
    if (legacy_volume_mapping && white_mapped_host)
        REQUIRE(receiving_white_siblings > 0);
    AutomaticGCode output;
    REQUIRE_NOTHROW(output.run(print));
    CHECK(output.text.find("; FLUSH_RECEIVER_START SKELETON") != std::string::npos);
}

TEST_CASE("Model density raises only the region needed to close the deficit regardless of object order",
          "[FlushReceiver][AutomaticNoTower][RegionDensitySelection]")
{
    const bool reversed = GENERATE(false, true);
    CAPTURE(reversed);
    auto config = automatic_config();
    config.set_deserialize_strict("sparse_infill_density", "10%");
    config.set_deserialize_strict("minimum_skeleton_infill_density", "15%");
    config.set_deserialize_strict("filament_colour", "#FFFFFF;#FF0000");
    config.set_deserialize_strict("filament_flow_ratio", "0.97,0.97");
    config.set_deserialize_strict("flush_volumes_matrix", "0,27,80,0");
    const auto resources = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources";
    set_resources_dir(resources.string());
    Model model;
    for (int index = 0; index < 2; ++index) {
        const bool large = (index == 0) != reversed;
        ModelObject* object = model.add_object();
        object->name = large ? "large-receiver" : "small-receiver";
        object->add_volume(large ? make_cube(24., 60., 3.8) : make_cube(12., 12., 3.8))
            ->config.set_key_value("extruder", new ConfigOptionInt(large ? 1 : 2));
        object->add_instance()->set_offset(Vec3d(30. + 70. * index, 30., 0.));
        object->ensure_on_bed();
    }
    Print print;
    print.apply(model, config);
    print.set_status_silent();
    print.process();
    bool large_grew = false;
    std::size_t covered_high_demand = 0, checked_small_surfaces = 0;
    for (const PrintObject* object : print.objects()) {
        const bool large = object->model_object()->name == "large-receiver";
        for (const Layer* layer : object->layers())
            for (const LayerRegion* region : layer->regions())
                for (const Surface& surface : region->fill_surfaces.surfaces) {
                    if (surface.surface_type != stInternal) continue;
                    const float* density = print.layer_filament_wipe_packing_sparse_infill_density(*region, surface);
                    if (large) large_grew = large_grew || (density != nullptr && *density > 15.f);
                    else {
                        ++checked_small_surfaces;
                        CHECK((density == nullptr || *density <= 15.f));
                    }
                }
    }
    for (const LayerTools& tools : print.tool_ordering())
        for (const auto& transition : tools.wiping_extrusions().flush_receiver_plan().transitions) {
            CHECK(transition.external_mm3 + transition.internal_credit_mm3 ==
                  Approx(transition.required_mm3).margin(1e-6));
            if (transition.required_mm3 == 80. && transition.remaining_credit_mm3() == 0.)
                ++covered_high_demand;
        }
    CHECK(large_grew);
    CHECK(checked_small_surfaces > 0);
    CHECK(covered_high_demand > 0);
}


TEST_CASE("Model density and flushing allocations survive export at either external purge rate",
          "[FlushReceiver][AutomaticNoTower][ModelDensityExport]")
{
    const auto purge_rate = GENERATE(30, 200);
    CAPTURE(purge_rate);
    auto config = automatic_config();
    auto change = config.opt_string("change_filament_gcode");
    const auto rate = change.find(" F30\n");
    REQUIRE(rate != std::string::npos);
    change.replace(rate, std::string(" F30\n").size(), " F" + std::to_string(purge_rate) + "\n");
    config.set_deserialize_strict("change_filament_gcode", change);
    std::string native_geometry;
    AutomaticPrintFixture fixture(config, false, true, &native_geometry);
    REQUIRE_FALSE(native_geometry.empty());
    REQUIRE(fill_geometry(fixture.print) != native_geometry);
    const auto selected_budget = automatic_budget(fixture.print);
    REQUIRE(selected_budget.full_events > 0);
    REQUIRE_FALSE(fixture.print.flush_receiver_density_targets().empty());
    const auto selected_density = automatic_density_choices(fixture.print);

    unsigned slicing_checkpoints = 0;
    fixture.print.set_status_callback([&](const PrintBase::SlicingStatus& status) {
        if (status.percent == 70 && status.text == "Generating skirt & brim")
            ++slicing_checkpoints;
    });
    AutomaticGCode output;
    output.run(fixture.print);
    CHECK(slicing_checkpoints == 0);
    CHECK(static_cast<bool>(automatic_density_choices(fixture.print) == selected_density));
    check_same_automatic_budget(automatic_budget(fixture.print), selected_budget);
    check_executed_budget(output, selected_budget);
    CHECK(output.result.print_statistics.modes[
        static_cast<std::size_t>(PrintEstimatedStatistics::ETimeMode::Normal)].model_time_s() > 0.);

    AutomaticGCode repeat;
    repeat.run(fixture.print);
    fixture.print.set_status_silent();
    CHECK(slicing_checkpoints == 0);
    CHECK(static_cast<bool>(automatic_density_choices(fixture.print) == selected_density));
    check_same_automatic_budget(automatic_budget(fixture.print), selected_budget);
    check_executed_budget(repeat, selected_budget);
    CHECK(static_cast<bool>(automatic_executable_commands(repeat.text) == automatic_executable_commands(output.text)));
}

TEST_CASE("Selected native ordinary support contributes before model infill", "[FlushReceiver][AutomaticNoTower][OrdinarySupport]")
{
    AutomaticPrintFixture fixture(automatic_config(true), true);
    std::size_t body_groups = 0;
    for (const PrintObject* object : fixture.print.objects())
        for (const SupportLayer* layer : object->support_layers())
            for (std::size_t index = 0; index < layer->support_fills.size(); ++index)
                if (layer->support_fills.support_flush_source(index) == SupportFlushPathSource::BodyInfill) ++body_groups;
    REQUIRE(body_groups > 0);
    const auto budget = automatic_budget(fixture.print);
    REQUIRE(budget.support > 0.);
    AutomaticGCode output;
    output.run(fixture.print);
    check_executed_budget(output, budget);
    CHECK(output.text.find("; FLUSH_RECEIVER_START SUPPORT_BODY") != std::string::npos);
}

TEST_CASE("Zero sparse density cannot create automatic model capacity from default skeleton density", "[FlushReceiver][AutomaticNoTower][ZeroInfill]")
{
    auto config = automatic_config();
    config.set_deserialize_strict("sparse_infill_density", "0%");
    config.set_deserialize_strict("minimum_skeleton_infill_density", "15%");
    AutomaticPrintFixture fixture(config);
    CHECK_FALSE(FillTower::model_density_mode_enabled(fixture.print));
    CHECK(fixture.print.flush_receiver_density_targets().empty());
    const auto budget = automatic_budget(fixture.print);
    CHECK(budget.model == Approx(0.));
    CHECK(budget.receivers == 0);
    CHECK(budget.external == Approx(budget.required).margin(1e-6));
    for (const PrintObject* object : fixture.print.objects())
        for (const Layer* layer : object->layers())
            for (const LayerRegion* region : layer->regions())
                for (const ExtrusionEntity* entity : region->fills.entities)
                    CHECK(entity->role() != erInternalInfill);
    AutomaticGCode output;
    output.run(fixture.print);
    check_executed_budget(output, budget);
    CHECK(output.text.find("; FLUSH_RECEIVER_START ") == std::string::npos);
}

TEST_CASE("Automatic concentric protection ignores optical matrix depth", "[FlushReceiver][AutomaticNoTower][ConcentricProtection]")
{
    auto config = automatic_config();
    AutomaticPrintFixture incremental(config);
    const auto old_geometry = fill_geometry(incremental.print);
    const auto old_density = automatic_density_choices(incremental.print);
    const auto old_budget = automatic_budget(incremental.print);
    REQUIRE(old_budget.model > 0.);
    REQUIRE(old_budget.full_events > 0);
    REQUIRE(automatic_skin_volume(incremental.print) > 0.);
    AutomaticGCode before;
    before.run(incremental.print);
    check_executed_budget(before, old_budget);

    // Legacy automatic concentric protection is the UI depth, not the maximum
    // directed optical entry. A large valid entry must neither thicken skin nor
    // force a different joint-density choice, even after incremental rebuilding.
    config.set_deserialize_strict("transmittance_matrix", "0,4,4,0");
    incremental.print.apply(incremental.model, config);
    incremental.print.process();
    CHECK(static_cast<bool>(fill_geometry(incremental.print) == old_geometry));
    CHECK(static_cast<bool>(automatic_density_choices(incremental.print) == old_density));
    const auto increment_budget = automatic_budget(incremental.print);
    check_same_automatic_budget(increment_budget, old_budget);
    AutomaticPrintFixture fresh(config);
    CHECK(static_cast<bool>(fill_geometry(incremental.print) == fill_geometry(fresh.print)));
    CHECK(static_cast<bool>(automatic_density_choices(incremental.print) == automatic_density_choices(fresh.print)));
    const auto fresh_budget = automatic_budget(fresh.print);
    check_same_automatic_budget(increment_budget, fresh_budget);
    AutomaticGCode increment_output, fresh_output;
    increment_output.run(incremental.print);
    fresh_output.run(fresh.print);
    check_executed_budget(increment_output, increment_budget);
    check_executed_budget(fresh_output, fresh_budget);
    CHECK(static_cast<bool>(automatic_executable_commands(increment_output.text) == automatic_executable_commands(before.text)));
    CHECK(static_cast<bool>(automatic_executable_commands(increment_output.text) == automatic_executable_commands(fresh_output.text)));
}

TEST_CASE("Automatic concentric UI depth remains a real incremental geometry guard", "[FlushReceiver][AutomaticNoTower][ConcentricProtection][SkinDepthInvalidation]")
{
    auto config = automatic_config();
    // A large optical entry must not mask the independently configured UI edit.
    config.set_deserialize_strict("transmittance_matrix", "0,4,4,0");
    AutomaticPrintFixture incremental(config);
    const auto old_geometry = fill_geometry(incremental.print);
    const double old_skin_volume = automatic_skin_volume(incremental.print);
    REQUIRE(old_skin_volume > 0.);
    const double old_core_clearance = automatic_middle_core_clearance(incremental.print);
    config.set_deserialize_strict("skin_infill_depth", "2.4");
    incremental.print.apply(incremental.model, config);
    for (const PrintObject* object : incremental.print.objects()) CHECK_FALSE(object->is_step_done(posInfill));
    incremental.print.process();
    const auto increment_geometry = fill_geometry(incremental.print);
    CHECK(static_cast<bool>(increment_geometry != old_geometry));
    const double new_core_clearance = automatic_middle_core_clearance(incremental.print);
    INFO("Actual middle-layer core clearance " << old_core_clearance << " -> " << new_core_clearance << " mm");
    // The UI edit is 1.6 mm. Require a substantial real inward movement rather
    // than assuming discretized concentric path volume is monotonic in band area.
    CHECK(new_core_clearance > old_core_clearance + 0.5);
    AutomaticPrintFixture fresh(config);
    CHECK(static_cast<bool>(increment_geometry == fill_geometry(fresh.print)));
    CHECK(static_cast<bool>(automatic_density_choices(incremental.print) == automatic_density_choices(fresh.print)));
    const auto increment_budget = automatic_budget(incremental.print);
    const auto fresh_budget = automatic_budget(fresh.print);
    check_same_automatic_budget(increment_budget, fresh_budget);
    AutomaticGCode increment_output, fresh_output;
    increment_output.run(incremental.print);
    fresh_output.run(fresh.print);
    check_executed_budget(increment_output, increment_budget);
    check_executed_budget(fresh_output, fresh_budget);
    CHECK(static_cast<bool>(automatic_executable_commands(increment_output.text) == automatic_executable_commands(fresh_output.text)));
}

TEST_CASE("Zero automatic skin depth remains zero for every pattern", "[FlushReceiver][AutomaticNoTower][SkinSaving]")
{
    auto config = automatic_config();
    config.set_deserialize_strict("filament_colour", "#FFFFFF;#FFFF00");
    config.set_deserialize_strict("locked_skin_infill_pattern", GENERATE("concentric", "zig-zag"));
    config.set_deserialize_strict("skin_infill_depth", "0");
    config.set_deserialize_strict("transmittance_matrix", "0,4,4,0");
    AutomaticPrintFixture zero(config);
    config.set_deserialize_strict("skin_infill_depth", "0.8");
    AutomaticPrintFixture positive(config);
    CHECK(automatic_skin_volume(zero.print) == Approx(0.));
    CHECK(automatic_skin_volume(positive.print) > 0.);
    CHECK(automatic_budget(zero.print).model > 0.);
}

TEST_CASE("Automatic skin follows host wall color and only retained receiving regions", "[FlushReceiver][AutomaticNoTower][SkinSaving]")
{
    auto config = automatic_config();
    config.set_deserialize_strict("filament_colour", "#000000;#FFFF00");
    config.set_deserialize_strict("locked_skin_infill_pattern", GENERATE("concentric", "zig-zag"));
    config.set_deserialize_strict("transmittance_matrix", "0,4,4,0");
    AutomaticPrintFixture fixture(config);
    std::set<const LayerRegion*> receiving;
    for (const LayerTools& tools : fixture.print.tool_ordering())
        for (const TransitionPlan& transition : tools.wiping_extrusions().flush_receiver_plan().transitions)
            for (const ReceiverReservation& receiver : transition.receivers)
                if (receiver.kind == ReceiverKind::Skeleton) receiving.insert(receiver.region);
    REQUIRE_FALSE(receiving.empty());
    double yellow_skin = 0.;
    for (const PrintObject* object : fixture.print.objects())
        for (const Layer* layer : object->layers())
            for (const LayerRegion* region : layer->regions()) {
                double skin = 0.;
                for (const ExtrusionEntity* entity : region->fills.entities)
                    visit_automatic_extrusion_leaves(*entity, [&](const ExtrusionPath& path) {
                        if (path.role() == erSkinInfill) skin += path.total_volume();
                    });
                if (region->region().config().wall_filament.value == 1 || receiving.count(region) == 0)
                    CHECK(skin == Approx(0.));
                else
                    yellow_skin += skin;
            }
    CHECK(yellow_skin > 0.);
    AutomaticGCode output;
    output.run(fixture.print);
    check_executed_budget(output, automatic_budget(fixture.print));
}

TEST_CASE("Unused automatic skin is cleared and demand edits restore receiving protection", "[FlushReceiver][AutomaticNoTower][SkinSaving]")
{
    auto config = automatic_config();
    config.set_deserialize_strict("filament_colour", "#FFFFFF;#FFFF00");
    config.set_deserialize_strict("flush_volumes_matrix", "0,0,0,0");
    AutomaticPrintFixture incremental(config);
    CHECK(automatic_skin_volume(incremental.print) == Approx(0.));
    config.set_deserialize_strict("flush_volumes_matrix", "0,80,80,0");
    incremental.print.apply(incremental.model, config);
    incremental.print.process();
    AutomaticPrintFixture fresh(config);
    CHECK(automatic_skin_volume(incremental.print) > 0.);
    CHECK(static_cast<bool>(fill_geometry(incremental.print) == fill_geometry(fresh.print)));
    check_same_automatic_budget(automatic_budget(incremental.print), automatic_budget(fresh.print));
}

TEST_CASE("Automatic skin color-only edits rebuild to fresh geometry", "[FlushReceiver][AutomaticNoTower][SkinSaving]")
{
    auto config = automatic_config();
    config.set_deserialize_strict("filament_colour", "#000000;#0000FF");
    AutomaticPrintFixture incremental(config);
    CHECK(automatic_skin_volume(incremental.print) == Approx(0.));
    config.set_deserialize_strict("filament_colour", "#FFFFFF;#FFFF00");
    incremental.print.apply(incremental.model, config);
    incremental.print.process();
    AutomaticPrintFixture fresh(config);
    CHECK(automatic_skin_volume(incremental.print) > 0.);
    CHECK(static_cast<bool>(fill_geometry(incremental.print) == fill_geometry(fresh.print)));
    check_same_automatic_budget(automatic_budget(incremental.print), automatic_budget(fresh.print));
}

TEST_CASE("Nonconcentric automatic host protection ignores optical-only edits", "[FlushReceiver][AutomaticNoTower][OpticalInvalidation]")
{
    auto config = automatic_config();
    config.set_deserialize_strict("locked_skin_infill_pattern", "zig-zag");
    AutomaticPrintFixture incremental(config);
    const auto old_geometry = fill_geometry(incremental.print);
    const double old_skin_volume = automatic_skin_volume(incremental.print);
    REQUIRE(old_skin_volume > 0.);
    config.set_deserialize_strict("transmittance_matrix", "0,2.4,2.4,0");
    incremental.print.apply(incremental.model, config);
    for (const PrintObject* object : incremental.print.objects()) CHECK_FALSE(object->is_step_done(posInfill));
    incremental.print.process();
    const auto increment_geometry = fill_geometry(incremental.print);
    CHECK(static_cast<bool>(increment_geometry == old_geometry));
    CHECK(automatic_skin_volume(incremental.print) == Approx(old_skin_volume));
    AutomaticPrintFixture fresh(config);
    CHECK(static_cast<bool>(increment_geometry == fill_geometry(fresh.print)));
    CHECK(static_cast<bool>(automatic_density_choices(incremental.print) == automatic_density_choices(fresh.print)));
    const auto increment_budget = automatic_budget(incremental.print);
    const auto fresh_budget = automatic_budget(fresh.print);
    check_same_automatic_budget(increment_budget, fresh_budget);
    AutomaticGCode increment_output, fresh_output;
    increment_output.run(incremental.print);
    fresh_output.run(fresh.print);
    check_executed_budget(increment_output, increment_budget);
    check_executed_budget(fresh_output, fresh_budget);
    CHECK(static_cast<bool>(automatic_executable_commands(increment_output.text) == automatic_executable_commands(fresh_output.text)));
}

TEST_CASE("Automatic host-color protection does not require an optical matrix", "[FlushReceiver][AutomaticNoTower][ConcentricProtection][InvalidOpticalMatrix]")
{
    const bool concentric = GENERATE(true, false);
    const char* unavailable_matrix = GENERATE("", "0,0.8,0.8");
    auto config = automatic_config(true);
    config.set_deserialize_strict("locked_skin_infill_pattern", concentric ? "concentric" : "zig-zag");
    config.set_deserialize_strict("transmittance_matrix", unavailable_matrix);
    AutomaticPrintFixture fixture(config, true);
    const auto budget = automatic_budget(fixture.print);
    auto valid_config = config;
    valid_config.set_deserialize_strict("transmittance_matrix", "0,0.8,0.8,0");
    AutomaticPrintFixture valid(valid_config, true);
    REQUIRE(budget.model > 0.);
    REQUIRE(budget.support > 0.);
    REQUIRE(budget.full_events > 0);
    CHECK(static_cast<bool>(fill_geometry(fixture.print) == fill_geometry(valid.print)));
    CHECK(static_cast<bool>(automatic_density_choices(fixture.print) == automatic_density_choices(valid.print)));
    check_same_automatic_budget(budget, automatic_budget(valid.print));
}

TEST_CASE("Leaving automatic layer printing restores native geometry and reentering matches fresh packing", "[FlushReceiver][AutomaticNoTower][SequenceInvalidation]")
{
    auto config = automatic_config();
    AutomaticPrintFixture incremental(config);
    const auto original_budget = automatic_budget(incremental.print);
    REQUIRE(original_budget.full_events > 0);
    config.set_deserialize_strict("print_sequence", "by object");
    incremental.print.apply(incremental.model, config);
    for (const PrintObject* object : incremental.print.objects()) {
        // Internal bridge angles are prepared from the effective lower-layer
        // anchoring pattern. A mode edge changes that pattern, not just paths.
        CHECK_FALSE(object->is_step_done(posPrepareInfill));
        CHECK_FALSE(object->is_step_done(posInfill));
        CHECK_FALSE(object->is_step_done(posSimplifyInfill));
    }
    incremental.print.process();
    CHECK_FALSE(automatic_no_wipe_tower_mode_enabled(incremental.print));
    CHECK_FALSE(FillTower::model_density_mode_enabled(incremental.print));
    CHECK(incremental.print.flush_receiver_density_targets().empty());
    AutomaticPrintFixture native_objects(config, false, false);
    const auto incremental_objects_geometry = fill_geometry(incremental.print);
    const auto fresh_objects_geometry = fill_geometry(native_objects.print);
    INFO(first_geometry_difference(incremental_objects_geometry, fresh_objects_geometry));
    CHECK(static_cast<bool>(incremental_objects_geometry == fresh_objects_geometry));

    config.set_deserialize_strict("print_sequence", "by layer");
    incremental.print.apply(incremental.model, config);
    for (const PrintObject* object : incremental.print.objects()) {
        CHECK_FALSE(object->is_step_done(posPrepareInfill));
        CHECK_FALSE(object->is_step_done(posInfill));
        CHECK_FALSE(object->is_step_done(posSimplifyInfill));
    }
    incremental.print.process();
    REQUIRE(automatic_no_wipe_tower_mode_enabled(incremental.print));
    AutomaticPrintFixture fresh_layers(config);
    CHECK(static_cast<bool>(fill_geometry(incremental.print) == fill_geometry(fresh_layers.print)));
    const auto restored = automatic_budget(incremental.print);
    const auto fresh = automatic_budget(fresh_layers.print);
    CHECK(restored.transitions == fresh.transitions);
    CHECK(restored.receivers == fresh.receivers);
    CHECK(restored.full_events == fresh.full_events);
    CHECK(restored.model == Approx(fresh.model).margin(1e-6));
    CHECK(restored.external == Approx(fresh.external).margin(1e-6));
    CHECK(incremental.print.flush_receiver_density_targets().size() == fresh_layers.print.flush_receiver_density_targets().size());
    AutomaticGCode output;
    output.run(incremental.print);
    check_executed_budget(output, restored);
}

TEST_CASE("Full-Q cropping cannot conceal duplicate or foreign expanded tool loading", "[FlushReceiver][AutomaticNoTower][AtomicTemplate]")
{
    const bool foreign = GENERATE(false, true);
    auto config = automatic_config();
    const std::string valid_template = config.opt_string("change_filament_gcode");
    AutomaticPrintFixture fixture(config);
    double target_z = 0.;
    unsigned int target_old = 0, target_new = 0;
    bool found_full = false;
    for (const LayerTools& tools : fixture.print.tool_ordering())
        for (const TransitionPlan& transition : tools.wiping_extrusions().flush_receiver_plan().transitions)
            if (!found_full && transition.remaining_credit_mm3() <= 1e-6) {
                target_z = transition.print_z;
                target_old = transition.old_filament_id;
                target_new = transition.new_filament_id;
                found_full = true;
            }
    REQUIRE(found_full);
    // Full coverage expands the original Q template before cropping, so its
    // flush_length is not zero. Target one proved full event by its actual Z
    // and tool pair; earlier startup/partial templates must remain valid.
    std::ostringstream conditional;
    conditional << std::setprecision(17) << "{if layer_z > " << target_z - 1e-4
                << " && layer_z < " << target_z + 1e-4
                << " && previous_extruder == " << target_old << " && next_extruder == " << target_new << '}';
    conditional << (foreign ? "T[previous_extruder]\n" : "T[next_extruder]\n") << "{endif}\n";
    config.set_deserialize_strict("change_filament_gcode", conditional.str() + valid_template);
    fixture.print.apply(fixture.model, config);
    fixture.print.process();
    REQUIRE(allocation_eligibility(fixture.print));
    const auto budget = automatic_budget(fixture.print);
    REQUIRE(budget.full_events > 0);
    REQUIRE(budget.external > 0.); // Protected partial events precede the defect.
    bool still_full = false;
    for (const LayerTools& tools : fixture.print.tool_ordering())
        for (const TransitionPlan& transition : tools.wiping_extrusions().flush_receiver_plan().transitions)
            if (std::abs(transition.print_z - target_z) < EPSILON &&
                transition.old_filament_id == target_old && transition.new_filament_id == target_new)
                still_full = transition.remaining_credit_mm3() <= 1e-6;
    REQUIRE(still_full);
    AutomaticGCode output;
    const std::string sentinel = "previous complete automatic export\n";
    {
        std::ofstream prior(output.path.string(), std::ios::binary);
        REQUIRE(prior.good());
        prior << sentinel;
    }
    CHECK_THROWS_AS(fixture.print.export_gcode(output.path.string(), &output.result), SlicingError);
    std::ifstream input(output.path.string(), std::ios::binary);
    REQUIRE(input.good());
    const std::string actual((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    CHECK(actual == sentinel);
    CHECK_FALSE(boost::filesystem::exists(output.path.string() + ".tmp"));
}

TEST_CASE("Disabled no-tower receiving preserves configured density and manual skin",
          "[FlushReceiver][MergeLegacySimulation]")
{
    const auto trial_volume = [](const Print& print, float density) {
        double volume = 0.;
        for (const auto* object : print.objects())
            for (const auto* layer : object->layers())
                for (const auto& entry : simulate_layer_filament_wipe_locked_zag(*layer, density))
                    volume += entry.second.extrusion_volume_mm3;
        return volume;
    };
    auto config = automatic_config();
    config.set_deserialize_strict("prime_tower_toolchange_at_start", "0");
    config.set_deserialize_strict("sparse_infill_density", "15%");
    config.set_deserialize_strict("minimum_skeleton_infill_density", "5%");
    config.set_deserialize_strict("filament_colour", "#000000;#000000");
    config.set_deserialize_strict("skin_infill_depth", "0");
    AutomaticPrintFixture no_skin(config, false, false);
    const double five = trial_volume(no_skin.print, 5.f);
    const double fifteen = trial_volume(no_skin.print, 15.f);
    REQUIRE(five > 0.);
    CHECK(fifteen == Approx(five).margin(1e-5));
    config.set_deserialize_strict("skin_infill_depth", "3");
    AutomaticPrintFixture dark_skin(config, false, false);
    CHECK(trial_volume(dark_skin.print, 5.f) < five);
    CHECK(no_skin.print.flush_receiver_density_targets().empty());
    CHECK(dark_skin.print.flush_receiver_density_targets().empty());
}

TEST_CASE("Native receiver choices limit both final paths and density planning",
          "[FlushReceiver][AutomaticNoTower][SourceCombinations]")
{
    const bool skeleton = GENERATE(false, true);
    const bool stale_infill = GENERATE(false, true);
    const bool support = GENERATE(false, true);
    auto config = automatic_config(true);
    config.set_deserialize_strict("flush_into_infill", stale_infill ? "1" : "0");
    config.set_deserialize_strict("flush_into_skeleton", skeleton ? "1" : "0");
    config.set_deserialize_strict("flush_into_support", support ? "1" : "0");
    AutomaticPrintFixture fixture(config, true);
    const AutomaticBudget budget = automatic_budget(fixture.print);
    if (!support) CHECK(budget.support == 0.);
    if (!skeleton) {
        CHECK(budget.model == 0.);
        CHECK_FALSE(FillTower::model_density_mode_enabled(fixture.print));
    }
    if (skeleton) CHECK(budget.model > 0.);
    // This small native support alone cannot cover Q: full external fallback is required.
    if (support && skeleton) CHECK(budget.support > 0.);
}

TEST_CASE("Native single-filament skin stays independent of automatic receiver capability",
          "[FlushReceiver][Merge261130][SingleFilamentSkin]")
{
    const bool capability = GENERATE(false, true);
    const bool timelapse = GENERATE(false, true);
    const bool manual_skeleton = GENERATE(false, true);
    CAPTURE(capability, timelapse, manual_skeleton);
    auto config = automatic_config();
    config.set_num_filaments(1);
    config.set_deserialize_strict("filament_map", "1");
    config.set_deserialize_strict("filament_map_2", "0");
    config.set_deserialize_strict("flush_volumes_matrix", "0");
    config.set_deserialize_strict("transmittance_matrix", "0");
    config.set_deserialize_strict("prime_tower_toolchange_at_start", capability ? "1" : "0");
    config.set_key_value("timelapse_type", new ConfigOptionEnum<TimelapseType>(timelapse ? tlTraditional : tlClose));
    config.set_deserialize_strict("flush_into_skeleton", manual_skeleton ? "1" : "0");
    Model model;
    ModelObject* object = model.add_object();
    object->add_volume(make_cube(10., 10., 2.))->config.set_key_value("extruder", new ConfigOptionInt(1));
    object->add_instance()->set_offset(Vec3d(30., 30., 0.));
    object->ensure_on_bed();
    Print print;
    print.apply(model, config);
    REQUIRE(print.used_physical_extruders().size() == 1);
    CHECK(uses_native_single_filament_skin(print) == !manual_skeleton);
    CHECK_FALSE(automatic_no_wipe_tower_mode_enabled(print));
}

TEST_CASE("Cached material count preserves independent automatic receiver gates",
          "[FlushReceiver][Merge261130][EligibilityCache]")
{
    const bool capability = GENERATE(false, true);
    const bool skeleton = GENERATE(false, true);
    const bool support = GENERATE(false, true);
    auto config = automatic_config(support);
    config.set_deserialize_strict("prime_tower_toolchange_at_start", capability ? "1" : "0");
    config.set_deserialize_strict("flush_into_skeleton", skeleton ? "1" : "0");
    AutomaticPrintFixture fixture(config, support, capability);
    CHECK(fixture.print.no_tower_purge_extruder_count() == 2);
    CHECK(no_wipe_tower_no_purge_mode_enabled(fixture.print) == capability);
}

TEST_CASE("Idle purge shares the complete native receiver demand through repeated exports",
          "[FlushReceiver][Merge261130][IdlePurge]")
{
    const bool skeleton = GENERATE(false, true);
    const bool support = GENERATE(false, true);
    auto config = automatic_config(support);
    config.set_deserialize_strict("flush_into_skeleton", skeleton ? "1" : "0");
    config.set_deserialize_strict("filament_pre_flush_tower_time", "0.01,0.01");
    config.set_deserialize_strict("filament_pre_flush_tower_volume", "120,120");
    AutomaticPrintFixture fixture(config, support);
    const auto* first = fixture.print.objects().front();
    const auto initial_infill = first->step_state_with_timestamp(posInfill).timestamp;
    for (int pass = 0; pass < 2; ++pass) {
        CAPTURE(skeleton, support, pass);
        AutomaticGCode output;
        REQUIRE_NOTHROW(output.run(fixture.print));
        size_t thermal_events = 0;
        for (const auto& layer : fixture.print.tool_ordering())
            for (const auto& transition : layer.wiping_extrusions().flush_receiver_plan().transitions) {
                const double thermal = fixture.print.no_tower_thermal_purge_volume(transition.print_z,
                    transition.old_filament_id, transition.new_filament_id);
                if (thermal > 80.) ++thermal_events;
                CHECK(transition.required_mm3 == Approx(std::max(80., thermal)).margin(1e-4));
                if (!skeleton) CHECK(transition.skeleton_credit_mm3() == 0.);
                if (!support) CHECK(transition.support_credit_mm3() == 0.);
                CHECK(transition.required_mm3 == Approx(transition.external_mm3 + transition.internal_credit_mm3).margin(1e-4));
            }
        REQUIRE(thermal_events > 0);
        if (pass == 0 && (skeleton || (support && first->support_layer_count() > 0))) {
            // An enabled dynamic source cannot take the external-only shortcut.
            CHECK(first->step_state_with_timestamp(posInfill).timestamp != initial_infill);
        }
        const auto events = output.events();
        REQUIRE_FALSE(events.empty());
        for (const auto& event : events)
            CHECK(event.external + event.internal + 0.01 >= event.required);
    }
}

TEST_CASE("Static motion settings match the keyed object and region overlays",
          "[FlushReceiver][IdlePurge][IdleMotion]")
{
    auto config = automatic_config(true);
    config.set_deserialize_strict("seam_gap", "15%");
    config.set_deserialize_strict("print_flow_ratio", "0.93");
    AutomaticPrintFixture fixture(config, true);
    FullPrintConfig keyed, direct;
    keyed.apply(fixture.print.config());
    direct = keyed;
    for (const auto* object : fixture.print.objects()) {
        keyed.apply(object->config(), true);
        static_cast<PrintObjectConfig&>(direct) = object->config();
        CHECK(keyed.diff(direct).empty());
        for (const auto& region : object->all_regions()) {
            keyed.apply(region.get().config());
            static_cast<PrintRegionConfig&>(direct) = region.get().config();
            CHECK(keyed.diff(direct).empty());
        }
    }
}

TEST_CASE("Idle replans preserve untouched heights and match a complete rebuild",
          "[FlushReceiver][AutomaticNoTower][IdlePurge][IdleReplan]")
{
    const bool support = GENERATE(false, true);
    const bool unused_mix = GENERATE(false, true);
    auto config = automatic_config(support);
    if (unused_mix)
        config.set_deserialize_strict("mixed_filament_definitions", "1,2,1,1,50,0,g,w,m2");
    config.set_deserialize_strict("pathological_segment_protection_enable", "0");
    config.set_deserialize_strict("seam_position", support ? "aligned" : "nearest");
    // Only one direction needs extra cleaning. Alternate layers must still
    // supply the previous tool for the next selected height.
    config.set_deserialize_strict("filament_pre_flush_tower_time", "0.01,0");
    config.set_deserialize_strict("filament_pre_flush_tower_volume", "120,0");
    AutomaticPrintFixture incremental(config, support);
    if (unused_mix)
        REQUIRE(incremental.print.tool_ordering().begin()->has_mixed_filaments);
    bool retained = false;
    incremental.print.set_status_callback([&](const PrintBase::SlicingStatus& status) {
        if (status.percent == 75 && status.text == "Planning flushing into infill and support") {
            for (const auto& tools : incremental.print.tool_ordering())
                for (const auto& event : tools.wiping_extrusions().flush_receiver_plan().transitions)
                    if (event.new_filament_id == 1) retained = true;
        }
    });
    AutomaticGCode output;
    output.run(incremental.print);
    incremental.print.set_status_silent();
    CHECK(retained);
    std::size_t changed = 0, unchanged = 0;
    for (const auto& tools : incremental.print.tool_ordering())
        for (const auto& event : tools.wiping_extrusions().flush_receiver_plan().transitions)
            (event.required_mm3 > 80. ? changed : unchanged)++;
    REQUIRE(changed > 0);
    REQUIRE(unchanged > 0);

    // Protected export always uses full planning, even on an idle correction.
    config.set_deserialize_strict("pathological_segment_protection_enable", "1");
    AutomaticPrintFixture full(config, support);
    AutomaticGCode reference;
    reference.run(full.print);
    CHECK(static_cast<bool>(fill_geometry(incremental.print) == fill_geometry(full.print)));
    CHECK(static_cast<bool>(automatic_density_choices(incremental.print) == automatic_density_choices(full.print)));
    auto events = [](const std::string& gcode) {
        std::istringstream lines(gcode);
        std::vector<std::string> result;
        for (std::string line; std::getline(lines, line); )
            if (line.find("; FLUSH_RECEIVER_EVENT ") == 0) result.push_back(line);
        return result;
    };
    const auto actual = events(output.text);
    REQUIRE(actual.size() == changed + unchanged);
    CHECK(actual == events(reference.text));

    // A corrected candidate may reuse seam candidates and reserve storage for
    // moves, but must still choose the seam from its current position and
    // time the final ordered moves, including all support and purge travel.
    auto motion = [](const AutomaticGCode& output) {
        std::istringstream input(output.text);
        std::string commands;
        for (std::string line; std::getline(input, line); )
            if (line.size() >= 3 && line[0] == 'G' && line[1] >= '0' && line[1] <= '3' && line[2] == ' ')
                commands.append(line).push_back('\n');
        return commands;
    };
    CHECK(static_cast<bool>(motion(output) == motion(reference)));
    CHECK(output.result.moves.size() == reference.result.moves.size());
    // Independent fixtures allocate different model IDs. Compare the actual
    // owning instances in construction order, preserving the unowned sentinel.
    auto owners = [](const AutomaticPrintFixture& fixture, const AutomaticGCode& output) {
        std::map<int, int> index{{-1, -1}};
        int next = 0;
        for (const auto* object : fixture.model.objects)
            for (const auto* instance : object->instances)
                index.emplace(static_cast<int>(instance->get_labeled_id()), next++);
        auto ids = output.result.object_id_by_move_id;
        for (int& id : ids)
            id = index.at(id);
        return ids;
    };
    CHECK(static_cast<bool>(owners(incremental, output) == owners(full, reference)));
    const auto normal = static_cast<std::size_t>(PrintEstimatedStatistics::ETimeMode::Normal);
    CHECK(output.result.print_statistics.modes[normal].model_time_s() ==
          reference.result.print_statistics.modes[normal].model_time_s());
}

TEST_CASE("Timing candidates leave infill directions intact before the next replan",
          "[FlushReceiver][AutomaticNoTower][IdlePurge][IdleReplan]")
{
    auto config = automatic_config(true);
    config.set_deserialize_strict("pathological_segment_protection_enable", "0");
    config.set_deserialize_strict("filament_pre_flush_tower_time", "0.01,0");
    config.set_deserialize_strict("filament_pre_flush_tower_volume", "120,0");
    AutomaticPrintFixture fixture(config, true);
    // Four closely spaced parallel gaps force alternating reversals in
    // nearest-endpoint order. These are ordinary paths, outside the ledger.
    ExtrusionEntityCollection gaps;
    for (int i = 0; i < 4; ++i) {
        ExtrusionPath gap(erGapFill, .08, .4f, .2f);
        gap.polyline.points = {Point::new_scale(-6., i * .45), Point::new_scale(6., i * .45)};
        gaps.append(std::move(gap));
    }
    fixture.print.get_object(1)->get_layer(0)->regions().front()->fills.append(std::move(gaps));
    const auto original = fill_geometry(fixture.print);
    AutomaticGCode candidate;
    GCode generator;
    REQUIRE_FALSE(generator.do_export(&fixture.print, candidate.path.string().c_str(), &candidate.result, {}, {}, nullptr,
        [](const std::vector<float>&) { return false; }));
    REQUIRE_FALSE(generator.no_tower_idle_purge_events().empty());
    const auto after = fill_geometry(fixture.print);
    INFO(first_geometry_difference(original, after));
    CHECK(static_cast<bool>(original == after));
}

TEST_CASE("Canceling an idle layer rebuild leaves the plate unplanned and a clean retry succeeds",
          "[FlushReceiver][AutomaticNoTower][IdlePurge][IdleReplan]")
{
    auto config = automatic_config(true);
    config.set_deserialize_strict("pathological_segment_protection_enable", "0");
    config.set_deserialize_strict("filament_pre_flush_tower_time", "0.01,0");
    config.set_deserialize_strict("filament_pre_flush_tower_volume", "120,0");
    AutomaticPrintFixture fixture(config, true);
    auto& print = fixture.print;
    print.set_status_callback([&](const PrintBase::SlicingStatus& status) {
        if (status.percent == 75 && status.text == "Planning flushing into infill and support")
            print.cancel();
    });
    AutomaticGCode canceled;
    REQUIRE_THROWS_AS(canceled.run(print), CanceledException);
    print.set_status_silent();
    CHECK_FALSE(print.is_step_done(psWipeTower));
    CHECK_FALSE(print.is_step_done(psGCodeExport));
    CHECK_FALSE(boost::filesystem::exists(canceled.path));

    print.restart();
    print.process();
    AutomaticGCode retry;
    retry.run(print);
    AutomaticPrintFixture fresh(config, true);
    AutomaticGCode reference;
    reference.run(fresh.print);
    CHECK(static_cast<bool>(fill_geometry(print) == fill_geometry(fresh.print)));
    CHECK(static_cast<bool>(automatic_density_choices(print) == automatic_density_choices(fresh.print)));
    CHECK(retry.events().size() == reference.events().size());
}

TEST_CASE("Filtered density passes keep their full-order tool and cache slots across disjoint ranges",
          "[FlushReceiver][AutomaticNoTower][IdlePurge][IdleReplan]")
{
    AutomaticPrintFixture fixture(automatic_config(true), true);
    const auto& print = fixture.print;
    const auto& order = print.tool_ordering();
    const auto all = density_planning_layers(print, order);
    REQUIRE(all.size() > 8);
    FillTower::IdlePurgeDensityCache cache;
    const auto cold = FillTower::plan_model_density(print, order, &cache);
    for (const auto& heights : {std::set<double>{all[1].print_z(), all[6].print_z()},
                                std::set<double>{all[6].print_z()}}) {
        const auto subset = density_planning_layers(print, order, &heights);
        REQUIRE(subset.size() == heights.size());
        for (const auto& layer : subset) {
            REQUIRE(layer.tool_layer_index() < std::size_t(order.end() - order.begin()));
            CHECK(order.begin()[layer.tool_layer_index()].print_z == layer.print_z());
        }
        const auto partial = FillTower::plan_model_density(print, order, &cache, &heights);
        std::size_t index = 0;
        for (const auto& target : cold.event_targets) {
            if (std::none_of(heights.begin(), heights.end(), [&](double z) {
                return make_density_event_key(z, 0, 0, 0).print_z == target.key.print_z;
            })) continue;
            REQUIRE(index < partial.event_targets.size());
            const auto& actual = partial.event_targets[index++];
            CHECK(actual.key == target.key);
            CHECK(actual.predicted_credit_mm3 == target.predicted_credit_mm3);
            CHECK(actual.requested_density == target.requested_density);
        }
        CHECK(index == partial.event_targets.size());
        CHECK(index > 0);
    }
}

TEST_CASE("Explicit merged-band support replaces the motion footprint without advancing the fine layer",
          "[FlushReceiver][IdlePurge][IdleMotion][MultiDiameter]")
{
    struct TestLayer : Layer {
        explicit TestLayer(size_t i) : Layer(i, nullptr, .2, .2 * (i + 1), .2 * i + .1) {}
    };
    TestLayer a(1), b(2), c(3);
    a.lslices.emplace_back(Polygon::new_scale({{0., 0.}, {8., 0.}, {8., 8.}, {0., 8.}}));
    b.lslices.emplace_back(Polygon::new_scale({{9., 0.}, {17., 0.}, {17., 8.}, {9., 8.}}));
    ExtrusionPath path(erPerimeter, .09, .45f, .2f);
    path.polyline.points = {Point::new_scale(1., 4.), Point::new_scale(7., 4.)};
    const ConfigOptionPercents overlaps({80., 0.});
    ConfigOptionFloatsOrPercents speeds;
    speeds.values.emplace_back(100., true);
    speeds.values.emplace_back(25., true);
    ExtrusionQualityEstimator estimator;
    estimator.set_current_object(nullptr);
    const auto sample = [&] {
        const auto points = estimator.estimate_extrusion_quality(path, overlaps, speeds, 80.f, 80.f, true);
        REQUIRE_FALSE(points.empty());
        return points.front().speed;
    };

    estimator.prepare_for_new_layer(nullptr, &a);
    estimator.prepare_for_new_layer(nullptr, &b);
    REQUIRE(estimator.previous_layer() == &a);
    CHECK(sample() == 80.f);
    estimator.prepare_for_support_geometry(nullptr, b.lslices);
    CHECK(estimator.previous_layer() == nullptr);
    CHECK(sample() == 20.f);
    estimator.prepare_for_support_geometry(nullptr, a.lslices);
    CHECK(sample() == 80.f);
    estimator.prepare_for_new_layer(nullptr, &c);
    REQUIRE(estimator.previous_layer() == &b);
    CHECK(sample() == 20.f);
}

TEST_CASE("Idle overhang reuse checks the prepared layer, ordered geometry and exact speed inputs",
          "[FlushReceiver][IdlePurge][IdleMotion]")
{
    struct TestLayer : Layer {
        explicit TestLayer(size_t i) : Layer(i, nullptr, .2, .2 * (i + 1), .2 * i + .1) {}
    };
    TestLayer a(1), b(2);
    ExtrusionQualityEstimator estimator;
    estimator.set_current_object(nullptr);
    estimator.prepare_for_new_layer(nullptr, &a);
    CHECK(estimator.previous_layer() == nullptr);
    estimator.prepare_for_new_layer(nullptr, &b);
    REQUIRE(estimator.previous_layer() == &a);

    IdlePurgeMotion cache;
    ExtrusionPath path(erPerimeter, .09, .45f, .2f);
    path.polyline.points = {{0, 0}, {150, 100}, {220, 300}};
    IdlePurgeMotion::Speeds speeds{100., 90., 60., 30., 15., 15.};
    size_t calls = 0;
    double speed = 75.;
    const auto sample = [&](const Layer& layer, double reference, bool curl = false) {
        return cache.estimate(layer, path, speeds, reference, speed, curl, [&] {
            ++calls;
            return std::vector<ProcessedPoint>{{path.first_point(), 35.f, .3f}};
        });
    };
    auto result = sample(a, 80.);
    REQUIRE(result.size() == 1);
    result.front().speed = 10.f; // Live bridge-anchor edits do not affect later hits.
    CHECK(sample(a, 80.).front().speed == 35.f);
    CHECK(calls == 1);
    sample(b, 80.);
    sample(a, 81.);
    sample(a, 80., true);
    path.height = .3f;
    sample(a, 80., true);
    path.polyline.points[1].x() += 1;
    sample(a, 80., true);
    path.width += .02f;
    sample(a, 80.);
    speeds.back() = 0.;
    sample(a, 80.);
    speed += .01;
    sample(a, 80.);
    CHECK(calls == 9);
    sample(a, 80.);
    CHECK(calls == 9);
    cache = IdlePurgeMotion(1);
    sample(a, 80.);
    sample(a, 80.);
    CHECK(calls == 11);
    CHECK(cache.bytes() == 0);

    cache = IdlePurgeMotion{};
    speed = 36.;
    sample(a, 80.);
    CHECK(sample(a, 80.).empty());
    speed += .001;
    REQUIRE(sample(a, 80.).size() == 1);
    CHECK(sample(a, 80.).size() == 1);
    CHECK(calls == 13);
}

TEST_CASE("Idle replay expands the changed interval without crossing either end of the plate",
          "[FlushReceiver][IdlePurge][IdleReplay]")
{
    const auto range = IdlePurgeReplay::expand(750, 310, 311);
    CHECK(range.first == 308);
    CHECK(range.end == 313);
    CHECK_FALSE(range.contains(307));
    CHECK(range.contains(312));
    CHECK_FALSE(range.contains(313));
    CHECK(IdlePurgeReplay::expand(19, 0, 1).first == 0);
    CHECK(IdlePurgeReplay::expand(19, 17, 19).end == 19);
    CHECK(IdlePurgeReplay::expand(19, 19, 19).first == 19);
}

TEST_CASE("Idle purge checks mixed paths before and after physical tool resolution",
          "[FlushReceiver][AutomaticNoTower][IdlePurge][IdleReplay]")
{
    LayerTools layer(0.2);
    layer.num_physical = 2;
    layer.has_mixed_filaments = true;
    layer.extruders = {0, 1};
    layer.active_runtime_filament_ids_1based = {1, 2};
    layer.logical_filament_order_0based = {0, 1};
    REQUIRE_FALSE(IdlePurgeReplay::uses_mixed_paths(layer));

    SECTION("resolved model") { layer.raw_mixed_filament_ids_0based.push_back(2); }
    SECTION("resolved support or interface") { layer.active_runtime_filament_ids_1based.push_back(3); }
    SECTION("virtual order") { layer.logical_filament_order_0based.push_back(2); }
    SECTION("unresolved tool") { layer.extruders.push_back(2); }
    SECTION("mixed sublayers") { layer.mixed_sub_layer_groups.emplace_back(); }
    SECTION("mapped slot") { layer.mixed_filament_resolution.emplace(2, 0); }
    SECTION("ordering anchor") { layer.mixed_slot_order_anchor_0based.emplace(2, 0); }
    SECTION("unavailable physical count") { layer.num_physical = 0; }
    CHECK(IdlePurgeReplay::uses_mixed_paths(layer));
}

TEST_CASE("Raw idle layer replay preserves every timed tool change and refuses time-dependent scripts",
          "[FlushReceiver][AutomaticNoTower][IdlePurge][IdleReplay]")
{
    enum class Mode { Normal, Tree, Periodic, Timestamp, IslandDetection, UnusedMix, MixedModel };
    const Mode mode = GENERATE(Mode::Normal, Mode::Tree, Mode::Periodic, Mode::Timestamp, Mode::IslandDetection,
                               Mode::UnusedMix, Mode::MixedModel);
    auto config = automatic_config(true);
    config.set_deserialize_strict("pathological_segment_protection_enable", "0");
    config.set_deserialize_strict("filament_pre_flush_tower_time", "0.01,0.01");
    config.set_deserialize_strict("filament_pre_flush_tower_volume", "120,120");
    if (mode == Mode::UnusedMix || mode == Mode::MixedModel) {
        config.set_deserialize_strict("mixed_filament_definitions", "1,2,1,1,50,0,g,w,m2");
    } else if (mode == Mode::Tree) {
        config.set_deserialize_strict("support_type", "tree(auto)");
        config.set_deserialize_strict("support_style", "tree_strong");
    } else if (mode == Mode::IslandDetection) {
        config.set_deserialize_strict("enable_island_detection", "1");
    } else if (mode == Mode::Timestamp) {
        config.set_deserialize_strict("before_layer_change_gcode", "; [timestamp]\n");
    } else if (mode == Mode::Periodic) {
        config.set_deserialize_strict("time_flush_interval", "1200");
        config.set_deserialize_strict("time_flush_gcode", "; periodic purge\n");
    }
    AutomaticPrintFixture fixture(config, true);
    if (mode == Mode::MixedModel) {
        fixture.model.objects[1]->volumes[0]->config.set_key_value("extruder", new ConfigOptionInt(3));
        fixture.print.apply(fixture.model, config);
        fixture.print.process();
        const auto& order = fixture.print.tool_ordering();
        REQUIRE(std::any_of(order.begin(), order.end(), IdlePurgeReplay::uses_mixed_paths));
    }
    IdlePurgeReplay replay;
    auto candidate = [&]() {
        GCode generator;
        replay.attach(generator);
        AutomaticGCode output;
        REQUIRE_FALSE(generator.do_export(&fixture.print, output.path.string().c_str(), &output.result, {}, {}, nullptr,
            [](const std::vector<float>&) { return false; }));
        CHECK_FALSE(boost::filesystem::exists(output.path));
        return generator.no_tower_idle_purge_events();
    };
    const auto first = candidate();
    REQUIRE_FALSE(first.empty());
    CHECK(replay.reused_layers() == 0);
    size_t progress_updates = 0;
    fixture.print.set_status_callback([&](const PrintBase::SlicingStatus& status) {
        if (status.percent == 80) ++progress_updates;
    });
    const auto second = candidate();
    fixture.print.set_status_silent();
    CHECK(progress_updates == 0);
    CHECK(second == first);
    if (mode == Mode::Periodic || mode == Mode::Timestamp || mode == Mode::IslandDetection || mode == Mode::MixedModel)
        CHECK(replay.reused_layers() == 0);
    else
        CHECK(replay.reused_layers() > 0);
}

TEST_CASE("A tower replan preserves unaffected layers, propagated depth and exact filament totals",
          "[WipeTowerTiming][IdlePurge][TowerReplan]")
{
    auto settings = automatic_config();
    settings.set_deserialize_strict("filament_adhesiveness_category", "100,100");
    settings.set_deserialize_strict("filament_max_volumetric_speed", "12,12");
    settings.set_deserialize_strict("filament_pre_flush_tower_time", "5,5");
    settings.set_deserialize_strict("filament_pre_flush_tower_volume", "120,120");
    PrintConfig config;
    config.apply(settings, true);
    config.printer_model.value = "Creality K2 Plus";
    config.enable_prime_tower.value = true;
    config.prime_tower_width.value = 40.;
    config.prime_tower_rib_wall.value = true;
    config.prime_tower_enable_framework.value = false;
    const bool rounded = GENERATE(false, true);
    CAPTURE(rounded);
    config.prime_tower_enhance_type.value = rounded ? PrimeTowerEnhanceType::pteCornerRib : PrimeTowerEnhanceType::pteCone;
    config.prime_tower_fillet_wall.value = rounded;
    PrintRegionConfig region;
    WipeTowerCreality source(config, region, 0, Vec3d::Zero(), {{0.f, 45.f}, {45.f, 0.f}}, 0);
    source.set_extruder(0, config);
    source.set_extruder(1, config);
    source.set_filament_categories(config.filament_adhesiveness_category.values);
    std::vector<float> plan(20, 55.f);
    plan.back() = 100.f; // A stable envelope for local edits below this layer.
    for (unsigned i = 0; i < plan.size(); ++i)
        source.plan_toolchange(0.2f * (i + 1), 0.2f, i % 2, 1 - i % 2, 45.f, 45.f);

    WipeTowerCreality::IdlePurgeCache cache;
    std::vector<std::vector<WipeTower::ToolChangeResult>> result;
    auto compare = [&] {
        WipeTowerCreality local(source), full(source);
        local.regenerate_idle_purges(plan, result, cache);
        std::vector<std::vector<WipeTower::ToolChangeResult>> expected;
        full.plan_idle_purges(plan, nullptr);
        full.generate(expected);
        REQUIRE(result.size() == plan.size());
        REQUIRE(result.size() == expected.size());
        for (size_t i = 0; i < result.size(); ++i) {
            CAPTURE(i);
            REQUIRE(result[i].size() == expected[i].size());
            for (size_t j = 0; j < result[i].size(); ++j) {
                const auto& a = result[i][j];
                const auto& b = expected[i][j];
                CHECK(a.gcode == b.gcode);
                CHECK(a.extrusions.size() == b.extrusions.size());
                CHECK(a.wipe_paths == b.wipe_paths);
                CHECK(a.idle_purge_volume == b.idle_purge_volume);
                CHECK(a.purge_row_completion_volume == b.purge_row_completion_volume);
            }
        }
        CHECK(local.get_used_filament() == full.get_used_filament());
        CHECK(local.get_number_of_toolchanges() == full.get_number_of_toolchanges());
        CHECK(local.get_z_and_depth_pairs() == full.get_z_and_depth_pairs());
        REQUIRE(local.m_wipe_tower_blocks.size() == full.m_wipe_tower_blocks.size());
        for (size_t i = 0; i < local.m_wipe_tower_blocks.size(); ++i)
            CHECK(local.m_wipe_tower_blocks[i].finish_depth == full.m_wipe_tower_blocks[i].finish_depth);
        REQUIRE(local.get_outer_wall().size() == full.get_outer_wall().size());
        for (const auto& wall : full.get_outer_wall()) {
            const auto& actual = local.get_outer_wall().at(wall.first);
            REQUIRE(actual.size() == wall.second.size());
            for (size_t i = 0; i < actual.size(); ++i)
                CHECK(static_cast<bool>(actual[i].points == wall.second[i].points));
        }
        CHECK(local.get_depth() == full.get_depth());
        CHECK(local.get_brim_width() == full.get_brim_width());
        CHECK(local.tool_change(unsigned(-1)).gcode == full.tool_change(unsigned(-1)).gcode);
    };
    compare();
    CHECK(cache.reused_layers() == 0);
    plan[7] += 10.f;
    compare();
    CHECK(cache.reused_layers() > 10);
    CHECK(cache.reused_layers() < plan.size());
    plan.back() = 150.f;
    compare();
    plan.back() = 100.f;
    plan[14] = 0.f;
    compare();
    // The preceding two proposals used different tower widths. Returning to
    // the earlier footprint should still recover its unchanged layers.
    CHECK(cache.reused_layers() > 10);
}

TEST_CASE("Tower timing replays model extrusion while measuring fresh tower and periodic events",
          "[WipeTowerTiming][IdlePurge][IdleReplay][TowerReplay]")
{
    auto config = automatic_config();
    for (const auto& setting : std::initializer_list<std::pair<const char*, const char*>>{
             {"enable_prime_tower", "1"}, {"printer_model", "Creality K2 Plus"},
             {"prime_volume", "20"}, {"prime_tower_width", "40"}, {"wipe_tower_x", "70"}, {"wipe_tower_y", "115"},
             {"purge_in_prime_tower", "0"}, {"flush_into_skeleton", "0"}, {"pathological_segment_protection_enable", "0"},
             {"filament_pre_flush_tower_time", "5,5"}, {"filament_pre_flush_tower_volume", "120,120"},
             {"filament_adhesiveness_category", "100,100"}, {"filament_max_volumetric_speed", "12,12"},
             {"filament_density", "1.24,1.24"}, {"time_flush_interval", "120"}, {"time_flush_gcode", "G4 P5000\n"},
             {"change_filament_gcode", "T[next_extruder]\nG90\nM83\nG92 E0\n"}})
        config.set_deserialize_strict(setting.first, setting.second);
    enum class Mode { Normal, Retract, IslandDetection, UnusedMix };
    const Mode mode = GENERATE(Mode::Normal, Mode::Retract, Mode::IslandDetection, Mode::UnusedMix);
    CAPTURE(mode);
    if (mode == Mode::UnusedMix) {
        config.set_deserialize_strict("mixed_filament_definitions", "1,2,1,1,50,0,g,w,m2");
    } else if (mode == Mode::IslandDetection) {
        config.set_deserialize_strict("enable_island_detection", "1");
    } else if (mode == Mode::Retract) {
        config.set_deserialize_strict("wipe", "1");
        config.set_deserialize_strict("retraction_length", "0.8");
        config.set_deserialize_strict("z_hop", "0.4");
    }
    AutomaticPrintFixture fixture(config, false, false);
    REQUIRE(fixture.print.has_wipe_tower());
    const auto changes = WipeTowerTiming::layout(fixture.print).size();
    REQUIRE(changes > 8);

    SECTION("The published candidate agrees with a fresh generator on the verified tower") {
        AutomaticGCode output;
        output.run(fixture.print);
        REQUIRE(output.text.find("; TIME_FLUSH_START") != std::string::npos);
        REQUIRE(output.text.find(";IDLE_TOWER_CHANGE:") != std::string::npos);
        REQUIRE(output.text.find(";IDLE_TOWER_PURGE_VOLUME:") != std::string::npos);
        AutomaticGCode reference;
        GCode full;
        // Keep the same timing collector. It samples pending moves at the
        // change markers and affects where progress commands are emitted.
        WipeTowerTiming trace;
        REQUIRE(full.do_export(&fixture.print, reference.path.string().c_str(), &reference.result, {}, {}, nullptr,
            [](const std::vector<float>&) { return true; }, &trace));
        CHECK(full.idle_purge_events().size() == changes);
        fixture.print.wait_for_gcode_write();
        std::ifstream stream(reference.path.string(), std::ios::binary);
        REQUIRE(stream.good());
        reference.text.assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
        CHECK(static_cast<bool>(automatic_executable_commands(output.text) == automatic_executable_commands(reference.text)));
        CHECK(output.result.print_statistics.modes[0].time == reference.result.print_statistics.modes[0].time);
    }

    SECTION("A changed model path must be measured on the current pass") {
        auto measure = [&](IdlePurgeReplay* reuse) {
            GCode generator;
            if (reuse) reuse->attach(generator);
            AutomaticGCode output;
            WipeTowerTiming trace;
            REQUIRE_FALSE(generator.do_export(&fixture.print, output.path.string().c_str(), &output.result, {}, {}, nullptr,
                [](const std::vector<float>&) { return false; }, &trace));
            CHECK_FALSE(boost::filesystem::exists(output.path));
            REQUIRE(generator.idle_purge_events().size() == changes);
            return generator.idle_purge_events();
        };
        IdlePurgeReplay replay;
        const auto initial = measure(&replay);
        CHECK(replay.reused_layers() == 0);
        CHECK(measure(&replay) == initial);
        if (mode == Mode::IslandDetection) {
            CHECK(replay.reused_layers() == 0);
            CHECK(replay.cached_bytes() == 0);
            CHECK(measure(nullptr) == initial);
            return;
        }
        CHECK(replay.reused_layers() > 0);

        auto& walls = fixture.print.get_object(1)->get_layer(8)->get_region(0)->perimeters;
        REQUIRE_FALSE(walls.entities.empty());
        walls.append(*walls.entities.front());
        const auto revised = measure(&replay);
        CHECK(replay.reused_layers() > 0);
        CHECK_FALSE(revised == initial);
        CHECK(revised == measure(nullptr));

        const auto limit = replay.cached_bytes() / 2;
        IdlePurgeReplay bounded(limit);
        CHECK(revised == measure(&bounded));
        CHECK(revised == measure(&bounded));
        CHECK(bounded.cached_bytes() <= limit);
        CHECK(bounded.reused_layers() > 0);

        IdlePurgeReplay disabled(0);
        CHECK(revised == measure(&disabled));
        CHECK(disabled.cached_bytes() == 0);
        CHECK(disabled.reused_layers() == 0);
    }
}

TEST_CASE("A local purge correction regenerates the affected layers and retimes the unchanged suffix",
          "[FlushReceiver][AutomaticNoTower][IdlePurge][IdleReplay]")
{
    auto config = automatic_config(true);
    config.set_deserialize_strict("pathological_segment_protection_enable", "0");
    config.set_deserialize_strict("layer_height", "0.08");
    config.set_deserialize_strict("filament_pre_flush_tower_time", "5,5");
    config.set_deserialize_strict("filament_pre_flush_tower_volume", "120,120");
    AutomaticPrintFixture fixture(config, true);
    auto& tasks = const_cast<ToolOrdering&>(fixture.print.tool_ordering()).layer_tools();
    REQUIRE(tasks.size() >= 40);
    IdlePurgeReplay replay;
    auto candidate = [&](IdlePurgeReplay* reuse) {
        GCode generator;
        if (reuse) reuse->attach(generator);
        AutomaticGCode output;
        REQUIRE_FALSE(generator.do_export(&fixture.print, output.path.string().c_str(), &output.result, {}, {}, nullptr,
            [](const std::vector<float>&) { return false; }));
        CHECK_FALSE(boost::filesystem::exists(output.path));
        return generator.no_tower_idle_purge_events();
    };
    // The initial full pass also normalizes the direction of reversible paths.
    candidate(nullptr);
    const auto original = candidate(&replay);
    auto& plan = tasks[19].wiping_extrusions().flush_receiver_plan();
    REQUIRE_FALSE(plan.transitions.empty());
    auto& change = plan.transitions.front();
    change.required_mm3 += 20.;
    change.external_mm3 += 20.;
    // Include a longer model path on the same layer. Even when purge E alone
    // is excluded from the printer's time model, the extra motion must
    // affect the next measured idle interval.
    auto& walls = fixture.print.get_object(1)->get_layer(19)->get_region(0)->perimeters;
    REQUIRE_FALSE(walls.entities.empty());
    walls.append(*walls.entities.front());
    const auto corrected = candidate(&replay);
    // A change inside a batch must not invalidate the entire batch.
    CHECK(replay.reused_layers() > 30);
    CHECK(replay.reused_layers() < tasks.size() - 4);
    CHECK_FALSE(corrected == original);
    CHECK(corrected == candidate(nullptr));
    CHECK(corrected == candidate(&replay));
    CHECK(replay.reused_layers() == tasks.size() - 4);

    // Changes near both ends must not force regeneration of the middle.
    for (const size_t index : {size_t(4), tasks.size() - 6}) {
        auto& transitions = tasks[index].wiping_extrusions().flush_receiver_plan().transitions;
        REQUIRE_FALSE(transitions.empty());
        transitions.front().required_mm3 += 10.;
        transitions.front().external_mm3 += 10.;
    }
    const auto separated = candidate(&replay);
    CHECK(replay.reused_layers() > 24);
    CHECK(replay.reused_layers() < tasks.size() - 4);
    CHECK(separated == candidate(nullptr));

    // Exhaustion near the top must not erase completed earlier blocks.
    const size_t limit = replay.cached_bytes() * 3 / 4;
    IdlePurgeReplay bounded(limit);
    CHECK(separated == candidate(&bounded));
    CHECK(bounded.cached_bytes() <= limit);
    CHECK(separated == candidate(&bounded));
    CHECK(bounded.cached_bytes() <= limit);
    CHECK(bounded.reused_layers() > 0);
    CHECK(bounded.reused_layers() < tasks.size() - 4);
    IdlePurgeReplay disabled(0);
    CHECK(separated == candidate(&disabled));
    CHECK(disabled.cached_bytes() == 0);
    CHECK(disabled.reused_layers() == 0);
}

TEST_CASE("Reusing density trials recomputes the entire layer ledger for changed demand",
          "[FlushReceiver][AutomaticNoTower][IdlePurge][IdleDensityTrials]")
{
    AutomaticPrintFixture fixture(automatic_config(true), true);
    auto& print = fixture.print;
    FillTower::IdlePurgeDensityCache cache;
    const auto first = FillTower::plan_model_density(print, print.tool_ordering(), &cache);
    REQUIRE_FALSE(first.event_targets.empty());

    // Vary only demand, leaving prepared model geometry and support unchanged.
    // This exercises the same solver inputs as a change to the idle budget.
    const_cast<PrintConfig&>(print.config()).flush_multiplier.value = 1.5;
    const auto warm = FillTower::plan_model_density(print, print.tool_ordering(), &cache);
    const auto cold = FillTower::plan_model_density(print, print.tool_ordering());
    // A nozzle remap discards all per-layer trial slots. Rebuild only disjoint layers
    // first, then revisit the entire order to exercise populated and empty slots together.
    const auto layers = density_planning_layers(print, print.tool_ordering());
    REQUIRE(layers.size() > 6);
    const std::set<double> subset{layers[1].print_z(), layers[6].print_z()};
    cache.clear();
    const auto partial = FillTower::plan_model_density(print, print.tool_ordering(), &cache, &subset);
    REQUIRE_FALSE(partial.event_targets.empty());
    const auto rebuilt = FillTower::plan_model_density(print, print.tool_ordering(), &cache);
    REQUIRE(rebuilt.event_targets.size() == cold.event_targets.size());
    CHECK(rebuilt.requested_densities_by_layer == cold.requested_densities_by_layer);
    CHECK(rebuilt.sparse_infill_densities == cold.sparse_infill_densities);
    CHECK(rebuilt.added_geometry_mm3 == cold.added_geometry_mm3);
    REQUIRE(warm.event_targets.size() == first.event_targets.size());
    REQUIRE(warm.event_targets.size() == cold.event_targets.size());
    CHECK(warm.requested_densities_by_layer == cold.requested_densities_by_layer);
    CHECK(warm.sparse_infill_densities == cold.sparse_infill_densities);
    CHECK(warm.added_geometry_mm3 == cold.added_geometry_mm3);
    for (size_t i = 0; i < warm.event_targets.size(); ++i) {
        CAPTURE(i);
        const auto& actual = warm.event_targets[i];
        const auto& expected = cold.event_targets[i];
        CHECK(rebuilt.event_targets[i].key == expected.key);
        CHECK(rebuilt.event_targets[i].predicted_credit_mm3 == expected.predicted_credit_mm3);
        CHECK(first.event_targets[i].expected_required_mm3 == Approx(80.));
        CHECK(actual.expected_required_mm3 == Approx(120.));
        CHECK(actual.key == expected.key);
        CHECK(actual.requested_density == expected.requested_density);
        CHECK(actual.selected_target == expected.selected_target);
        CHECK(actual.predicted_model_credit_mm3 == expected.predicted_model_credit_mm3);
        CHECK(actual.predicted_support_credit_mm3 == expected.predicted_support_credit_mm3);
    }
}

TEST_CASE("Idle timing keeps the pass visible until final export and preserves all receiver events",
          "[FlushReceiver][AutomaticNoTower][IdlePurge][IdleLayerProgress]")
{
    // Protection uses a separate final generation after the timing passes.
    const bool separate_export = GENERATE(false, true);
    auto config = automatic_config(true);
    config.set_deserialize_strict("pathological_segment_protection_enable", separate_export ? "1" : "0");
    config.set_deserialize_strict("filament_pre_flush_tower_time", "0.01,0.01");
    config.set_deserialize_strict("filament_pre_flush_tower_volume", "120,120");
    AutomaticPrintFixture fixture(config, true);
    std::vector<std::string> progress;
    fixture.print.set_status_callback([&](const PrintBase::SlicingStatus& status) {
        if (status.percent == 80 && status.flags == PrintBase::SlicingStatus::DEFAULT)
            progress.push_back(status.text);
    });
    AutomaticGCode output;
    output.run(fixture.print);
    fixture.print.set_status_silent();
    const auto published = std::find(progress.begin(), progress.end(), "Generating G-code");
    REQUIRE(published != progress.end());
    REQUIRE(std::distance(progress.begin(), published) >= 2);
    for (auto it = progress.begin(); it != published; ++it) {
        const auto pass = std::distance(progress.begin(), it) + 1;
        REQUIRE(*it == "Estimating idle purge timing (" + std::to_string(pass) + "/7)");
    }
    if (separate_export) {
        REQUIRE(std::next(published) != progress.end());
        CHECK(*std::next(published) == "Generating G-code: layer 1");
    }
    size_t transitions = 0;
    for (const auto& layer : fixture.print.tool_ordering())
        transitions += layer.wiping_extrusions().flush_receiver_plan().transitions.size();
    REQUIRE(transitions > 0);
    CHECK(output.events().size() == transitions);
}

TEST_CASE("Idle purge uses the merged tool layer when object heights straddle a scaled Z boundary",
          "[FlushReceiver][AutomaticNoTower][IdlePurge][MergedIdleZ]")
{
    const bool skeleton = GENERATE(false, true);
    auto config = automatic_config();
    config.set_deserialize_strict("flush_into_skeleton", skeleton ? "1" : "0");
    config.set_deserialize_strict("pathological_segment_protection_enable", "0");
    config.set_deserialize_strict("filament_pre_flush_tower_time", "0.01,0.01");
    config.set_deserialize_strict("filament_pre_flush_tower_volume", "120,120");
    AutomaticPrintFixture fixture(config);
    // One print layer, but the first object and the merged tool layer
    // truncate to different internal coordinates at a scaling boundary.
    constexpr double z = 2.2;
    REQUIRE(fixture.print.objects().size() == 2);
    for (size_t i = 0; i < 2; ++i) {
        auto* layer = fixture.print.get_object(i)->get_layer(10);
        REQUIRE(layer->print_z == Approx(z));
        layer->print_z = z + (i == 0 ? -0.0000005 : 0.0000005);
    }
    AutomaticGCode output;
    output.run(fixture.print);
    size_t verified = 0;
    for (const auto& layer : fixture.print.tool_ordering())
        if (std::abs(layer.print_z - z) < EPSILON)
            for (const auto& event : layer.wiping_extrusions().flush_receiver_plan().transitions) {
                CHECK(event.required_mm3 == Approx(120.));
                CHECK(fixture.print.no_tower_thermal_purge_volume(
                    event.print_z, event.old_filament_id, event.new_filament_id) == Approx(120.));
                ++verified;
            }
    REQUIRE(verified > 0);
}

TEST_CASE("External-only idle corrections preserve infill and require equivalent audited commands for one pass",
          "[FlushReceiver][AutomaticNoTower][IdlePurge]")
{
    enum class Script { Grouped, Raw, ChangedGroup, Insufficient };
    const auto script = GENERATE(Script::Grouped, Script::Raw, Script::ChangedGroup, Script::Insufficient);
    bool fixed_support = false;
    if (script == Script::Grouped) fixed_support = GENERATE(false, true);
    CAPTURE(static_cast<int>(script), fixed_support);
    auto config = automatic_config(fixed_support);
    config.set_deserialize_strict("flush_into_skeleton", "0");
    if (fixed_support) config.set_deserialize_strict("support_filament", "2");
    config.set_deserialize_strict("pathological_segment_protection_enable", "0");
    config.set_deserialize_strict("flush_volumes_matrix", "0,60,60,0");
    config.set_deserialize_strict("flush_box_first_clean_length", "45");
    config.set_deserialize_strict("flush_box_need_clean_length_max", "100");
    // Saturate quickly in this small fixture. The grouped template reproduces
    // the i8 case: both 60 and 72 mm3 select 45 mm and deposit 35 mm.
    config.set_deserialize_strict("filament_pre_flush_tower_time", "0.01,0.01");
    config.set_deserialize_strict("filament_pre_flush_tower_volume",
                                  script == Script::ChangedGroup ? "120,120" : "72,72");
    std::string change = config.opt_string("change_filament_gcode");
    const std::string raw = "[flush_length]";
    const auto position = change.find(raw);
    REQUIRE(position != std::string::npos);
    switch (script) {
    case Script::Grouped:      change.replace(position, raw.size(), "{flush_length_1 - 10}"); break;
    case Script::Raw:          change.replace(position, raw.size(), "{flush_length + 15}"); break;
    case Script::ChangedGroup: change.replace(position, raw.size(), "{flush_length_1 + 15}"); break;
    case Script::Insufficient: change.replace(position, raw.size(), "26"); break;
    }
    config.set_deserialize_strict("change_filament_gcode", change);
    AutomaticPrintFixture fixture(config, fixed_support);
    const auto* object = fixture.print.objects().front();
    const auto before = object->step_state_with_timestamp(posInfill).timestamp;
    size_t timing_passes = 0;
    fixture.print.set_status_callback([&](const PrintBase::SlicingStatus& status) {
        if (status.text.find("Estimating idle purge timing") != std::string::npos) ++timing_passes;
    });
    AutomaticGCode output;
    output.run(fixture.print);
    fixture.print.set_status_silent();
    CHECK(object->step_state_with_timestamp(posInfill).timestamp == before);
    CHECK(timing_passes == (script == Script::Grouped ? 1 : 2));

    const double target = script == Script::ChangedGroup ? 120. : 72.;
    const auto events = output.events();
    size_t corrected = 0;
    for (const auto& event : events) {
        REQUIRE_FALSE(event.full);
        if (event.required != target) continue;
        ++corrected;
        if (script == Script::Grouped) CHECK(event.external == Approx(35. * automatic_test_filament_area));
        if (script == Script::Raw) CHECK(event.external == Approx(target + 15. * automatic_test_filament_area).margin(0.01));
        if (script == Script::ChangedGroup) CHECK(event.external == Approx(64. * automatic_test_filament_area));
    }
    REQUIRE(corrected > 0);
    size_t planned = 0;
    for (const auto& layer : fixture.print.tool_ordering())
        for (const auto& event : layer.wiping_extrusions().flush_receiver_plan().transitions) {
            CHECK(event.required_mm3 == event.external_mm3);
            const double thermal = fixture.print.no_tower_thermal_purge_volume(
                event.print_z, event.old_filament_id, event.new_filament_id);
            CHECK(event.required_mm3 == std::max(60., thermal));
            if (event.required_mm3 == target) ++planned;
        }
    CHECK(planned == corrected);
    if (script == Script::Grouped) {
        AutomaticGCode repeat;
        repeat.run(fixture.print);
        CHECK(automatic_executable_commands(repeat.text) == automatic_executable_commands(output.text));
        REQUIRE(repeat.events().size() == events.size());
        CHECK(repeat.text.find("remaining_credit_mm3=72 ") != std::string::npos);
        CHECK(output.text.find("remaining_credit_mm3=72 ") != std::string::npos);
    }
}

TEST_CASE("Skeleton demand shares one cleaning floor with support",
          "[FlushReceiver][AutomaticNoTower][DemandPolicy]")
{
    const double flush = GENERATE(0., 30., 120.);
    const bool skeleton = GENERATE(false, true);
    const bool support = GENERATE(false, true);
    auto config = automatic_config(support);
    config.set_deserialize_strict("flush_into_infill", "0");
    config.set_deserialize_strict("flush_into_skeleton", skeleton ? "1" : "0");
    config.set_deserialize_strict("prime_volume", "45");
    config.set_deserialize_strict("flush_multiplier", "0.5");
    config.set_key_value("flush_volumes_matrix", new ConfigOptionFloats{0., 2.*flush, 2.*flush, 0.});
    AutomaticPrintFixture fixture(config, support);
    bool saw_floor = false;
    for (const auto& layer : fixture.print.tool_ordering())
        for (const auto& transition : layer.wiping_extrusions().flush_receiver_plan().transitions) {
            CHECK(transition.required_mm3 >= flush);
            CHECK(transition.required_mm3 <= (skeleton ? std::max(45., flush) : flush));
            saw_floor |= std::abs(transition.required_mm3 - 45.) < 1e-6;
            CHECK(transition.required_mm3 == Approx(transition.external_mm3 + transition.internal_credit_mm3).margin(1e-6));
        }
    if (skeleton && flush < 45.) CHECK(saw_floor);
}

TEST_CASE("An unrelated zero-density skeleton cannot raise another object's demand", "[FlushReceiver][DemandPolicy]")
{
    auto config = automatic_config();
    config.set_deserialize_strict("prime_volume", "45");
    config.set_deserialize_strict("flush_volumes_matrix", "0,30,30,0");
    config.set_deserialize_strict("flush_into_skeleton", "0");
    AutomaticPrintFixture fixture(config);
    auto* zero = fixture.model.objects.front();
    zero->config.set_key_value("flush_into_skeleton", new ConfigOptionBool(true));
    zero->config.set_key_value("flush_into_infill", new ConfigOptionBool(false));
    zero->config.set_key_value("sparse_infill_density", new ConfigOptionPercent(0.));
    fixture.print.apply(fixture.model, config);
    fixture.print.process();
    for (const auto& layer : fixture.print.tool_ordering())
        for (const auto& transition : layer.wiping_extrusions().flush_receiver_plan().transitions)
            CHECK(transition.required_mm3 == Approx(30.));
}

TEST_CASE("Skeleton demand rejects an invalid cleaning floor", "[FlushReceiver][DemandPolicy]")
{
    const double cleaning = GENERATE(-1., std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity());
    auto config = automatic_config();
    config.set_deserialize_strict("flush_into_infill", "0");
    config.set_deserialize_strict("flush_into_skeleton", "1");
    config.set_key_value("prime_volume", new ConfigOptionFloat(cleaning));
    CHECK_THROWS(AutomaticPrintFixture(config));
}

TEST_CASE("Unselected models keep native density and manual skin", "[FlushReceiver][NativeUnselectedGeometry]")
{
    const bool skin = GENERATE(false, true);
    const bool support = GENERATE(false, true);
    auto config = automatic_config(support);
    config.set_deserialize_strict("flush_into_infill", "1"); // A stale saved option must remain inert.
    config.set_deserialize_strict("flush_into_skeleton", "0");
    config.set_deserialize_strict("sparse_infill_pattern", skin ? "locked-zag" : "grid");
    config.set_deserialize_strict("sparse_infill_density", "10%");
    config.set_deserialize_strict("minimum_skeleton_infill_density", skin ? "10%" : "15%");
    config.set_deserialize_strict("skin_infill_depth", skin ? "2" : "0");
    config.set_deserialize_strict("filament_colour", "#FFFFFF;#FFFFFF");
    AutomaticPrintFixture selected(config, support);
    config.set_deserialize_strict("prime_tower_toolchange_at_start", "0");
    AutomaticPrintFixture native(config, support, false);
    const bool same_geometry = fill_geometry(selected.print) == fill_geometry(native.print);
    CHECK(same_geometry);
}
