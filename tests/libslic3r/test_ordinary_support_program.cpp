#include <catch2/catch.hpp>

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/FDM/FlushReceiver/Program.hpp"
#include "libslic3r/FDM/FlushReceiver/Motion.hpp"
#include "libslic3r/FDM/FlushReceiver/Support.hpp"
#include "libslic3r/FDM/FlushReceiver/Plan.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/support_new/SupportCommon.hpp"

#include <algorithm>
#include <memory>
#include <set>

using namespace Slic3r;
using namespace Slic3r::FlushReceiver;

namespace {

Polygon rectangle(double x1, double y1, double x2, double y2)
{
    return Polygon(Points{Point::new_scale(x1, y1), Point::new_scale(x2, y1),
        Point::new_scale(x2, y2), Point::new_scale(x1, y2)});
}

ExtrusionPath simple_path(ExtrusionRole role = erSupportMaterial)
{
    ExtrusionPath path(role, .08, .44f, .2f);
    path.polyline = Polyline(Points{Point::new_scale(1., 1.), Point::new_scale(9., 1.)});
    return path;
}

ExtrusionPath* first_leaf(ExtrusionEntity& root)
{
    if (auto* path = dynamic_cast<ExtrusionPath*>(&root)) return path;
    if (auto* multi = dynamic_cast<ExtrusionMultiPath*>(&root)) return multi->paths.empty() ? nullptr : &multi->paths.front();
    if (auto* loop = dynamic_cast<ExtrusionLoop*>(&root)) return loop->paths.empty() ? nullptr : &loop->paths.front();
    if (auto* group = dynamic_cast<ExtrusionEntityCollection*>(&root))
        for (auto* child : group->entities)
            if (child != nullptr)
                if (auto* path = first_leaf(*child)) return path;
    return nullptr;
}

bool has_ordered_root(const ExtrusionEntity& root)
{
    const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&root);
    if (collection == nullptr) return false;
    if (collection->no_sort) return true;
    return std::any_of(collection->entities.begin(), collection->entities.end(), [](const auto* child) {
        return child != nullptr && has_ordered_root(*child);
    });
}

std::vector<std::vector<std::pair<SupportFlushPathSource, std::uint64_t>>> geometry(const PrintObject& object)
{
    std::vector<std::vector<std::pair<SupportFlushPathSource, std::uint64_t>>> result;
    for (const auto* layer : object.support_layers()) {
        result.emplace_back();
        for (std::size_t i = 0; i < layer->support_fills.size(); ++i)
            result.back().emplace_back(layer->support_fills.support_flush_source(i),
                support_receiver_entity_fingerprint(*layer->support_fills.entities[i]));
    }
    return result;
}

// Real active ordinary toolpath generation from controlled source polygons.
// This tests producer membership and native modulation without depending on an
// overhang detector deciding which special contact/base overlap should exist.
struct OrdinaryFixture {
    Model model;
    Print print;
    PrintObject* object = nullptr;
    PrintObject* peer = nullptr;
    SupportLayerPtrs output;
    std::vector<std::unique_ptr<SupportGeneratorLayer>> storage;
    SupportGeneratorLayersPtr raft, bottom, top, base, interface, base_interface;

