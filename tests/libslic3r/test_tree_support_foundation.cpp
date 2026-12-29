#include <catch2/catch.hpp>

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/FDM/FlushReceiver/Support.hpp"
#include "libslic3r/FDM/FlushReceiver/Plan.hpp"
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
#include <limits>
#include <memory>
#include <numeric>
#include <string>

using namespace Slic3r;

namespace {
using Result = FlushReceiver::FoundationResult;

DynamicPrintConfig tree_config(bool enabled = true)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_filaments(2);
    const std::initializer_list<std::pair<const char*, const char*>> settings = {
        // Keep automatic execution off so these tests inspect the unsealed producer.
        {"prime_tower_toolchange_at_start", "1"}, {"timelapse_type", "0"},
        {"enable_prime_tower", enabled ? "0" : "1"}, {"flush_into_solid_skeleton", "0"},
        {"flush_into_skeleton", "0"}, {"flush_into_support", "1"},
        {"flush_into_objects", "0"}, {"flush_into_infill", "0"},
        {"nozzle_diameter", "0.4"}, {"filament_diameter", "1.75,1.75"},
        {"single_extruder_multi_material", "1"},
        {"filament_map", "1,1"}, {"filament_map_2", "0,0"}, {"filament_map_mode", "Manual"},
        {"filament_type", "PLA;PLA"}, {"filament_soluble", "0,0"}, {"filament_is_support", "0,0"},
        {"flush_volumes_matrix", "0,80,80,0"},
        {"layer_height", "0.2"}, {"initial_layer_print_height", "0.2"},
        {"enable_support", "1"}, {"support_type", "tree(auto)"}, {"support_style", "tree_hybrid"},
        {"support_base_pattern", "rectilinear"}, {"support_base_pattern_tree", "hollow"},
        {"support_base_pattern_spacing", "1"}, {"tree_support_wall_count", "0"},
        {"tree_support_wall_count_tree", "0"}, {"tree_support_organic_validate_repair", "0"},
        {"support_filament", "0"}, {"support_interface_filament", "0"},
        {"support_interface_top_layers", "2"}, {"support_interface_bottom_layers", "0"},
        {"support_top_z_distance", "0.2"}, {"support_bottom_z_distance", "0.2"},
        {"support_threshold_angle", "45"}, {"support_critical_regions_only", "0"},
        {"independent_support_layer_height", "0"}, {"enable_arc_fitting", "0"},
        {"raft_layers", "0"}, {"brim_type", "no_brim"}, {"skirt_loops", "0"},
        {"exclude_object", "0"}, {"resolution", "0.012"}
    };
    for (const auto& setting : settings) {
        INFO("tree fixture config: " << setting.first);
        REQUIRE(print_config_def.get(setting.first) != nullptr);
        config.set_deserialize_strict(setting.first, setting.second);
    }
    return config;
}

ExPolygon nominal_rectangle(double x_min = 0., double x_max = 12.)
{
    return ExPolygon(Polygon(Points{Point::new_scale(x_min, 0.), Point::new_scale(x_max, 0.),
        Point::new_scale(x_max, 12.), Point::new_scale(x_min, 12.)}));
}

ExtrusionPath tree_path(float height = 0.2f)
{
    const Flow flow(0.44f, height, 0.4f);
    ExtrusionPath path(erSupportMaterial, flow.mm3_per_mm(), flow.width(), flow.height());
    path.polyline = Polyline(Points{Point::new_scale(1., 6.), Point::new_scale(11., 6.)});
    return path;
}

struct TreeFoundationFixture {
    Model model;
    Print print;
    PrintObject* object = nullptr;

    explicit TreeFoundationFixture(const char* style = "tree_hybrid")
    {
        ModelObject* item = model.add_object();
        item->add_volume(make_cube(20., 20., 2.))->config.set_key_value("extruder", new ConfigOptionInt(1));
        item->add_instance();
        auto config = tree_config();
        config.set_deserialize_strict("support_style", style);
        print.apply(model, config);
        print.set_status_silent();
        REQUIRE(print.objects().size() == 1);
        object = print.get_object(size_t(0));
        object->slice();
    }

    SupportLayer& add_layer(double z, double height = 0.2, bool structure = true)
    {
        const int id = int(object->support_layers().size());
        SupportLayer& layer = *object->add_tree_support_layer(id, height, z, z - height * 0.5);
        layer.tree_receiver_metadata = std::make_unique<TreeSupportReceiverMetadata>();
        layer.tree_receiver_metadata->resolved_style = smsTreeHybrid;
        layer.tree_receiver_metadata->regions.push_back({nominal_rectangle(), structure});
        layer.tree_receiver_metadata->regions.back().kind = TreeReceiverRegionKind::Base;
        if (structure)
            add_path(layer, tree_path(float(height)));
        return layer;
    }

    void add_path(SupportLayer& layer, const ExtrusionPath& path)
    {
        layer.support_fills.append(path);
        TreeReceiverGeneratedEntity record;
        record.entity = layer.support_fills.entities.back();
        record.source = SupportFlushPathSource::TreeBodyInfill;
        record.region_index = 0;
        record.reference_spacing = Flow(path.width, path.height, 0.4f).spacing();
        record.fill_pattern = ipSupportBase;
        record.node_type = 2; // The real generator's ePolygon.
        record.dependency = TreeReceiverDependency::None;
        record.detachable = true;
        record.generation_rejections = TreeReceiverRejection::None;
        record.complete_region_mapping = true;
        layer.tree_receiver_metadata->generated_entities.push_back(record);
    }

    const ExtrusionEntity* add_shell(SupportLayer& layer, std::size_t region_index = 0)
    {
        ExtrusionPath path = tree_path();
        path.polyline = Polyline(Points{Point::new_scale(1., 1.), Point::new_scale(11., 1.),
            Point::new_scale(11., 11.), Point::new_scale(1., 11.), Point::new_scale(1., 1.)});
        layer.support_fills.append(ExtrusionLoop(path));
        TreeReceiverGeneratedEntity record;
        record.entity = layer.support_fills.entities.back();
        record.source = SupportFlushPathSource::TreeBranchShell;
        record.region_index = region_index;
        record.reference_spacing = Flow(path.width, path.height, 0.4f).spacing();
        record.fill_pattern = ipRectilinear;
        record.node_type = 0;
        record.generation_rejections = TreeReceiverRejection::None;
        record.complete_region_mapping = true;
        layer.tree_receiver_metadata->generated_entities.push_back(record);
        return record.entity;
    }

    void finalize()
    {
        for (SupportLayer* layer : object->support_layers())
            FlushReceiver::finalize_tree_receiver_metadata(*layer);
    }
};

struct RealTreeFixture {
    Model model;
    Print print;