    explicit OrdinaryFixture(const char* pattern = "hollow", int walls = 0, bool with_peer = false, int copies = 1)
    {
        DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
        config.set_num_filaments(2);
        config.set_deserialize_strict("filament_diameter", "1.75,1.75");
        config.set_deserialize_strict("filament_type", "PLA;PLA");
        config.set_deserialize_strict("filament_soluble", "0,0");
        config.set_deserialize_strict("filament_is_support", "0,0");
        config.set_deserialize_strict({{"filament_map", "1,1"}, {"filament_map_2", "0,0"}, {"filament_map_mode", "Manual"},
            {"prime_tower_toolchange_at_start", true}, {"enable_prime_tower", false}, {"layer_height", .2}, {"initial_layer_print_height", .2},
            {"enable_support", true}, {"support_type", "normal(auto)"}, {"support_style", "grid"},
            {"support_interface_top_layers", 2}, {"support_interface_bottom_layers", 2},
            {"support_filament", 0}, {"support_interface_filament", 0}, {"support_interface_loop_pattern", false},
            {"support_base_pattern", pattern}, {"tree_support_wall_count", walls}, {"seam_gap", "0"},
            {"enable_arc_fitting", false}});
        auto* item = model.add_object();
        item->add_volume(make_cube(20., 20., 3.))->config.set_key_value("extruder", new ConfigOptionInt(1));
        item->add_instance();
        for (int i = 1; i < copies; ++i) item->add_instance()->set_offset(Vec3d(30. * i, 0., 0.));
        if (with_peer) {
            auto* other = model.add_object();
            other->add_volume(make_cube(10., 10., 3.))->config.set_key_value("extruder", new ConfigOptionInt(1));
            other->add_instance()->set_offset(Vec3d(80., 0., 0.));
        }
        // Exercise the real evidence producer on a two-material plate.
        auto* second_material = model.add_object();
        second_material->add_volume(make_cube(5., 5., 3.))->config.set_key_value("extruder", new ConfigOptionInt(2));
        second_material->add_instance()->set_offset(Vec3d(120., 0., 0.));
        print.apply(model, config);
        print.set_status_silent();
        object = print.get_object(std::size_t(0));
        object->slice();
        if (with_peer) peer = print.get_object(std::size_t(1));
    }

    SupportGeneratorLayer& source(SupportGeneratorLayersPtr& bucket, SupporLayerType type,
        double z, double height, Polygons polygons)
    {
        auto layer = std::make_unique<SupportGeneratorLayer>();
        layer->layer_type = type;
        layer->print_z = z;
        layer->height = height;
        layer->bottom_z = z - height;
        layer->polygons = std::move(polygons);
        bucket.push_back(layer.get());
        storage.push_back(std::move(layer));
        return *bucket.back();
    }

    SupportLayer& event(double z, double height = .2)
    {
        const auto i = output.size();
        output.push_back(object->add_support_layer(i, i, height, z));
        return *output.back();
    }

    void generate(bool with_guard = false, bool with_hole = false)
    {
        Polygons region{rectangle(0., 0., 12., 12.), rectangle(20., 0., 24., 5.)};
        if (with_hole) {
            auto hole = rectangle(3., 3., 6., 6.);
            hole.reverse();
            region.push_back(std::move(hole));
        }
        for (double z : {.2, .4, .6}) {
            event(z);
            source(base, sltBase, z, .2, region);
        }
        if (with_guard)
            source(interface, sltTopInterface, .6, .2, {rectangle(30., 0., 35., 5.)});
        SupportParameters parameters(*object);
        generate_support_toolpaths(*object, output, object->config(), parameters, object->slicing_parameters(),
            raft, bottom, top, base, interface, base_interface);
    }

    void simplify_and_capture()
    {
        for (auto* layer : output) layer->simplify_support_extrusion_path();
        REQUIRE(capture_native_ordinary_support_programs(*object));
    }

    const OrdinarySupportProgram& program() const
    {
        const auto* result = ordinary_support_program(*output.back(), 1);
        REQUIRE(result != nullptr);
        return *result;
    }
};

} // namespace

TEST_CASE("Ordinary native shell cohorts retain all islands holes and native root order",
          "[OrdinarySupportProgram][OrdinarySupportProgramNative]")
{
    const bool filled = GENERATE(false, true);
    OrdinaryFixture fixture(filled ? "rectilinear" : "hollow", filled ? 1 : 0);
    fixture.generate(true, true);
    for (auto* layer : fixture.output) layer->simplify_support_extrusion_path();
    const auto original = geometry(*fixture.object);
    const double volume = fixture.output.back()->support_fills.total_volume();
    REQUIRE(capture_native_ordinary_support_programs(*fixture.object));
    CHECK(geometry(*fixture.object) == original);
    CHECK(fixture.output.back()->support_fills.total_volume() == Approx(volume));
    CHECK(fixture.output.front()->ordinary_receiver_metadata == nullptr); // FirstLayerFlange stays outside.
    const auto collected = collect_ordinary_support_receiver_programs(*fixture.object, *fixture.output.back());
    REQUIRE(collected.size() == 2); // Two independent body islands, excluding the interface.
    std::set<std::size_t> indices;
    double member_volume = 0.;
    std::size_t ordered = 0;
    for (std::size_t index = 0; index < collected.size(); ++index) {
        const auto& program = *collected[index];
        CHECK(program.program_id == index + 1);
        REQUIRE_FALSE(program.members.empty());
        REQUIRE(validate_ordinary_support_program(*fixture.object, *fixture.output.back(), program.program_id,
            program.source_generation, program.geometry_fingerprint));
        for (const auto& member : program.members) {
            REQUIRE(indices.insert(member.root_index).second);
            CHECK(member.source == SupportFlushPathSource::BodyShell);
            CHECK(member.entity == fixture.output.back()->support_fills.entities[member.root_index]);
            CHECK(member.geometry_fingerprint == support_receiver_entity_fingerprint(*member.entity));
            CHECK(member.geometry_fingerprint == tree_support_entity_fingerprint(*member.entity));
            ReceiverRootMetrics metrics;
            REQUIRE(measure_receiver_root(*member.entity, 0., metrics));
            CHECK(metrics.nominal_mm3 == Approx(member.entity->total_volume()));
            CHECK(metrics.e_quantization_steps > 0);
            member_volume += metrics.nominal_mm3;
            if (has_ordered_root(*member.entity)) ++ordered;
            Polylines paths;
            member.entity->collect_polylines(paths);
            for (const auto& path : paths)
                for (const auto& point : path.points)
                    CHECK((point.x() < scale_(16.)) == (index == 0));
        }
        CHECK(std::is_sorted(program.members.begin(), program.members.end(), [](const auto& a, const auto& b) {
            return a.root_index < b.root_index;
        }));
    }
    for (std::size_t index = 0; index < fixture.output.back()->support_fills.size(); ++index)
        CHECK((indices.count(index) == 1) ==
            (fixture.output.back()->support_fills.support_flush_source(index) == SupportFlushPathSource::BodyShell));
    CHECK(member_volume > 0.);
    CHECK(member_volume < volume); // The existing interface guard was not stolen.
    if (!filled) CHECK(ordered > 0); // Automatic hollow walls retain native no_sort groups.
    CHECK_FALSE(capture_native_ordinary_support_programs(*fixture.object));
    CHECK(geometry(*fixture.object) == original);
}

TEST_CASE("Ordinary program validation detects source program guard and other event mutation",
          "[OrdinarySupportProgram][OrdinarySupportProgramIdentity]")
{
    const int damage = GENERATE(0, 1, 2, 3, 4, 5, 6, 7, 8);
    INFO("damage=" << damage);
    OrdinaryFixture fixture;
    fixture.generate(true);
    fixture.simplify_and_capture();
    auto& layer = *fixture.output.back();
    const auto generation = fixture.program().source_generation;
    const auto fingerprint = fixture.program().geometry_fingerprint;
    if (damage == 0) {
        auto* root = layer.support_fills.entities[fixture.program().members.front().root_index];
        root->reverse();
    } else if (damage == 1)
        layer.support_fills.set_support_flush_source(fixture.program().members.front().root_index,
            fixture.program().members.front().root_index + 1, SupportFlushPathSource::Unknown);
    else if (damage == 2) std::swap(layer.support_fills.entities.front(), layer.support_fills.entities.back());
    else if (damage == 3) layer.ordinary_receiver_metadata->programs.front().members.pop_back();
    else if (damage == 4) layer.ordinary_receiver_metadata->producer_roots.pop_back();
    else if (damage == 5) {
        ExtrusionPath* guard = nullptr;
        for (std::size_t i = 0; i < layer.support_fills.size(); ++i)
            if (layer.support_fills.support_flush_source(i) == SupportFlushPathSource::Interface) {
                guard = first_leaf(*layer.support_fills.entities[i]);
                if (guard != nullptr) break;
            }
        REQUIRE(guard != nullptr);
        guard->width += .01f;
    } else if (damage == 6) fixture.output.front()->support_fills.reverse();
    else if (damage == 7) layer.print_z += .01;
    else {
        const auto* independent = ordinary_support_program(layer, 2);
        REQUIRE(independent != nullptr);
        auto* path = first_leaf(*layer.support_fills.entities[independent->members.front().root_index]);
        REQUIRE(path != nullptr);
        path->width += .01f; // Physical source damage breaks the whole snapshot.
    }
    CHECK_FALSE(validate_ordinary_support_program(*fixture.object, layer, 1, generation, fingerprint));
    const auto remaining = collect_ordinary_support_receiver_programs(*fixture.object, layer);
    if (damage == 3) {
        REQUIRE(remaining.size() == 1); // Only the derived recipe was damaged.
        CHECK(remaining.front()->program_id == 2);
        CHECK(validate_ordinary_support_program(*fixture.object, layer, remaining.front()->program_id,
            remaining.front()->source_generation, remaining.front()->geometry_fingerprint));
    } else {
        CHECK(remaining.empty());
    }
    CHECK_FALSE(capture_native_ordinary_support_programs(*fixture.object));
}