    explicit RealTreeFixture(bool enabled, int tree_wall_loops = 0, bool native_fallback_control = false,
                             const char* branch_style = nullptr, const char* branch_pattern = "rectilinear",
                             const char* cross_height = "0")
    {
        const auto resources = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources";
        REQUIRE(boost::filesystem::is_directory(resources));
        set_resources_dir(resources.string());
        ModelObject* item = model.add_object();
        item->name = native_fallback_control ? "wide-hybrid-native-fallback" : "independent-hybrid-cantilever";
        // Wide flat overhangs become ePolygon in Hybrid. The V1-B fixture uses
        // two 3x8 overhangs below the 10 mm/100 mm2 polygon thresholds, and a
        // 6 mm stem height lets ordinary round branches retain a stable base.
        const bool native_branch_control = branch_style != nullptr && std::string(branch_style) == "tree_hybrid";
        TriangleMesh stem = native_fallback_control ? make_cube(8., 24., 4.) :
            native_branch_control ? make_cube(3., 8., 6.) : make_cube(4., 14., 3.);
        if (!native_fallback_control)
            stem.translate(Vec3f(native_branch_control ? 3.f : 10.f, 0.f, 0.f));
        TriangleMesh roof = native_fallback_control ? make_cube(40., 24., 0.8) :
            native_branch_control ? make_cube(9., 8., 0.8) : make_cube(24., 14., 0.8);
        roof.translate(Vec3f(0.f, 0.f, native_fallback_control ? 4.f : native_branch_control ? 6.f : 3.f));
        stem.merge(roof);
        item->add_volume(stem)->config.set_key_value("extruder", new ConfigOptionInt(1));
        item->add_instance()->set_offset(Vec3d(30., 30., 0.));
        item->ensure_on_bed();
        // Use two physical materials on the same plate.
        // This second object has no overhang and contributes no tree geometry.
        ModelObject* second = model.add_object();
        second->name = "tree-proof-second-material";
        second->add_volume(make_cube(10., 10., native_branch_control ? 6.8 : 4.8))
            ->config.set_key_value("extruder", new ConfigOptionInt(2));
        second->add_instance()->set_offset(Vec3d(100., 30., 0.));
        second->ensure_on_bed();
        auto config = tree_config(enabled);
        config.set_deserialize_strict("tree_support_wall_count_tree", std::to_string(tree_wall_loops));
        if (!native_fallback_control) {
            // Match the independently verified end-to-end Hybrid positive.
            // The negative control retains its original geometry AND settings.
            config.set_deserialize_strict("support_base_pattern_spacing", "2");
            config.set_deserialize_strict("support_interface_bottom_layers", "2");
        }
        config.set_deserialize_strict("tree_hybrid_cross_height", cross_height);
        if (branch_style != nullptr) {
            config.set_deserialize_strict("support_style", branch_style);
            config.set_deserialize_strict("support_base_pattern_tree", branch_pattern);
            config.set_deserialize_strict("tree_support_branch_diameter", "6");
        }
        if (native_branch_control) {
            // At 45 degrees this small cantilever is filtered out by native
            // overhang generation (there are zero support layers). Use the
            // independently probed 30-degree Hybrid positive. Strong keeps its
            // original wide/short native fixture: the narrow variant carries
            // genuine cooling obligations and correctly cannot be borrowed.
            config.set_deserialize_strict("support_threshold_angle", "30");
        }
        print.apply(model, config);
        print.set_status_silent();
        print.process();
        REQUIRE(print.objects().size() == 2);
        REQUIRE(print.used_physical_extruders().size() == 2);
    }
};
} // namespace

TEST_CASE("Hybrid cross height selects low polygon interiors only", "[TreeSupportReceiver][HybridCrossHeight]")
{
    // The wide cantilever has a 4 mm opening. Inspect generated body paths,
    // not the serialized setting or the aggregate number of support blocks.
    const char* limit = GENERATE("0", "2", "5");
    RealTreeFixture fixture(true, 1, true, nullptr, "rectilinear", limit);
    PrintObject& object = *fixture.print.get_object(size_t(0));
    size_t body = 0, cross = 0;
    for (SupportLayer* layer : object.support_layers()) {
        if (!layer->tree_receiver_metadata)
            continue;
        for (const auto& path : layer->tree_receiver_metadata->generated_entities) {
            if (path.source != SupportFlushPathSource::TreeBodyInfill)
                continue;
            ++body;
            if (path.fill_pattern == ipCross) {
                ++cross;
                CHECK(layer->print_z < 5.);
            }
        }
    }
    REQUIRE(body > 0);
    CHECK((cross > 0) == (std::string(limit) == "5"));
}

TEST_CASE("Tree descriptors bind final direct indices and reject stale geometry generations", "[TreeSupportReceiver][TreeFoundation]")
{
    TreeFoundationFixture fixture;
    SupportLayer& lower = fixture.add_layer(0.4);
    SupportLayer& current = fixture.add_layer(0.6);
    ExtrusionPath second = tree_path();
    second.polyline.translate(Point::new_scale(0., 1.));
    fixture.add_path(current, second);
    const ExtrusionEntity* first = current.support_fills.entities.front();
    std::swap(current.support_fills.entities[0], current.support_fills.entities[1]);
    fixture.finalize();
    REQUIRE(current.support_fills.entities[1] == first);
    const TreeReceiverDescriptor* descriptor = FlushReceiver::tree_receiver_descriptor(current, 1);
    REQUIRE(descriptor != nullptr);
    const std::uint64_t generation = descriptor->source_generation;
    CHECK(FlushReceiver::evaluate_tree_support_foundation(*fixture.object, current, 1, generation) == Result::Supported);

    SECTION("in-place simplification changes require final rebinding") {
        auto& path = *dynamic_cast<ExtrusionPath*>(current.support_fills.entities[1]);
        path.polyline.points.front().x() += 100;
        CHECK(FlushReceiver::evaluate_tree_support_foundation(*fixture.object, current, 1, generation) == Result::UnsupportedGeometry);
        FlushReceiver::finalize_tree_receiver_metadata(current);
        REQUIRE(FlushReceiver::tree_receiver_descriptor(current, 1) != nullptr);
        CHECK(FlushReceiver::tree_receiver_descriptor(current, 1)->source_generation != generation);
        CHECK(FlushReceiver::evaluate_tree_support_foundation(*fixture.object, current, 1, generation) == Result::UnsupportedGeometry);
        CHECK(FlushReceiver::evaluate_tree_support_foundation(*fixture.object, current, 1) == Result::Supported);
    }
    SECTION("source tags without cached generation metadata grant no credit") {
        current.tree_receiver_metadata.reset();
        CHECK(current.support_fills.support_flush_source(1) == SupportFlushPathSource::TreeBodyInfill);
        CHECK(FlushReceiver::evaluate_tree_support_foundation(*fixture.object, current, 1, generation) == Result::UnsupportedGeometry);
    }
    SECTION("a later reorder cannot redirect a frozen reservation") {
        std::swap(current.support_fills.entities[0], current.support_fills.entities[1]);
        CHECK(FlushReceiver::tree_receiver_descriptor(current, 1) == nullptr);
        CHECK(FlushReceiver::evaluate_tree_support_foundation(*fixture.object, current, 1, generation) == Result::UnsupportedGeometry);
    }
    CHECK(lower.support_type == stInnerTree);
}