TEST_CASE("BodyShell tags restored from cache never mint ordinary program provenance",
          "[OrdinarySupportProgram][OrdinarySupportProgramCache]")
{
    OrdinaryFixture fixture;
    fixture.generate();
    const auto original = geometry(*fixture.object);
    for (auto* layer : fixture.output) layer->ordinary_receiver_metadata.reset();
    REQUIRE(fixture.output.back()->support_fills.has_support_flush_source(SupportFlushPathSource::BodyShell));
    CHECK_FALSE(capture_native_ordinary_support_programs(*fixture.object));
    CHECK(collect_ordinary_support_receiver_programs(*fixture.object, *fixture.output.back()).empty());
    CHECK(geometry(*fixture.object) == original);
}

TEST_CASE("Ordinary cohorts do not convert pure infill first layers or contact contamination into shells",
          "[OrdinarySupportProgram][OrdinarySupportProgramSource]")
{
    const bool contaminated = GENERATE(false, true);
    OrdinaryFixture fixture("rectilinear", contaminated ? 1 : 0);
    if (!contaminated) fixture.generate();
    else {
        fixture.event(.2);
        fixture.source(fixture.base, sltBase, .2, .2, {rectangle(0., 0., 12., 12.)});
        fixture.event(.4);
        auto& mixed = fixture.source(fixture.base, sltBase, .4, .2, {rectangle(0., 0., 12., 12.)});
        mixed.flush_source_mixed = true;
        SupportParameters parameters(*fixture.object);
        generate_support_toolpaths(*fixture.object, fixture.output, fixture.object->config(), parameters, fixture.object->slicing_parameters(),
            fixture.raft, fixture.bottom, fixture.top, fixture.base, fixture.interface, fixture.base_interface);
    }
    // Capturing dependency provenance does not promote these roots to shells.
    REQUIRE(capture_native_ordinary_support_programs(*fixture.object));
    CHECK(collect_ordinary_support_receiver_programs(*fixture.object, *fixture.output.back()).empty());
    const auto* dependencies = ordinary_support_dependencies(*fixture.object, *fixture.output.back());
    REQUIRE(dependencies != nullptr);
    CHECK(dependencies->region_scoped == !contaminated);
    if (contaminated) CHECK(fixture.output.back()->support_fills.has_support_flush_source(SupportFlushPathSource::Mixed));
    else CHECK(fixture.output.back()->support_fills.has_support_flush_source(SupportFlushPathSource::BodyInfill));
}

TEST_CASE("Ordinary native programs distinguish shared source ownership from physical instances",
          "[OrdinarySupportProgram][OrdinarySupportProgramSharing]")
{
    OrdinaryFixture fixture("hollow", 0, true, 2);
    fixture.generate();
    fixture.simplify_and_capture();
    REQUIRE(fixture.object->instances().size() == 2);
    REQUIRE(fixture.peer != nullptr);
    const auto& program = fixture.program();
    const auto& layer = *fixture.output.back();
    CHECK_FALSE(validate_ordinary_support_program(*fixture.peer, layer, 1,
        program.source_generation, program.geometry_fingerprint));
    fixture.peer->set_shared_object(fixture.object);
    fixture.peer->copy_layers_from_shared_object();
    REQUIRE(fixture.peer->support_layers().back() == &layer);
    CHECK(validate_ordinary_support_program(*fixture.peer, layer, 1,
        program.source_generation, program.geometry_fingerprint));
    CHECK_FALSE(capture_native_ordinary_support_programs(*fixture.peer));
    fixture.peer->support_layers().pop_back();
    CHECK_FALSE(validate_ordinary_support_program(*fixture.peer, layer, 1,
        program.source_generation, program.geometry_fingerprint));
    CHECK(validate_ordinary_support_program(*fixture.object, layer, 1,
        program.source_generation, program.geometry_fingerprint));
}

TEST_CASE("Ordinary native programs retain real post-modulation MultiPath geometry and flow",
          "[OrdinarySupportProgram][OrdinarySupportProgramModulation]")
{
    OrdinaryFixture fixture("hollow", 1); // One native open contour avoids automatic double walls.
    fixture.event(.2);
    fixture.source(fixture.base, sltBase, .2, .2, {rectangle(0., 0., 12., 12.)});
    fixture.event(.4, .1);
    fixture.source(fixture.top, sltTopContact, .4, .1, {rectangle(0., 0., 6., 12.)});
    fixture.event(.6, .3);
    fixture.source(fixture.base, sltBase, .6, .3, {rectangle(0., 0., 12., 12.)});
    SupportParameters parameters(*fixture.object);
    generate_support_toolpaths(*fixture.object, fixture.output, fixture.object->config(), parameters, fixture.object->slicing_parameters(),
        fixture.raft, fixture.bottom, fixture.top, fixture.base, fixture.interface, fixture.base_interface);
    const auto before = geometry(*fixture.object);
    REQUIRE(capture_native_ordinary_support_programs(*fixture.object));
    const auto& program = fixture.program();
    bool modulated = false;
    for (const auto& member : program.members)
        if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(member.entity)) {
            REQUIRE(multi->paths.size() > 1);
            std::set<float> heights;
            for (const auto& path : multi->paths) heights.insert(path.height);
            if (heights.size() > 1) modulated = true;
        }
    REQUIRE(modulated);
    CHECK(validate_ordinary_support_program(*fixture.object, *fixture.output.back(), 1,
        program.source_generation, program.geometry_fingerprint));
    CHECK(geometry(*fixture.object) == before);
}

TEST_CASE("Shared source identity preserves established tree encoding and complete native type distinctions",
          "[OrdinarySupportProgram][SupportReceiverSourceIdentity]")
{
    auto path = simple_path();
    const auto compare = [](const ExtrusionEntity& root) {
        const auto fingerprint = support_receiver_entity_fingerprint(root);
        REQUIRE(fingerprint != 0);
        CHECK(tree_support_entity_fingerprint(root) == fingerprint);
        return fingerprint;
    };
    const auto path_id = compare(path);
    ExtrusionMultiPath multi(ExtrusionPaths{path});
    const auto multi_id = compare(multi);
    auto ring = path;
    ring.polyline.points = {Point::new_scale(1., 1.), Point::new_scale(9., 1.), Point::new_scale(9., 9.),
        Point::new_scale(1., 9.), Point::new_scale(1., 1.)};
    ExtrusionLoop loop(ring);
    const auto loop_id = compare(loop);
    ExtrusionEntityCollection group;
    group.no_sort = true;
    group.append(path);
    const auto group_id = compare(group);
    CHECK((std::set<std::uint64_t>{path_id, multi_id, loop_id, group_id}.size() == 4));
    auto malformed = path;
    malformed.mm3_per_mm = 0.;
    CHECK(support_receiver_entity_fingerprint(malformed) == 0);
    CHECK(tree_support_entity_fingerprint(malformed) == 0);
}