TEST_CASE("Tree foundation resolves actual leaf bottom Z and rejects missing or partial regions", "[TreeSupportReceiver][TreeFoundation]")
{
    TreeFoundationFixture fixture;
    SupportLayer& lower = fixture.add_layer(0.4);
    fixture.add_layer(0.5, 0.1, false); // Unrelated contact-only event.
    SupportLayer& current = fixture.add_layer(0.6, 0.1, false);
    fixture.add_path(current, tree_path(0.2f));
    current.tree_receiver_metadata->regions.front().has_generated_structure = true;
    Result expected = Result::Supported;
    SECTION("an unrelated intervening event is not the body foundation") {}
    SECTION("no exact bottom-Z event") { lower.print_z = 0.38; expected = Result::VerticalGap; }
    SECTION("matched but empty foundation") { lower.support_fills.clear(); expected = Result::MissingLayer; }
    SECTION("another island does not prove a filtered island") {
        lower.tree_receiver_metadata->regions.front().has_generated_structure = false;
        lower.tree_receiver_metadata->regions.push_back({nominal_rectangle(20., 32.), true});
        lower.tree_receiver_metadata->regions.back().kind = TreeReceiverRegionKind::Base;
        ExtrusionPath other_island = tree_path();
        other_island.polyline.translate(Point::new_scale(20., 0.));
        fixture.add_path(lower, other_island);
        lower.tree_receiver_metadata->generated_entities.back().region_index = 1;
        expected = Result::OutsideRegion;
    }
    SECTION("a genuine hole remains unsupported") {
        lower.tree_receiver_metadata->regions.front().nominal_region.holes.emplace_back(Points{
            Point::new_scale(5., 5.), Point::new_scale(5., 7.), Point::new_scale(7., 7.), Point::new_scale(7., 5.)});
        expected = Result::OutsideRegion;
    }
    SECTION("a roof domain is not a body foundation") {
        lower.tree_receiver_metadata->regions.front().kind = TreeReceiverRegionKind::Roof;
        expected = Result::MissingLayer;
    }
    SECTION("a true partial lateral overhang is rejected as a whole") {
        lower.tree_receiver_metadata->regions.front().nominal_region = nominal_rectangle(0., 10.);
        expected = Result::OutsideRegion;
    }
    fixture.finalize();
    CHECK(FlushReceiver::evaluate_tree_support_foundation(*fixture.object, current, 0) == expected);
}

TEST_CASE("Tree nominal footprint uses actual generator layer-height spacing", "[TreeSupportReceiver][TreeFoundation]")
{
    TreeFoundationFixture fixture;
    fixture.add_layer(0.7);
    SupportLayer& current = fixture.add_layer(1., 0.3, false);
    ExtrusionPath path = tree_path(0.3f);
    const double actual_spacing = Flow(path.width, path.height, 0.4f).spacing();
    const double fixed_spacing = Flow(path.width, 0.2f, 0.4f).spacing();
    const double x = 12. - actual_spacing * 0.5 - 0.001;
    path.polyline = Polyline(Points{Point::new_scale(x, 1.), Point::new_scale(x, 11.)});
    fixture.add_path(current, path);
    current.tree_receiver_metadata->regions.front().has_generated_structure = true;
    fixture.finalize();
    CHECK_FALSE(diff(offset(path.polyline, float(scale_(fixed_spacing * 0.5))),
                     ExPolygons{fixture.object->support_layers().front()->tree_receiver_metadata->regions.front().nominal_region}).empty());
    CHECK(FlushReceiver::evaluate_tree_support_foundation(*fixture.object, current, 0) == Result::Supported);
}

TEST_CASE("Unknown dependencies and protected tree sources cannot impersonate independent infill", "[TreeSupportReceiver][TreeFoundation]")
{
    TreeFoundationFixture fixture;
    fixture.add_layer(0.4);
    SupportLayer& current = fixture.add_layer(0.6);
    TreeReceiverGeneratedEntity& record = current.tree_receiver_metadata->generated_entities.front();
    SECTION("same-layer wall dependency") { record.dependency = TreeReceiverDependency::SameLayerPredecessor; }
    SECTION("unknown dependency") { record.dependency = TreeReceiverDependency::Unknown; }
    SECTION("not detachable") { record.detachable = false; }
    SECTION("round branch cannot claim wall-free polygon independence") { record.node_type = 0; }
    SECTION("honeycomb is outside the first pattern contract") { record.fill_pattern = ipHoneycomb; }
    SECTION("repair source remains protected") { record.source = SupportFlushPathSource::TreeRepair; }
    SECTION("organic metadata remains protected") { current.tree_receiver_metadata->resolved_style = smsTreeOrganic; }
    SECTION("an interface domain cannot impersonate body provenance") {
        current.tree_receiver_metadata->regions.front().kind = TreeReceiverRegionKind::Roof;
    }
    SECTION("zero extrusion is not capacity") { dynamic_cast<ExtrusionPath*>(current.support_fills.entities.front())->mm3_per_mm = 0.; }
    SECTION("unexpected direct cooling metadata is still protected") {
        // set_overhang_degree deliberately ignores support-role paths; build
        // an actual malformed/protected marker rather than calling that no-op.
        dynamic_cast<ExtrusionPath*>(current.support_fills.entities.front())->overhang_degree = 10.;
    }
    SECTION("linear fitting cannot reverse its point interval") {
        auto& path = *dynamic_cast<ExtrusionPath*>(current.support_fills.entities.front());
        path.polyline.fitting_result.push_back(PathFittingData{1, 0, EMovePathType::Linear_move, ArcSegment()});
    }
    SECTION("linear fitting cannot address beyond the final point list") {
        auto& path = *dynamic_cast<ExtrusionPath*>(current.support_fills.entities.front());
        path.polyline.fitting_result.push_back(PathFittingData{
            0, path.polyline.points.size(), EMovePathType::Linear_move, ArcSegment()});
    }
    fixture.finalize();
    CHECK(FlushReceiver::evaluate_tree_support_foundation(*fixture.object, current, 0) == Result::UnsupportedGeometry);
}

TEST_CASE("Real 2D Hybrid generation exposes independent existing infill without altering tree paths", "[TreeSupportReceiver][TreeFoundation][TreeToolpaths]")
{
    // Both wall settings are zero. SupportParameters also uses the TREE wall
    // setting to select its native filler, including Hybrid polygon regions.
    // A nonzero tree setting chooses a different filler which can leave native
    // fallback contours even when this polygon's normal wall setting is zero.
    RealTreeFixture enabled(true);
    RealTreeFixture baseline(false);
    PrintObject& object = *enabled.print.get_object(size_t(0));
    const PrintObject& reference = *baseline.print.get_object(size_t(0));
    REQUIRE_FALSE(object.support_layers().empty());
    REQUIRE(object.support_layers().size() == reference.support_layers().size());
    std::size_t body = 0, independent = 0, supported = 0;
    for (std::size_t layer_index = 0; layer_index < object.support_layers().size(); ++layer_index) {
        SupportLayer& layer = *object.support_layers()[layer_index];
        const SupportLayer& original = *reference.support_layers()[layer_index];
        REQUIRE(layer.support_type == stInnerTree); // Independent 2D tree, not shared SupportCommon.
        REQUIRE(layer.tree_receiver_metadata != nullptr);
        // Tower mode must produce the same native paths without receiver evidence.
        REQUIRE(original.tree_receiver_metadata == nullptr);
        CHECK_FALSE(original.tree_receiver_cooling_domain.complete);
        CHECK(original.tree_receiver_cooling_domain.regions.empty());
        CHECK(layer.print_z == original.print_z);
        CHECK(layer.height == original.height);
        CHECK(layer.support_fills.total_volume() == Approx(original.support_fills.total_volume()).margin(1e-7));
        const Polylines actual_paths = layer.support_fills.as_polylines();
        const Polylines original_paths = original.support_fills.as_polylines();
        REQUIRE(actual_paths.size() == original_paths.size());
        for (std::size_t path = 0; path < actual_paths.size(); ++path)
            CHECK(actual_paths[path].points == original_paths[path].points);
        FlushReceiver::finalize_tree_receiver_metadata(layer);
    }
    for (const SupportLayer* layer : object.support_layers()) {
        for (std::size_t index = 0; index < layer->support_fills.size(); ++index) {
            if (layer->support_fills.support_flush_source(index) != SupportFlushPathSource::TreeBodyInfill)
                continue;
            ++body;
            const TreeReceiverDescriptor* descriptor = FlushReceiver::tree_receiver_descriptor(*layer, index);
            REQUIRE(descriptor != nullptr);
            if (descriptor->dependency == TreeReceiverDependency::None && descriptor->detachable)
                ++independent;
            if (FlushReceiver::evaluate_tree_support_foundation(object, *layer, index) == Result::Supported)
                ++supported;
        }
    }
    INFO("real 2D tree body=" << body << " independent=" << independent << " supported=" << supported);
    REQUIRE(body > 0);
    REQUIRE(independent > 0);
    REQUIRE(supported > 0);
}

TEST_CASE("Native Hybrid fallback contours remain explicit predecessors when the filler changes",
          "[TreeSupportReceiver][TreeFoundation][TreeToolpaths]")
{
    // Preserve the originally rejected 40x24 fixture as a meaningful negative
    // control. V1-B may borrow its interior only under the complete actual-shell
    // protocol; it may never suppress those loops or relabel it independent.
    RealTreeFixture fixture(true, 1, true);
    PrintObject& object = *fixture.print.get_object(size_t(0));
    std::size_t body = 0, blocked = 0, supported = 0, same_region_shells = 0;
    for (SupportLayer* layer : object.support_layers()) {
        FlushReceiver::finalize_tree_receiver_metadata(*layer);
        for (std::size_t index = 0; index < layer->support_fills.size(); ++index) {
            if (layer->support_fills.support_flush_source(index) != SupportFlushPathSource::TreeBodyInfill)
                continue;
            ++body;
            const TreeReceiverDescriptor* descriptor = FlushReceiver::tree_receiver_descriptor(*layer, index);
            REQUIRE(descriptor != nullptr);
            INFO("native filler=" << int(descriptor->fill_pattern) << " dependency=" << int(descriptor->dependency));
            if (descriptor->dependency != TreeReceiverDependency::None || !descriptor->detachable)
                ++blocked;
            for (const TreeReceiverGeneratedEntity& record : layer->tree_receiver_metadata->generated_entities)
                if (record.region_index == descriptor->region_index && record.source == SupportFlushPathSource::TreeBranchShell)
                    ++same_region_shells;
            if (FlushReceiver::evaluate_tree_support_foundation(object, *layer, index) == Result::Supported) {
                ++supported;
                CHECK(descriptor->dependency == TreeReceiverDependency::SameLayerPredecessor);
                REQUIRE_FALSE(descriptor->predecessors.empty());
                CHECK(FlushReceiver::validate_tree_receiver_predecessors(*layer, index, descriptor->source_generation));
            }
        }
    }
    INFO("native fallback body=" << body << " blocked=" << blocked << " shells=" << same_region_shells << " supported=" << supported);
    REQUIRE(body > 0);
    CHECK(blocked == body);
    CHECK(same_region_shells > 0);
}

TEST_CASE("Explicit tree shell predecessors bind by identity and reject incomplete or stale obligations",
          "[TreeSupportReceiver][TreeFoundation][TreePredecessors]")
{
    const char* style = GENERATE("tree_hybrid", "tree_strong");
    const int node_type = GENERATE(0, 1, 2);
    INFO("style=" << style << " node=" << node_type);
    TreeFoundationFixture fixture(style);
    fixture.add_layer(0.4);
    SupportLayer& current = fixture.add_layer(0.6);
    auto& metadata = *current.tree_receiver_metadata;
    metadata.resolved_style = std::string(style) == "tree_strong" ? smsTreeStrong : smsTreeHybrid;
    metadata.generated_entities.front().dependency = TreeReceiverDependency::SameLayerPredecessor;
    metadata.generated_entities.front().node_type = node_type;
    const ExtrusionEntity* body = current.support_fills.entities.front();
    const ExtrusionEntity* first_shell = fixture.add_shell(current);
    fixture.add_shell(current);
    // This is the native generator's difficult case: the interior and both
    // shells were subsequently reordered, so generation indices are obsolete.
    std::swap(current.support_fills.entities.front(), current.support_fills.entities.back());
    fixture.finalize();
    const auto body_index = [&]() {
        return std::size_t(std::find(current.support_fills.entities.begin(), current.support_fills.entities.end(), body) -
                           current.support_fills.entities.begin());
    };
    const std::size_t index = body_index();
    const TreeReceiverDescriptor* descriptor = FlushReceiver::tree_receiver_descriptor(current, index);
    REQUIRE(descriptor != nullptr);
    REQUIRE(descriptor->predecessors.size() == 2);
    const std::uint64_t generation = descriptor->source_generation;
    REQUIRE(FlushReceiver::validate_tree_receiver_predecessors(current, index, generation));
    REQUIRE(FlushReceiver::evaluate_tree_support_foundation(*fixture.object, current, index, generation) == Result::Supported);

    SECTION("a shell motion changed after finalization") {
        auto* shell = dynamic_cast<ExtrusionLoop*>(const_cast<ExtrusionEntity*>(first_shell));
        REQUIRE(shell != nullptr);
        shell->paths.front().polyline.points.front().x() += 100;
    }
    SECTION("a reservation cannot omit an actual normal shell") {
        metadata.descriptors[index].predecessors.pop_back();
    }
    SECTION("a shell source changed to unknown") {
        const std::size_t shell_index = descriptor->predecessors.front().root_index;
        current.support_fills.set_support_flush_source(shell_index, shell_index + 1, SupportFlushPathSource::Unknown);
    }
    SECTION("a different island's shell is not this island's predecessor") {
        metadata.generated_entities[1].region_index = 1;
    }
    SECTION("a missing final root must not shrink the obligation") {
        const auto found = std::find(current.support_fills.entities.begin(), current.support_fills.entities.end(), first_shell);
        REQUIRE(found != current.support_fills.entities.end());
        current.support_fills.remove(std::size_t(found - current.support_fills.entities.begin()));
        FlushReceiver::finalize_tree_receiver_metadata(current);
        const auto* rebound = FlushReceiver::tree_receiver_descriptor(current, body_index());
        REQUIRE(rebound != nullptr);
        CHECK_FALSE(rebound->detachable);
        CHECK_FALSE(FlushReceiver::validate_tree_receiver_predecessors(current, body_index()));
    }
    SECTION("the predecessor cannot be the candidate itself") {
        metadata.descriptors[index].predecessors.front().root_index = index;
    }
    SECTION("a regenerated generation does not honor old selectors") {
        FlushReceiver::finalize_tree_receiver_metadata(current);
    }
    SECTION("compound loops require a different per-path execution contract") {
        auto* shell = dynamic_cast<ExtrusionLoop*>(const_cast<ExtrusionEntity*>(first_shell));
        REQUIRE(shell != nullptr);
        shell->paths.push_back(shell->paths.front());
        FlushReceiver::finalize_tree_receiver_metadata(current);
        REQUIRE(shell->paths.size() == 2);
        CHECK_FALSE(FlushReceiver::validate_tree_receiver_predecessors(current, body_index()));
        CHECK(FlushReceiver::evaluate_tree_support_foundation(*fixture.object, current, body_index()) == Result::UnsupportedGeometry);
    }
    CHECK_FALSE(FlushReceiver::validate_tree_receiver_predecessors(current, body_index(), generation));
    CHECK(FlushReceiver::evaluate_tree_support_foundation(*fixture.object, current, body_index(), generation) == Result::UnsupportedGeometry);
}