TEST_CASE("Mixed contact-only producer buckets retain local ordinary dependencies", "[OrdinarySupportProgram][MixedLocalGuard]")
{
    const unsigned proof = GENERATE(0u, 1u, 2u);
    OrdinaryFixture fixture("rectilinear", 0);
    for (double z : {.2, .4, .6}) {
        fixture.event(z);
        fixture.source(fixture.base, sltBase, z, .2, {rectangle(0., 0., 12., 12.), rectangle(20., 0., 32., 12.)});
    }
    fixture.source(fixture.bottom, sltBottomContact, .6, .2, {rectangle(0., 0., 2., 12.)});
    fixture.source(fixture.interface, sltTopInterface, .6, .2, {rectangle(3., 0., 5., 12.)});
    SupportParameters parameters(*fixture.object);
    generate_support_toolpaths(*fixture.object, fixture.output, fixture.object->config(), parameters, fixture.object->slicing_parameters(),
        fixture.raft, fixture.bottom, fixture.top, fixture.base, fixture.interface, fixture.base_interface);
    if (proof == 1)
        for (auto& domain : fixture.output.back()->ordinary_receiver_metadata->dependency_domains)
            domain.interface_only = false;
    fixture.simplify_and_capture();
    const auto& layer = *fixture.output.back();
    REQUIRE(layer.support_fills.has_support_flush_source(SupportFlushPathSource::Mixed));
    const auto* dependencies = ordinary_support_dependencies(*fixture.object, layer);
    REQUIRE(dependencies != nullptr);
    CHECK(dependencies->region_scoped == (proof != 1));
    CHECK((dependencies->components.size() > 1) == (proof != 1));
    if (proof == 2) {
        auto changed = std::make_shared<std::vector<NativeSupportDependencyDomain>>(
            *layer.ordinary_receiver_metadata->frozen_dependency_domains);
        for (auto& domain : *changed) domain.interface_only = false;
        layer.ordinary_receiver_metadata->frozen_dependency_domains = changed;
        CHECK(ordinary_support_dependencies(*fixture.object, layer) == nullptr);
    }
}

TEST_CASE("Ordinary partial foundation preserves atomic and missing-foundation exclusions", "[OrdinarySupportProgram][PartialFoundationGuards]")
{
    const int mode = GENERATE(0, 1, 2, 3, 4, 5);
    OrdinaryFixture fixture("rectilinear", 0);
    auto& lower = fixture.event(.2);
    lower.support_islands = {ExPolygon(rectangle(2., 0., 8., 12.))};
    auto path = simple_path();
    path.polyline = Polyline(Points{Point::new_scale(0., 6.), Point::new_scale(10., 6.)});
    lower.support_fills.append(path);
    auto& current = fixture.event(.4);
    if (mode == 1) path.polyline.points.push_back(path.first_point());
    if (mode == 2) path.set_reverse();
    if (mode == 3) lower.support_islands.clear();
    if (mode == 4) current.support_fills.no_sort = true;
    if (mode == 5) current.print_z = .5;
    const auto parts = support_foundation_intervals(path, current, *fixture.object, .4);
    if (mode != 0) { CHECK(parts.empty()); return; }
    REQUIRE_FALSE(parts.empty());
    double length = 0.;
    for (const auto& part : parts) {
        CHECK(part.begin_mm3 > 0.);
        CHECK(part.end_mm3 < path.total_volume());
        auto output = receiver_source_interval(path, part.begin_mm3, part.end_mm3, true);
        REQUIRE(output);
        CHECK(evaluate_support_foundation(*output, current, *fixture.object, .4) == FoundationResult::Supported);
        length += part.end_mm3 - part.begin_mm3;
    }
    CHECK(length > .2);
    ExtrusionEntityCollection ordered;
    ordered.no_sort = true; ordered.append(path);
    CHECK(support_foundation_intervals(ordered, current, *fixture.object, .4).empty());
}