TEST_CASE("Dependent tree interiors retain exact bottom Z and hole protection",
          "[TreeSupportReceiver][TreeFoundation][TreePredecessors]")
{
    TreeFoundationFixture fixture;
    SupportLayer& lower = fixture.add_layer(0.4);
    fixture.add_layer(0.5, 0.1, false);
    SupportLayer& current = fixture.add_layer(0.6);
    auto& record = current.tree_receiver_metadata->generated_entities.front();
    record.dependency = TreeReceiverDependency::SameLayerPredecessor;
    record.node_type = 0;
    fixture.add_shell(current);
    Result expected = Result::Supported;
    SECTION("complete normal shells do not remove a lower vertical gap") {
        lower.print_z = 0.38;
        expected = Result::VerticalGap;
    }
    SECTION("complete normal shells do not fill a lower hole") {
        lower.tree_receiver_metadata->regions.front().nominal_region.holes.emplace_back(Points{
            Point::new_scale(5., 5.), Point::new_scale(5., 7.), Point::new_scale(7., 7.), Point::new_scale(7., 5.)});
        expected = Result::OutsideRegion;
    }
    SECTION("actual leaf bottom skips unrelated intervening events") {
        // The empty event at 0.5 is deliberately not the actual 0.4 bottom.
    }
    fixture.finalize();
    REQUIRE(FlushReceiver::validate_tree_receiver_predecessors(current, 0));
    CHECK(FlushReceiver::evaluate_tree_support_foundation(*fixture.object, current, 0) == expected);
}

TEST_CASE("Real Strong and Hybrid branches expose unchanged interiors with actual same-island shells",
          "[TreeSupportReceiver][TreeFoundation][TreeToolpaths][TreePredecessors]")
{
    const char* style = GENERATE("tree_strong", "tree_hybrid");
    const char* pattern = GENERATE("rectilinear", "rectilinear-grid");
    INFO("native branch style=" << style << " pattern=" << pattern);
    RealTreeFixture enabled(true, 1, false, style, pattern);
    RealTreeFixture baseline(false, 1, false, style, pattern);
    PrintObject& object = *enabled.print.get_object(size_t(0));
    const PrintObject& reference = *baseline.print.get_object(size_t(0));
    REQUIRE(object.support_layers().size() == reference.support_layers().size());
    std::size_t branch_groups = 0, supported_branches = 0;
    std::size_t cooling_clear = 0, cooling_intersects = 0, cooling_unproven = 0, reported_cooling_clear = 0;
    for (std::size_t layer_index = 0; layer_index < object.support_layers().size(); ++layer_index) {
        SupportLayer& layer = *object.support_layers()[layer_index];
        const SupportLayer& original = *reference.support_layers()[layer_index];
        CHECK(layer.print_z == original.print_z);
        CHECK(layer.height == original.height);
        CHECK(layer.support_fills.total_volume() == Approx(original.support_fills.total_volume()).margin(1e-7));
        const Polylines actual = layer.support_fills.as_polylines();
        const Polylines expected = original.support_fills.as_polylines();
        REQUIRE(actual.size() == expected.size());
        for (std::size_t path = 0; path < actual.size(); ++path)
            CHECK(actual[path].points == expected[path].points);
        FlushReceiver::finalize_tree_receiver_metadata(layer);
    }
    for (const SupportLayer* layer : object.support_layers()) {
        for (std::size_t index = 0; index < layer->support_fills.size(); ++index) {
            const auto* descriptor = FlushReceiver::tree_receiver_descriptor(*layer, index);
            if (descriptor != nullptr) {
                cooling_clear += descriptor->cooling_status == TreeReceiverCoolingStatus::Clear;
                cooling_intersects += descriptor->cooling_status == TreeReceiverCoolingStatus::Intersects;
                cooling_unproven += descriptor->cooling_status == TreeReceiverCoolingStatus::Unproven;
                const bool producer_cooling = tree_receiver_has_rejection(descriptor->generation_rejections,
                    TreeReceiverRejection::CoolingObligation);
                if (producer_cooling)
                    CHECK(descriptor->cooling_status != TreeReceiverCoolingStatus::NotRequired);
                if (descriptor->cooling_status == TreeReceiverCoolingStatus::Clear) {
                    if (producer_cooling) ++reported_cooling_clear;
                    REQUIRE(layer->tree_receiver_metadata->cooling_domain.complete);
                    // Independent minimum proof: a Clear root's real bead-width
                    // footprint cannot intersect the producer's recorded domain.
                    // The finalizer additionally enforces its separation band.
                    const Polygons footprint = descriptor->entity->polygons_covered_by_width();
                    REQUIRE_FALSE(footprint.empty());
                    CHECK(intersection(layer->tree_receiver_metadata->cooling_domain.regions, footprint).empty());
                }
            }
            if (descriptor == nullptr || descriptor->node_type == 2 ||
                descriptor->dependency != TreeReceiverDependency::SameLayerPredecessor || !descriptor->detachable)
                continue;
            ++branch_groups;
            REQUIRE_FALSE(descriptor->predecessors.empty());
            CHECK(FlushReceiver::validate_tree_receiver_predecessors(*layer, index, descriptor->source_generation));
            for (const auto& predecessor : descriptor->predecessors)
                CHECK(layer->support_fills.support_flush_source(predecessor.root_index) == SupportFlushPathSource::TreeBranchShell);
            if (FlushReceiver::evaluate_tree_support_foundation(object, *layer, index) == Result::Supported)
                ++supported_branches;
        }
    }
    INFO("native branch groups=" << branch_groups << " foundation-supported=" << supported_branches
         << " cooling-clear=" << cooling_clear << " cooling-intersects=" << cooling_intersects
         << " cooling-unproven=" << cooling_unproven << " producer-cooling-but-clear=" << reported_cooling_clear);
    REQUIRE(branch_groups > 0);
    REQUIRE(supported_branches > 0);
}

TEST_CASE("Tree adapter reports one precise first rejection from explicit producer facts",
          "[TreeSupportReceiver][TreeFoundation][TreeRejectionFacts]")
{
    using Reason = FlushReceiver::QualificationReason;
    const int failure = GENERATE(0, 1, 2, 3, 4);
    TreeFoundationFixture fixture;
    fixture.add_layer(0.4);
    SupportLayer& current = fixture.add_layer(0.6);
    auto& record = current.tree_receiver_metadata->generated_entities.front();
    Reason expected = Reason::TreeUnknownDependency;
    switch (failure) {
    case 0:
        record.generation_rejections = TreeReceiverRejection::CoolingObligation;
        expected = Reason::TreeCoolingObligation;
        break;
    case 1:
        record.generation_rejections = TreeReceiverRejection::StructuralObligation;
        expected = Reason::TreeStructuralObligation;
        break;
    case 2:
        record.generation_rejections = TreeReceiverRejection::OrderedDependency;
        record.dependency = TreeReceiverDependency::OrderedAncestor;
        expected = Reason::TreeOrderedDependency;
        break;
    case 3:
        record.generation_rejections = TreeReceiverRejection::UnknownDependency;
        break;
    case 4:
        // This identity failure is discovered by final binding, not fabricated
        // as a cooling fact. Losing a known shell cannot shrink the obligation.
        record.dependency = TreeReceiverDependency::SameLayerPredecessor;
        fixture.add_shell(current);
        current.support_fills.remove(current.support_fills.size() - 1);
        expected = Reason::TreeIdentityBinding;
        break;
    }
    fixture.finalize();
    REQUIRE(FlushReceiver::validate_tree_protection_metadata(current));
    FlushReceiver::QualificationAudit audit;
    const auto groups = FlushReceiver::collect_tree_support_groups(*fixture.object, current, audit);
    INFO("explicit rejection scenario=" << failure << " expected reason=" << int(expected));
    CHECK(groups.empty());
    CHECK(audit.count(expected) == 1);
    CHECK(audit.count(Reason::TreeDependency) == 0);
    CHECK(std::accumulate(audit.counts.begin(), audit.counts.end(), std::size_t(0)) == 1);
}

namespace {
ExPolygon cooling_rectangle(double xmin, double ymin, double xmax, double ymax)
{
    return ExPolygon(Polygon(Points{Point::new_scale(xmin, ymin), Point::new_scale(xmax, ymin),
        Point::new_scale(xmax, ymax), Point::new_scale(xmin, ymax)}));
}

const TreeReceiverDescriptor& cooling_descriptor(const SupportLayer& layer, std::size_t root = 0)
{
    const auto* descriptor = FlushReceiver::tree_receiver_descriptor(layer, root);
    REQUIRE(descriptor != nullptr);
    REQUIRE(descriptor->source_generation != 0);
    return *descriptor;
}

bool effectively_cooling(const TreeReceiverDescriptor& descriptor)
{
    return tree_receiver_has_rejection(tree_receiver_effective_rejections(descriptor),
                                       TreeReceiverRejection::CoolingObligation);
}
}

TEST_CASE("Tree cooling distinguishes missing knowledge from a proved empty or distant domain",
          "[TreeSupportReceiver][TreeFoundation][TreeCoolingDomain]")
{
    const bool producer_cooling = GENERATE(false, true);
    const int domain_kind = GENERATE(0, 1, 2, 3); // missing, known empty, distant, intersects.
    TreeFoundationFixture fixture;
    fixture.add_layer(0.4);
    SupportLayer& current = fixture.add_layer(0.6);
    auto& metadata = *current.tree_receiver_metadata;
    if (producer_cooling)
        metadata.generated_entities.front().generation_rejections = TreeReceiverRejection::CoolingObligation;
    metadata.cooling_domain.complete = domain_kind != 0;
    if (domain_kind == 2)
        metadata.cooling_domain.regions.push_back(cooling_rectangle(0., 0., 12., 1.));
    if (domain_kind == 3)
        metadata.cooling_domain.regions.push_back(cooling_rectangle(4., 5., 8., 7.));
    const auto* original = current.support_fills.entities.front();
    const auto geometry = FlushReceiver::tree_support_entity_fingerprint(*original);
    fixture.finalize();
    const auto& descriptor = cooling_descriptor(current);
    const TreeReceiverCoolingStatus expected = domain_kind == 0 ?
        (producer_cooling ? TreeReceiverCoolingStatus::Unproven : TreeReceiverCoolingStatus::NotRequired) :
        (domain_kind == 3 ? TreeReceiverCoolingStatus::Intersects : TreeReceiverCoolingStatus::Clear);
    CHECK(descriptor.cooling_status == expected);
    const bool allowed = expected == TreeReceiverCoolingStatus::Clear || expected == TreeReceiverCoolingStatus::NotRequired;
    CHECK(effectively_cooling(descriptor) == !allowed);
    CHECK(FlushReceiver::evaluate_tree_support_foundation(*fixture.object, current, 0) ==
          (allowed ? Result::Supported : Result::UnsupportedGeometry));
    // Regional evidence refines eligibility, never edits producer facts or
    // printable geometry. An unreported collision is protected too.
    CHECK(tree_receiver_has_rejection(descriptor.generation_rejections, TreeReceiverRejection::CoolingObligation) == producer_cooling);
    CHECK(current.support_fills.entities.front() == original);
    CHECK(FlushReceiver::tree_support_entity_fingerprint(*original) == geometry);
}