TEST_CASE("Disjoint support interval complements conserve native motion", "[OrdinarySupportProgram][PartialFoundationComplement]")
{
    auto source = simple_path();
    const double v = source.total_volume();
    const std::vector<std::pair<double, double>> claims{{v * .1, v * .3}, {v * .6, v * .8}};
    auto normal = receiver_source_complement(source, claims, true);
    REQUIRE(normal);
    double sum = normal->total_volume();
    for (const auto& claim : claims) {
        auto part = receiver_source_interval(source, claim.first, claim.second, true);
        REQUIRE(part); sum += part->total_volume();
    }
    CHECK(sum == Approx(v).margin(1e-6));
    CHECK_FALSE(receiver_source_complement(source, {{0., v}}, true));
    CHECK_THROWS_AS(receiver_source_complement(source, {{v*.2,v*.6},{v*.5,v*.8}}, true), std::logic_error);
    CHECK_THROWS_AS(receiver_source_complement(source, {{-1.,v*.5}}, true), std::logic_error);
}

TEST_CASE("Partial ordinary arc foundation preserves fitted motion and its complement", "[OrdinarySupportProgram][PartialFoundationArc]")
{
    OrdinaryFixture fixture("rectilinear", 0);
    auto& lower = fixture.event(.2);
    lower.support_islands = {ExPolygon(rectangle(2., 2., 12., 12.))};
    auto path = simple_path();
    path.polyline = Polyline({Point::new_scale(10., 0.), Point::new_scale(0., 10.)});
    path.polyline.fitting_result = {{0, 1, EMovePathType::Arc_move_ccw,
        ArcSegment(Point(0, 0), scale_(10.), path.first_point(), path.last_point(), ArcDirection::Arc_Dir_CCW)}};
    lower.support_fills.append(path);
    auto& current = fixture.event(.4);
    REQUIRE(receiver_motion_has_arcs(path.polyline));
    const auto intervals = support_foundation_intervals(path, current, *fixture.object, .4);
    REQUIRE_FALSE(intervals.empty());
    double volume = 0.;
    std::vector<std::pair<double,double>> claims;
    for (const auto& interval : intervals) {
        auto part = receiver_source_interval(path, interval.begin_mm3, interval.end_mm3, true);
        REQUIRE(part);
        const auto* arc = dynamic_cast<const ExtrusionPath*>(part.get());
        REQUIRE(arc);
        CHECK(receiver_motion_has_arcs(arc->polyline));
        CHECK(evaluate_support_foundation(*part, current, *fixture.object, .4) == FoundationResult::Supported);
        volume += receiver_motion_volume(*part);
        claims.emplace_back(interval.begin_mm3, interval.end_mm3);
    }
    auto normal = receiver_source_complement(path, claims, true);
    REQUIRE(normal);
    volume += receiver_motion_volume(*normal);
    CHECK(volume == Approx(receiver_motion_volume(path)).margin(1e-5));
}

TEST_CASE("Partial foundation is independent of collinear native vertex density", "[OrdinarySupportProgram][PartialFoundationSampling]")
{
    OrdinaryFixture fixture("rectilinear", 0);
    auto& lower = fixture.event(.2);
    lower.support_islands = {ExPolygon(rectangle(2., 0., 8., 12.))};
    auto path = simple_path();
    path.polyline = Polyline(Points{Point::new_scale(0., 6.), Point::new_scale(10., 6.)});
    lower.support_fills.append(path);
    auto& current = fixture.event(.4);
    const auto sparse = support_foundation_intervals(path, current, *fixture.object, .4);
    REQUIRE_FALSE(sparse.empty());
    path.polyline.points.clear();
    for (int i=0; i<=20; ++i) path.polyline.points.push_back(Point::new_scale(i*.5,6.));
    const auto dense = support_foundation_intervals(path, current, *fixture.object, .4);
    REQUIRE(dense.size() == sparse.size());
    for (std::size_t i=0;i<dense.size();++i) {
        CHECK(dense[i].begin_mm3 == Approx(sparse[i].begin_mm3));
        CHECK(dense[i].end_mm3 == Approx(sparse[i].end_mm3));
    }
}