TEST_CASE("Tree cooling checks actual width endpoint proximity and conservative separation",
          "[TreeSupportReceiver][TreeFoundation][TreeCoolingDomain]")
{
    const int contact = GENERATE(0, 1, 2, 3, 4, 5);
    TreeFoundationFixture fixture;
    fixture.add_layer(0.4);
    SupportLayer& current = fixture.add_layer(0.6); // Centreline (1,6) -> (11,6), width 0.44.
    auto& domain = current.tree_receiver_metadata->cooling_domain;
    domain.complete = true;
    switch (contact) {
    case 0: domain.regions.push_back(cooling_rectangle(4., 5.9, 8., 6.1)); break; // Direct crossing.
    case 1: domain.regions.push_back(cooling_rectangle(4., 6., 8., 7.)); break;   // Centreline touches boundary.
    case 2: domain.regions.push_back(cooling_rectangle(4., 6.1, 8., 7.)); break;  // Only bead width crosses.
    case 3: domain.regions.push_back(cooling_rectangle(4., 6.5, 8., 7.)); break;  // Width is clear, safety band is not.
    case 4: domain.regions.push_back(cooling_rectangle(11.1, 5.9, 11.3, 6.1)); break; // Beyond the terminal point.
    case 5: domain.regions.push_back(cooling_rectangle(4., 8., 8., 9.)); break; // Substantial verified separation.
    }
    // No producer Cooling flag is supplied: complete domain evidence must
    // independently catch a root swept footprint that reaches another zone.
    fixture.finalize();
    const auto& descriptor = cooling_descriptor(current);
    CHECK(descriptor.cooling_status == (contact == 5 ? TreeReceiverCoolingStatus::Clear : TreeReceiverCoolingStatus::Intersects));
    CHECK(effectively_cooling(descriptor) == (contact != 5));
    CHECK(FlushReceiver::evaluate_tree_support_foundation(*fixture.object, current, 0) ==
          (contact == 5 ? Result::Supported : Result::UnsupportedGeometry));
}

TEST_CASE("Tree cooling preserves a sufficiently large hole and rejects paths leaving it",
          "[TreeSupportReceiver][TreeFoundation][TreeCoolingDomain]")
{
    const bool crosses_hole_edge = GENERATE(false, true);
    TreeFoundationFixture fixture;
    fixture.add_layer(0.4);
    SupportLayer& current = fixture.add_layer(0.6);
    auto* path = dynamic_cast<ExtrusionPath*>(current.support_fills.entities.front());
    REQUIRE(path != nullptr);
    path->polyline = Polyline(Points{Point::new_scale(crosses_hole_edge ? 1.8 : 4., 6.), Point::new_scale(8., 6.)});
    auto ring = cooling_rectangle(-10., -10., 22., 22.);
    auto hole = cooling_rectangle(2., 2., 10., 10.).contour;
    hole.make_clockwise();
    ring.holes.push_back(std::move(hole));
    current.tree_receiver_metadata->cooling_domain.complete = true;
    current.tree_receiver_metadata->cooling_domain.regions.push_back(std::move(ring));
    current.tree_receiver_metadata->generated_entities.front().generation_rejections = TreeReceiverRejection::CoolingObligation;
    fixture.finalize();
    const auto& descriptor = cooling_descriptor(current);
    CHECK(descriptor.cooling_status == (crosses_hole_edge ? TreeReceiverCoolingStatus::Intersects : TreeReceiverCoolingStatus::Clear));
    CHECK(FlushReceiver::evaluate_tree_support_foundation(*fixture.object, current, 0) ==
          (crosses_hole_edge ? Result::UnsupportedGeometry : Result::Supported));
}

TEST_CASE("Tree cooling broad phase retains exact edge point and hole contact",
          "[TreeSupportReceiver][TreeFoundation][TreeCoolingDomain][TreeCoolingBroadPhase]")
{
    const int contact = GENERATE(0, 1, 2, 3); // edge, point, hole edge, separated hole.
    ExtrusionPath path(erSupportMaterial, 0.1, 1.f, 0.2f);
    path.polyline = Polyline(Points{Point::new_scale(0., 0.), Point::new_scale(10., 0.)});
    // This fixture's envelope reaches 0.5 + 1 + 0.01 mm plus two integer units.
    const coord_t edge = coord_t(std::llround(scale_(1.51))) + 2;
    auto scaled_rectangle = [](coord_t xmin, coord_t ymin, coord_t xmax, coord_t ymax) {
        return ExPolygon(Polygon(Points{Point(xmin, ymin), Point(xmax, ymin),
            Point(xmax, ymax), Point(xmin, ymax)}));
    };
    TreeReceiverCoolingDomain domain;
    domain.complete = true;
    if (contact < 2) {
        const coord_t xmin = contact == 1 ? coord_t(scale_(10.)) + edge : coord_t(scale_(2.));
        domain.regions.push_back(scaled_rectangle(xmin, edge, coord_t(scale_(14.)), coord_t(scale_(4.))));
    } else {
        auto region = cooling_rectangle(-20., -20., 20., 20.);
        auto hole = scaled_rectangle(coord_t(scale_(-5.)), coord_t(scale_(-5.)),
                                      coord_t(scale_(15.)), edge + (contact == 3 ? 1 : 0)).contour;
        hole.make_clockwise();
        region.holes.push_back(std::move(hole));
        domain.regions.push_back(std::move(region));
    }
    CHECK(FlushReceiver::prove_tree_receiver_cooling(domain, {&path}, 1.) ==
          (contact == 3 ? TreeReceiverCoolingStatus::Clear : TreeReceiverCoolingStatus::Intersects));
}

TEST_CASE("Tree cooling validates distant evidence before authorizing clearance",
          "[TreeSupportReceiver][TreeFoundation][TreeCoolingDomain][TreeCoolingBroadPhase]")
{
    const int fault = GENERATE(0, 1, 2, 3, 4); // valid, leaf, envelope, domain, zero motion.
    auto path = tree_path();
    path.polyline = Polyline(Points{Point::new_scale(100., 100.), Point::new_scale(110., 100.)});
    TreeReceiverCoolingDomain domain;
    domain.complete = true;
    domain.regions.push_back(cooling_rectangle(0., 0., 12., 12.));
    if (fault == 1) path.width = 0.f;
    if (fault == 2) {
        // Both points pass the source fence, but the full-width envelope does not.
        const coord_t x = std::numeric_limits<coord_t>::max() / 4 - 10;
        path.polyline = Polyline(Points{Point(x, coord_t(0)), Point(x, coord_t(scale_(1.)))});
    }
    if (fault == 3) domain.complete = false;
    if (fault == 4) path.polyline.points.back() = path.polyline.points.front();
    CHECK(FlushReceiver::prove_tree_receiver_cooling(domain, {&path}, 1.) ==
          (fault == 0 ? TreeReceiverCoolingStatus::Clear : TreeReceiverCoolingStatus::Unproven));
}

TEST_CASE("Tree cooling bounds retain every currently accepted hole vertex",
          "[TreeSupportReceiver][TreeFoundation][TreeCoolingDomain][TreeCoolingBroadPhase]")
{
    // The current validator checks the first hole point, not full containment.
    // Preserve its nonzero-fill clipping behavior without shrinking this input.
    auto region = cooling_rectangle(0., 0., 10., 10.);
    region.holes.emplace_back(Points{Point::new_scale(2., 2.), Point::new_scale(2., 20.),
        Point::new_scale(3., 20.), Point::new_scale(3., 2.)});
    REQUIRE(region.is_valid());
    REQUIRE(region.area() > 0.);
    REQUIRE(Slic3r::contains(region.contour, region.holes.front().points.front(), false));
    auto path = tree_path();
    path.polyline = Polyline(Points{Point::new_scale(2.25, 17.), Point::new_scale(2.75, 18.)});
    TreeReceiverCoolingDomain domain;
    domain.complete = true;
    domain.regions.push_back(std::move(region));
    CHECK(FlushReceiver::prove_tree_receiver_cooling(domain, {&path}, 1.) == TreeReceiverCoolingStatus::Intersects);
}


TEST_CASE("One cooling leaf protects its entire existing tree group",
          "[TreeSupportReceiver][TreeFoundation][TreeCoolingDomain]")
{
    TreeFoundationFixture fixture;
    fixture.add_layer(0.4);
    SupportLayer& current = fixture.add_layer(0.6);
    auto& metadata = *current.tree_receiver_metadata;
    TreeReceiverGeneratedEntity producer = metadata.generated_entities.front();
    ExtrusionEntityCollection whole;
    whole.append(tree_path()); // Clear first leaf; first-point-only tests would miss the second.
    auto touching = tree_path();
    touching.polyline = Polyline(Points{Point::new_scale(1., 1.5), Point::new_scale(11., 1.5)});
    whole.append(touching);
    current.support_fills.remove(0);
    current.support_fills.append(whole);
    producer.entity = current.support_fills.entities.front();
    metadata.generated_entities.assign(1, producer);
    metadata.cooling_domain.complete = true;
    metadata.cooling_domain.regions.push_back(cooling_rectangle(0., 0., 12., 2.));
    const auto* original = current.support_fills.entities.front();
    const double volume = original->total_volume();
    const auto fingerprint = FlushReceiver::tree_support_entity_fingerprint(*original);
    fixture.finalize();
    const auto& descriptor = cooling_descriptor(current);
    CHECK(descriptor.cooling_status == TreeReceiverCoolingStatus::Intersects);
    CHECK_FALSE(descriptor.detachable);
    CHECK(FlushReceiver::evaluate_tree_support_foundation(*fixture.object, current, 0) == Result::UnsupportedGeometry);
    CHECK(current.support_fills.entities.front() == original);
    CHECK(original->total_volume() == Approx(volume));
    CHECK(FlushReceiver::tree_support_entity_fingerprint(*original) == fingerprint);
    REQUIRE(dynamic_cast<const ExtrusionEntityCollection*>(original) != nullptr);
    CHECK(dynamic_cast<const ExtrusionEntityCollection*>(original)->size() == 2);
}

TEST_CASE("Clear regional cooling cannot erase other tree obligations or direct path protection",
          "[TreeSupportReceiver][TreeFoundation][TreeCoolingDomain]")
{
    const int obligation = GENERATE(0, 1, 2);
    TreeFoundationFixture fixture;
    fixture.add_layer(0.4);
    SupportLayer& current = fixture.add_layer(0.6);
    auto& metadata = *current.tree_receiver_metadata;
    auto& record = metadata.generated_entities.front();
    record.generation_rejections = TreeReceiverRejection::CoolingObligation;
    metadata.cooling_domain.complete = true;
    metadata.cooling_domain.regions.push_back(cooling_rectangle(0., 0., 12., 1.));
    if (obligation == 0) record.generation_rejections |= TreeReceiverRejection::StructuralObligation;
    if (obligation == 1) {
        record.generation_rejections |= TreeReceiverRejection::OrderedDependency;
        record.dependency = TreeReceiverDependency::OrderedAncestor;
    }
    if (obligation == 2)
        dynamic_cast<ExtrusionPath*>(current.support_fills.entities.front())->overhang_degree = 10.;
    fixture.finalize();
    const auto& descriptor = cooling_descriptor(current);
    if (obligation < 2) {
        CHECK(descriptor.cooling_status == TreeReceiverCoolingStatus::Clear);
        CHECK_FALSE(effectively_cooling(descriptor));
        CHECK(tree_receiver_has_rejection(tree_receiver_effective_rejections(descriptor),
              obligation == 0 ? TreeReceiverRejection::StructuralObligation : TreeReceiverRejection::OrderedDependency));
    }
    if (obligation < 2) CHECK_FALSE(descriptor.detachable);
    CHECK(FlushReceiver::evaluate_tree_support_foundation(*fixture.object, current, 0) == Result::UnsupportedGeometry);
}

TEST_CASE("Cooling-clear tree interiors keep all normal same-island wall predecessors",
          "[TreeSupportReceiver][TreeFoundation][TreeCoolingDomain][TreePredecessors]")
{
    TreeFoundationFixture fixture;
    fixture.add_layer(0.4);
    SupportLayer& current = fixture.add_layer(0.6);
    auto& metadata = *current.tree_receiver_metadata;
    metadata.generated_entities.front().generation_rejections = TreeReceiverRejection::CoolingObligation;
    metadata.generated_entities.front().dependency = TreeReceiverDependency::SameLayerPredecessor;
    fixture.add_shell(current);
    // The perimeter is near the cooled edge; borrowing the clear interior does
    // not borrow or suppress that native shell or its normal completion duty.
    metadata.generated_entities.back().generation_rejections = TreeReceiverRejection::CoolingObligation;
    metadata.cooling_domain.complete = true;
    metadata.cooling_domain.regions.push_back(cooling_rectangle(0., 0., 12., 0.5));
    fixture.finalize();
    const auto& descriptor = cooling_descriptor(current);
    REQUIRE(descriptor.cooling_status == TreeReceiverCoolingStatus::Clear);
    REQUIRE(descriptor.predecessors.size() == 1);
    CHECK(FlushReceiver::validate_tree_receiver_predecessors(current, 0, descriptor.source_generation));
    CHECK(FlushReceiver::evaluate_tree_support_foundation(*fixture.object, current, 0) == Result::Supported);
    SECTION("source binding remains mandatory") {
        current.support_fills.set_support_flush_source(descriptor.predecessors.front().root_index,
            descriptor.predecessors.front().root_index + 1, SupportFlushPathSource::Unknown);
    }
    SECTION("a missing predecessor cannot be replaced by cooling clearance") {
        metadata.descriptors.front().predecessors.clear();
    }
    CHECK_FALSE(FlushReceiver::validate_tree_receiver_predecessors(current, 0, descriptor.source_generation));
    CHECK(FlushReceiver::evaluate_tree_support_foundation(*fixture.object, current, 0) == Result::UnsupportedGeometry);
}
