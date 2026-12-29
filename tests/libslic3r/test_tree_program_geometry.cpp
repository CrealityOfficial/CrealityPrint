#include <catch2/catch.hpp>

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/FDM/FlushReceiver/Program.hpp"
#include "libslic3r/FDM/FlushReceiver/ProgramInternal.hpp"
#include "libslic3r/FDM/FlushReceiver/Plan.hpp"
#include "libslic3r/FDM/FlushReceiver/Support.hpp"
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
#include <set>
#include <stdexcept>
#include <tuple>

using namespace Slic3r;
using namespace Slic3r::FlushReceiver;

namespace {
ExPolygon rectangle(double x1, double y1, double x2, double y2)
{
    return ExPolygon(Polygon(Points{Point::new_scale(x1,y1), Point::new_scale(x2,y1),
        Point::new_scale(x2,y2), Point::new_scale(x1,y2)}));
}

DynamicPrintConfig program_config(const char* pattern = "rectilinear", int walls = 2)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_filaments(2);
    const std::pair<const char*, const char*> settings[] = {
        {"enable_prime_tower","0"}, {"flush_into_solid_skeleton","0"},
        {"nozzle_diameter","0.4"}, {"filament_diameter","1.75,1.75"},
        {"single_extruder_multi_material","1"}, {"filament_map","1,1"},
        {"filament_map_2","0,0"}, {"filament_map_mode","Manual"},
        {"filament_type","PLA;PLA"}, {"filament_soluble","0,0"}, {"filament_is_support","0,0"},
        {"flush_volumes_matrix","0,80,80,0"}, {"layer_height","0.2"}, {"initial_layer_print_height","0.2"},
        {"enable_support","1"}, {"support_type","tree(auto)"}, {"support_style","tree_strong"},
        {"support_base_pattern","rectilinear"}, {"support_base_pattern_spacing","2"},
        {"tree_support_organic_validate_repair","0"}, {"support_filament","0"},
        {"support_interface_filament","0"}, {"support_interface_top_layers","2"},
        {"support_interface_bottom_layers","2"}, {"support_top_z_distance","0.2"},
        {"support_bottom_z_distance","0.2"}, {"support_threshold_angle","30"},
        {"support_critical_regions_only","0"}, {"independent_support_layer_height","0"},
        {"enable_arc_fitting","0"}, {"raft_layers","0"}, {"brim_type","no_brim"},
        {"skirt_loops","0"}, {"exclude_object","0"}, {"resolution","0.012"},
        {"tree_support_branch_diameter","6"}, {"tree_support_branch_diameter_angle","0"},
        {"tree_hybrid_cross_height","0"}, {"seam_gap","0"}
    };
    for (const auto& entry : settings) {
        INFO("program fixture key=" << entry.first);
        REQUIRE(print_config_def.get(entry.first) != nullptr);
        config.set_deserialize_strict(entry.first,entry.second);
    }
    config.set_deserialize_strict("support_base_pattern_tree",pattern);
    config.set_deserialize_strict("tree_support_wall_count",std::to_string(walls));
    config.set_deserialize_strict("tree_support_wall_count_tree",std::to_string(walls));
    return config;
}

ExtrusionPath line(double x1, double y1, double x2, double y2, float width = .44f)
{
    const Flow flow(width,.2f,.4f);
    ExtrusionPath path(erSupportMaterial,flow.mm3_per_mm(),flow.width(),flow.height());
    path.polyline = Polyline(Points{Point::new_scale(x1,y1),Point::new_scale(x2,y2)});
    return path;
}

ExtrusionPath square(float width = .44f)
{
    auto path = line(2.,2.,10.,2.,width);
    path.polyline.points = {Point::new_scale(2.,2.),Point::new_scale(10.,2.),Point::new_scale(10.,10.),
        Point::new_scale(2.,10.),Point::new_scale(2.,2.)};
    return path;
}

// This fixture intentionally constructs source facts to isolate mathematical
// contracts. The separate native-generator case below prevents these tests
// from masquerading as evidence that the real producer records them correctly.
struct ProgramFixture {
    Model model;
    Print print;
    PrintObject* object = nullptr;
    PrintObject* peer = nullptr;
    SupportMaterialStyle producer_style = smsTreeStrong;
    explicit ProgramFixture(bool seam = false, int wall_count = 2, bool add_peer = false, int copies = 1,
                            const char* style = "tree_strong") {
        auto* item = model.add_object();
        item->add_volume(make_cube(20.,20.,2.))->config.set_key_value("extruder",new ConfigOptionInt(1));
        item->add_instance();
        for (int i=1;i<copies;++i) item->add_instance()->set_offset(Vec3d(30.*i,0.,0.));
        if (add_peer) {
            auto* other=model.add_object();
            other->add_volume(make_cube(20.,20.,2.))->config.set_key_value("extruder",new ConfigOptionInt(1));
            other->add_instance()->set_offset(Vec3d(80.,0.,0.));
        }
        auto config = program_config("rectilinear",wall_count);
        config.set_deserialize_strict("support_style", style);
        producer_style = std::string(style) == "tree_slim" ? smsTreeSlim : smsTreeStrong;
        if (seam) config.set_deserialize_strict("seam_gap","10%");
        print.apply(model,config); print.set_status_silent();
        REQUIRE(print.objects().size() == std::size_t(add_peer ? 2 : 1));
        object = print.get_object(std::size_t(0)); object->slice();
        if (add_peer) peer=print.get_object(std::size_t(1));
    }
    SupportLayer& layer(double z, bool closed = true, bool hollow = false) {
        auto& layer = *object->add_tree_support_layer(object->support_layers().size(),.2,z,z-.1);
        layer.tree_receiver_metadata = std::make_unique<TreeSupportReceiverMetadata>();
        auto& metadata = *layer.tree_receiver_metadata;
        metadata.resolved_style = producer_style;
        metadata.cooling_domain.complete = true;
        TreeReceiverRegion region;
        region.nominal_region = rectangle(0.,0.,12.,12.);
        region.kind = TreeReceiverRegionKind::Base; region.has_generated_structure = true;
        region.program_generation_complete = closed; region.native_infill_generation_complete = true;
        region.program_obligations = TreeReceiverRejection::None;
        metadata.regions.push_back(std::move(region));
        return layer;
    }
    std::size_t add(SupportLayer& layer, const ExtrusionEntity& entity, SupportFlushPathSource source) {
        layer.support_fills.append(entity);
        TreeReceiverGeneratedEntity record;
        record.entity = layer.support_fills.entities.back(); record.source = source; record.region_index = 0;
        record.reference_spacing = Flow(.44f,.2f,.4f).spacing(); record.fill_pattern = ipRectilinear;
        record.node_type = 0; record.dependency = source == SupportFlushPathSource::TreeBodyInfill ?
            TreeReceiverDependency::SameLayerPredecessor : TreeReceiverDependency::Unknown;
        record.detachable = source == SupportFlushPathSource::TreeBodyInfill;
        record.generation_rejections = TreeReceiverRejection::None; record.complete_region_mapping = true;
        layer.tree_receiver_metadata->generated_entities.push_back(record);
        return layer.support_fills.size()-1;
    }
    void finalize() { for (auto* layer : object->support_layers()) finalize_tree_receiver_metadata(*layer); }
    const TreeReceiverProgram& program(SupportLayer& layer) {
        const auto* result = tree_receiver_program(layer,1);
        REQUIRE(result != nullptr); return *result;
    }
    void dense_foundation(SupportLayer& layer) {
        // A real union of fat parallel beads, NOT a solid nominal rectangle.
        for (unsigned i=0;i<=25;++i)
            add(layer,line(.5,1.+.4*i,11.5,1.+.4*i,.8f),SupportFlushPathSource::TreeBodyInfill);
    }
};
}

TEST_CASE("Small tree sections remain native under strict and research admission", "[TreeProgram][TreeSmallSection]")
{
    const auto admission = GENERATE(TreeProgramAdmission::StrictGeometry, TreeProgramAdmission::NativeResearch);
    const double side = GENERATE(1.5, 2., 5.);
    CAPTURE(admission, side);
    ProgramFixture fixture;
    auto& lower = fixture.layer(.4);
    auto& current = fixture.layer(.6);
    const auto shell = [side](float width) {
        auto path = line(.3, .3, side - .3, .3, width);
        path.polyline.points = {Point::new_scale(.3, .3), Point::new_scale(side-.3, .3),
            Point::new_scale(side-.3, side-.3), Point::new_scale(.3, side-.3), Point::new_scale(.3, .3)};
        return ExtrusionLoop(path);
    };
    const coord_t edge = coord_t(std::llround(side / SCALING_FACTOR));
    for (auto* layer : {&lower, &current})
        layer->tree_receiver_metadata->regions.front().nominal_region =
            ExPolygon(Polygon(Points{Point(0, 0), Point(edge, 0), Point(edge, edge), Point(0, edge)}));
    fixture.add(lower, shell(.8f), SupportFlushPathSource::TreeBranchShell);
    fixture.add(current, shell(.44f), SupportFlushPathSource::TreeBranchShell);
    fixture.add(current, line(.4, side/2., side-.4, side/2.), SupportFlushPathSource::TreeBodyInfill);
    const auto original_roots = current.support_fills.entities;
    const double original_volume = current.support_fills.total_volume();
    if (admission == TreeProgramAdmission::NativeResearch) {
        current.tree_receiver_metadata->regions.front().program_obligations |=
            TreeReceiverRejection::CoolingObligation | TreeReceiverRejection::StructuralObligation;
        current.tree_receiver_metadata->cooling_domain.regions = {rectangle(0., 0., 12., 12.)};
        REQUIRE(capture_native_tree_continuity(*fixture.object, admission));
    }
    fixture.finalize();
    QualificationAudit program_audit, interior_audit;
    CHECK(collect_tree_receiver_programs(*fixture.object, current, program_audit).size() == (side < 2. ? 0u : 1u));
    // Research waives hints only for the complete native program. Its
    // standalone interior adapter still applies the independent strict gate.
    CHECK(collect_tree_support_groups(*fixture.object, current, interior_audit).size() ==
        (side < 2. || admission == TreeProgramAdmission::NativeResearch ? 0u : 1u));
    if (side < 2.) {
        CHECK(program_audit.count(QualificationReason::TreeSmallCrossSection) == 1);
        CHECK(interior_audit.count(QualificationReason::TreeSmallCrossSection) == 1);
    }
    CHECK(current.support_fills.entities == original_roots);
    CHECK(current.support_fills.total_volume() == Approx(original_volume));
}

TEST_CASE("Tree program claims the complete native multi-root sequence once", "[TreeProgram][TreeProgramGeometry]")
{
    ProgramFixture fixture;
    auto& lower = fixture.layer(.4,false);
    fixture.add(lower,ExtrusionLoop(square(.8f)),SupportFlushPathSource::TreeBranchShell);
    auto& current = fixture.layer(.6);
    fixture.add(current,line(3.,6.,9.,6.),SupportFlushPathSource::TreeBodyInfill);
    fixture.add(current,ExtrusionLoop(square()),SupportFlushPathSource::TreeBranchShell);
    fixture.finalize();
    const auto& program = fixture.program(current);
    REQUIRE(program.foundation_proven);
    REQUIRE(program.members.size()==2);
    CHECK(program.members[0].root_index==0);
    CHECK(program.members[1].root_index==1);
    CHECK(program.external_predecessors.empty());
    REQUIRE(validate_tree_receiver_program(*fixture.object,current,program.program_id,program.source_generation,program.geometry_fingerprint));
    SECTION("dropping a root does not create a smaller complete program") {
        current.support_fills.remove(1);
    }
    SECTION("a producer source mismatch cannot become a wall") {
        current.tree_receiver_metadata->generated_entities.back().source=SupportFlushPathSource::Interface;
    }
    SECTION("normal zero interior is distinct from an incomplete attempt") {
        current.tree_receiver_metadata->regions[0].native_infill_generation_complete=false;
    }
    SECTION("native root reordering invalidates the complete program") {
        std::swap(current.support_fills.entities[0],current.support_fills.entities[1]);
    }
    CHECK_FALSE(validate_tree_receiver_program(*fixture.object,current,program.program_id,program.source_generation,program.geometry_fingerprint));
}

TEST_CASE("A nominal tree body cannot stand in for lower deposited wall coverage", "[TreeProgram][TreeProgramFoundation]")
{
    const bool seam = GENERATE(false,true);
    ProgramFixture fixture(seam);
    auto& lower = fixture.layer(.4,false);
    fixture.add(lower,ExtrusionLoop(square(.8f)),SupportFlushPathSource::TreeBranchShell);
    fixture.add(lower,line(3.,6.,9.,6.),SupportFlushPathSource::TreeBodyInfill);
    auto& current = fixture.layer(.6);
    fixture.add(current,ExtrusionLoop(square()),SupportFlushPathSource::TreeBranchShell);
    fixture.add(current,line(3.,6.,9.,6.),SupportFlushPathSource::TreeBodyInfill);
    fixture.finalize();
    const auto& program = fixture.program(current);
    CHECK(program.foundation_proven==!seam);
    CHECK(evaluate_tree_program_foundation(*fixture.object,current,program)==
        (seam ? FoundationResult::OutsideRegion : FoundationResult::Supported));
    if (!seam) {
        lower.support_fills.remove(0);
        finalize_tree_receiver_metadata(lower);
        CHECK(evaluate_tree_program_foundation(*fixture.object,current,program)==FoundationResult::OutsideRegion);
    }
}

TEST_CASE("Full upper bead end caps and closed joints require real lower material", "[TreeProgram][TreeProgramFoundation]")
{
    const bool closed = GENERATE(false,true);
    ProgramFixture fixture;
    auto& lower = fixture.layer(.4,false);
    auto& current = fixture.layer(.6);
    if (!closed) {
        fixture.add(lower,line(1.,6.,11.,6.,.8f),SupportFlushPathSource::TreeBranchShell);
        fixture.add(current,line(1.,6.,11.,6.),SupportFlushPathSource::TreeBranchShell);
        // The old butt query would fit exactly. The real upper end cap extends
        // beyond BOTH lower end planes and has no proved deposited foundation.
    } else {
        fixture.add(lower,line(2.,2.,10.,2.,.8f),SupportFlushPathSource::TreeBranchShell);
        fixture.add(lower,line(10.,2.,10.,10.,.8f),SupportFlushPathSource::TreeBranchShell);
        fixture.add(lower,line(10.,10.,2.,10.,.8f),SupportFlushPathSource::TreeBranchShell);
        fixture.add(lower,line(2.,10.,2.,2.,.8f),SupportFlushPathSource::TreeBranchShell);
        fixture.add(current,ExtrusionLoop(square()),SupportFlushPathSource::TreeBranchShell);
        // Four independent lower butt-ended strips do not prove the outside
        // corner disk of a complete upper closed joint.
    }
    fixture.finalize();
    CHECK_FALSE(fixture.program(current).foundation_proven);
    CHECK(evaluate_tree_program_foundation(*fixture.object,current,fixture.program(current))==FoundationResult::OutsideRegion);
}

TEST_CASE("Whole programs retain raw structural and explicit producer obligations", "[TreeProgram][TreeProgramObligations]")
{
    const int obligation=GENERATE(0,1,2,3);
    ProgramFixture fixture;
    auto& lower=fixture.layer(.4,false);
    fixture.add(lower,ExtrusionLoop(square(.8f)),SupportFlushPathSource::TreeBranchShell);
    auto& current=fixture.layer(.6);
    fixture.add(current,line(3.,6.,9.,6.),SupportFlushPathSource::TreeBodyInfill);
    fixture.add(current,ExtrusionLoop(square()),SupportFlushPathSource::TreeBranchShell);
    const auto fact=obligation==0 ? TreeReceiverRejection::StructuralObligation : obligation==1 ?
        TreeReceiverRejection::UnknownDependency : obligation==2 ? TreeReceiverRejection::OrderedDependency :
        TreeReceiverRejection::UnsupportedPattern;
    if (obligation==0) {
        // Filled native routing may consume need_infill and suppress the extra
        // hollow-wall boolean. Its separately recorded RAW structural fact
        // remains mandatory for complete wall reassignment and the interior
        // fallback, without rewriting the producer's original flags.
        current.tree_receiver_metadata->regions[0].program_obligations|=fact;
    } else current.tree_receiver_metadata->generated_entities.back().generation_rejections|=fact;
    fixture.finalize();
    const auto& program=fixture.program(current);
    CHECK(tree_receiver_has_rejection(program.obligations,fact));
    CHECK_FALSE(validate_tree_receiver_program(*fixture.object,current,1,program.source_generation,program.geometry_fingerprint));
    if (obligation==0) {
        const auto* body=tree_receiver_descriptor(current,0);
        REQUIRE(body != nullptr);
        CHECK(body->generation_rejections==TreeReceiverRejection::None);
        CHECK(tree_receiver_has_rejection(body->finalization_rejections, fact));
        CHECK(evaluate_tree_support_foundation(*fixture.object,current,0)==FoundationResult::UnsupportedGeometry);
    }
}

TEST_CASE("Tree identity distinguishes seam-clipped loops from otherwise identical composite motion", "[TreeProgram][TreeProgramIdentity]")
{
    const auto path=square();
    ExtrusionLoop loop(path);
    ExtrusionMultiPath multi(path);
    ExtrusionEntityCollection ordered;
    ordered.no_sort=true; ordered.append(path);
    ExtrusionEntityCollection sortable(ordered);
    sortable.no_sort=false;
    const std::set<std::uint64_t> hashes={tree_support_entity_fingerprint(path),tree_support_entity_fingerprint(loop),
        tree_support_entity_fingerprint(multi),tree_support_entity_fingerprint(ordered),tree_support_entity_fingerprint(sortable)};
    CHECK(hashes.count(0)==0);
    CHECK(hashes.size()==5);
    const auto default_role=tree_support_entity_fingerprint(loop);
    loop.set_loop_role(elrHole);
    CHECK(tree_support_entity_fingerprint(loop)!=default_role);
}


TEST_CASE("Whole program entrances reject wall counts beyond the legal zero to two range", "[TreeProgram][TreeProgramObligations]")
{
    const int count=GENERATE(-1,3,4);
    ProgramFixture fixture(false,count);
    auto& lower=fixture.layer(.4,false); fixture.dense_foundation(lower);
    auto& current=fixture.layer(.6,true,true);
    fixture.add(current,ExtrusionLoop(square()),SupportFlushPathSource::TreeBranchShell);
    fixture.finalize();
    const auto& program=fixture.program(current);
    CHECK_FALSE(validate_tree_receiver_program(*fixture.object,current,1,program.source_generation,program.geometry_fingerprint));
}


TEST_CASE("The actual 2D producer records legal wall settings as complete native programs", "[TreeProgram][TreeProgramNative]")
{
    const int walls = GENERATE(0,1,2);
    const char* pattern = GENERATE("hollow","rectilinear");
    const auto resources=boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path()/"resources";
    REQUIRE(boost::filesystem::is_directory(resources)); set_resources_dir(resources.string());
    Model model; Print print;
    auto* item=model.add_object();
    TriangleMesh stem=make_cube(4.,14.,3.); stem.translate(Vec3f(10.f,0.f,0.f));
    TriangleMesh roof=make_cube(24.,14.,.8); roof.translate(Vec3f(0.f,0.f,3.f)); stem.merge(roof);
    item->add_volume(stem)->config.set_key_value("extruder",new ConfigOptionInt(1));
    item->add_instance()->set_offset(Vec3d(30.,30.,0.)); item->ensure_on_bed();
    auto* other=model.add_object();
    other->add_volume(make_cube(10.,10.,3.8))->config.set_key_value("extruder",new ConfigOptionInt(2));
    other->add_instance()->set_offset(Vec3d(100.,30.,0.)); other->ensure_on_bed();
    auto config=program_config(pattern,walls);
    config.set_deserialize_strict("prime_tower_toolchange_at_start", "1");
    config.set_deserialize_strict("timelapse_type", "0"); // collect without automatic trial materialization
    print.apply(model,config); print.set_status_silent(); print.process();
    auto& object=*print.get_object(std::size_t(0));
    std::size_t programs=0,multi=0,ordered=0,qualified=0,plain_shells=0;
    for (auto* layer : object.support_layers()) {
        finalize_tree_receiver_metadata(*layer);
        REQUIRE(layer->tree_receiver_metadata != nullptr);
        for (const auto& program : layer->tree_receiver_metadata->programs) {
            ++programs;
            if (program.members.size()>1) ++multi;
            std::set<std::size_t> expected;
            for (const auto& record : layer->tree_receiver_metadata->generated_entities)
                if (record.region_index==program.region_index) expected.insert(record.finalized_root_index);
            CHECK(expected.size()==program.members.size());
            for (std::size_t i=0;i<program.members.size();++i) {
                const auto& member=program.members[i];
                CHECK(expected.count(member.root_index)==1);
                REQUIRE(member.root_index<layer->support_fills.size());
                CHECK(member.entity==layer->support_fills.entities[member.root_index]);
                if (member.source==SupportFlushPathSource::TreeBranchShell && dynamic_cast<const ExtrusionPath*>(member.entity))
                    ++plain_shells;
                if (i) CHECK(program.members[i-1].root_index<member.root_index);
                if (const auto* collection=dynamic_cast<const ExtrusionEntityCollection*>(member.entity))
                    if (collection->no_sort) ++ordered;
            }
            if (validate_tree_receiver_program(object,*layer,program.program_id,program.source_generation,
                                               program.geometry_fingerprint)) ++qualified;
        }
    }
    INFO("native walls=" << walls << " pattern=" << pattern << " programs=" << programs << " multi=" << multi
        << " ordered=" << ordered << " qualified=" << qualified);
    REQUIRE(programs>0);
    if (std::string(pattern)=="rectilinear") REQUIRE(multi>0);
    else if (walls!=1) REQUIRE(ordered>0);
    else {
        // The native hollow single-wall route emits a plain oriented Path.
        // Only its multi-wall route wraps the complete inner/outer sequence in
        // no_sort. Source completeness above remains mandatory in BOTH cases.
        REQUIRE(plain_shells>0);
    }
    // Real source generation is asserted independently of mathematical proof;
    // a particular native cold/foundation shape must never be weakened merely
    // to manufacture a positive whole-wall capacity in this regression.
}


namespace {
ExtrusionEntityCollection continuity_shell(double shift, double inset)
{
    const auto ring = [&](double low, double high) {
        auto path = line(low + inset + shift, low + inset, high - inset + shift, low + inset);
        path.polyline.points = {Point::new_scale(low + inset + shift, low + inset),
            Point::new_scale(high - inset + shift, low + inset),
            Point::new_scale(high - inset + shift, high - inset),
            Point::new_scale(low + inset + shift, high - inset),
            Point::new_scale(low + inset + shift, low + inset)};
        return ExtrusionLoop(path);
    };
    ExtrusionEntityCollection ordered;
    ordered.no_sort = true;
    ordered.append(ring(2., 10.));
    ordered.append(ring(3., 9.));
    return ordered;
}

// Only these dedicated mathematical cases explicitly seal native source facts.
// Existing ProgramFixture cases remain uncertified and keep their strict
// actual-bead/seam/end-cap rejection contract. A separate real producer case
// below verifies that the production generator can establish this receipt.
struct NativeContinuityFixture : ProgramFixture {
    SupportLayer* foundation = nullptr;
    SupportLayer* receiver = nullptr;
    explicit NativeContinuityFixture(double shift = .04, double inset = .03) : ProgramFixture(true) {
        foundation = &layer(.4, true, true);
        add(*foundation, continuity_shell(0., 0.), SupportFlushPathSource::TreeBranchShell);
        receiver = &layer(.6, true, true);
        add(*receiver, continuity_shell(shift, inset), SupportFlushPathSource::TreeBranchShell);
    }
    void seal_and_finalize() {
        REQUIRE(capture_native_tree_continuity(*object));
        finalize();
        REQUIRE(native_tree_continuity_valid(*object, *receiver));
    }
};
}

TEST_CASE("A sealed complete native wall retains its small motion and nonzero seam contract",
          "[TreeProgram][TreeNativeContinuity]")
{
    const bool taper = GENERATE(false, true);
    NativeContinuityFixture fixture(taper ? 0. : .04, taper ? .04 : 0.);
    const auto original = tree_support_entity_fingerprint(*fixture.receiver->support_fills.entities.front());
    fixture.seal_and_finalize();
    const auto& program = fixture.program(*fixture.receiver);
    REQUIRE(program.cooling_status == TreeReceiverCoolingStatus::Clear);
    REQUIRE(program.obligations == TreeReceiverRejection::None);
    REQUIRE(program.foundation_proven);
    REQUIRE_FALSE(program.native_continuity_proofs.empty());
    CHECK(program.native_continuity_proofs.front().root_index == 0);
    CHECK(program.native_continuity_proofs.front().lower_layer == fixture.foundation);
    CHECK(validate_tree_receiver_program(*fixture.object, *fixture.receiver, program.program_id,
        program.source_generation, program.geometry_fingerprint));
    CHECK(tree_support_entity_fingerprint(*fixture.receiver->support_fills.entities.front()) == original);
    const auto* root = dynamic_cast<const ExtrusionEntityCollection*>(fixture.receiver->support_fills.entities.front());
    REQUIRE(root != nullptr);
    CHECK(root->no_sort);
    CHECK(root->size() == 2);
}

TEST_CASE("Native wall receipts cannot be reminted after geometry order or producer changes",
          "[TreeProgram][TreeNativeContinuity][TreeProgramIdentity]")
{
    const int damage = GENERATE(0, 1, 2, 3);
    NativeContinuityFixture fixture;
    fixture.seal_and_finalize();
    REQUIRE(fixture.program(*fixture.receiver).foundation_proven);
    auto* root = dynamic_cast<ExtrusionEntityCollection*>(fixture.receiver->support_fills.entities.front());
    REQUIRE(root != nullptr);
    auto* loop = dynamic_cast<ExtrusionLoop*>(root->entities.front());
    REQUIRE(loop != nullptr);
    if (damage == 0) {
        // Keep a valid closed path: this tests changed native geometry rather
        // than merely malformed closing points or an unsupported entity type.
        for (auto& point : loop->paths.front().polyline.points) point.x() += scale_(.01);
    } else if (damage == 1) loop->paths.front().width += .01f;
    else if (damage == 2) std::swap(root->entities[0], root->entities[1]);
    else fixture.receiver->tree_receiver_metadata->generated_entities.front().reference_spacing *= 1.05;
    CHECK_FALSE(native_tree_continuity_valid(*fixture.object, *fixture.receiver));
    CHECK_FALSE(capture_native_tree_continuity(*fixture.object));
    fixture.finalize();
    const auto& program = fixture.program(*fixture.receiver);
    CHECK_FALSE(native_tree_continuity_valid(*fixture.object, *fixture.receiver));
    CHECK_FALSE(program.foundation_proven);
    CHECK(program.native_continuity_proofs.empty());
    CHECK_FALSE(validate_tree_receiver_program(*fixture.object, *fixture.receiver, program.program_id,
        program.source_generation, program.geometry_fingerprint));
}

TEST_CASE("Native wall continuity still needs its real bottom event and same source epoch",
          "[TreeProgram][TreeNativeContinuity][TreeProgramFoundation]")
{
    const int damage = GENERATE(0, 1, 2, 3, 4);
    NativeContinuityFixture fixture;
    std::unique_ptr<NativeContinuityFixture> foreign;
    if (damage == 0) fixture.foundation->print_z = .39;
    else if (damage == 1) {
        auto* root = dynamic_cast<ExtrusionEntityCollection*>(fixture.receiver->support_fills.entities.front());
        REQUIRE(root != nullptr);
        for (auto* child : root->entities) {
            auto* loop = dynamic_cast<ExtrusionLoop*>(child);
            REQUIRE(loop != nullptr);
            loop->paths.front().height = .18f;
        }
    }
    if (damage != 4) REQUIRE(capture_native_tree_continuity(*fixture.object));
    if (damage == 2) fixture.foundation->support_fills.remove(0);
    else if (damage == 3) {
        foreign = std::make_unique<NativeContinuityFixture>();
        foreign->seal_and_finalize();
        // A value-valid receipt from another PrintObject is not this source
        // stack's native epoch, even when its geometry happens to be identical.
        fixture.foundation->tree_receiver_metadata->native_continuity =
            foreign->foundation->tree_receiver_metadata->native_continuity;
    }
    fixture.finalize();
    const auto& program = fixture.program(*fixture.receiver);
    CHECK_FALSE(program.foundation_proven);
    CHECK(program.native_continuity_proofs.empty());
    CHECK_FALSE(validate_tree_receiver_program(*fixture.object, *fixture.receiver, program.program_id,
        program.source_generation, program.geometry_fingerprint));
    if (damage < 2) CHECK(program.foundation_result == int(FoundationResult::VerticalGap));
    else if (damage == 2) CHECK(program.foundation_result == int(FoundationResult::MissingLayer));
}


TEST_CASE("A native wall receipt cannot discharge cooling or structural obligations",
          "[TreeProgram][TreeNativeContinuity][TreeProgramObligations]")
{
    const bool structural = GENERATE(false, true);
    NativeContinuityFixture fixture;
    const auto fact = structural ? TreeReceiverRejection::StructuralObligation : TreeReceiverRejection::CoolingObligation;
    fixture.receiver->tree_receiver_metadata->regions.front().program_obligations |= fact;
    if (!structural) fixture.receiver->tree_receiver_metadata->cooling_domain.regions = {rectangle(0., 0., 12., 12.)};
    fixture.seal_and_finalize();
    const auto& program = fixture.program(*fixture.receiver);
    CHECK(tree_receiver_has_rejection(program.obligations, fact));
    CHECK_FALSE(program.foundation_proven);
    CHECK_FALSE(validate_tree_receiver_program(*fixture.object, *fixture.receiver, program.program_id,
        program.source_generation, program.geometry_fingerprint));
}

TEST_CASE("The real native producer retains varying walls with its nonzero seam policy",
          "[TreeProgram][TreeNativeContinuity][TreeNativeContinuityReal]")
{
    const auto resources = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources";
    REQUIRE(boost::filesystem::is_directory(resources));
    set_resources_dir(resources.string());
    Model model;
    Print print;
    auto* item = model.add_object();
    TriangleMesh stem = make_cube(4., 14., 3.);
    stem.translate(Vec3f(10.f, 0.f, 0.f));
    TriangleMesh roof = make_cube(24., 14., .8);
    roof.translate(Vec3f(0.f, 0.f, 3.f));
    stem.merge(roof);
    item->add_volume(stem)->config.set_key_value("extruder", new ConfigOptionInt(1));
    item->add_instance()->set_offset(Vec3d(30., 30., 0.));
    item->ensure_on_bed();
    auto* second = model.add_object();
    second->add_volume(make_cube(10., 10., 3.8))->config.set_key_value("extruder", new ConfigOptionInt(2));
    second->add_instance()->set_offset(Vec3d(100., 30., 0.));
    second->ensure_on_bed();
    auto config = program_config("rectilinear", 1);
    config.set_deserialize_strict("prime_tower_toolchange_at_start", "1");
    config.set_deserialize_strict("timelapse_type", "0");
    config.set_deserialize_strict("tree_support_branch_angle", "0");
    config.set_deserialize_strict("tree_support_branch_diameter_angle", "5");
    config.set_deserialize_strict("seam_gap", "15%");
    print.apply(model, config);
    print.set_status_silent();
    print.process();
    auto& object = *print.get_object(std::size_t(0));
    std::vector<std::vector<std::uint64_t>> original;
    for (const auto* layer : object.support_layers()) {
        original.emplace_back();
        for (const auto* entity : layer->support_fills.entities)
            original.back().push_back(tree_support_entity_fingerprint(*entity));
    }
    REQUIRE(capture_native_tree_continuity(object));
    std::size_t clear_programs = 0;
    std::size_t inherited_programs = 0;
    std::size_t inherited_loops = 0;
    for (std::size_t index = 0; index < object.support_layers().size(); ++index) {
        auto& layer = *object.support_layers()[index];
        finalize_tree_receiver_metadata(layer);
        REQUIRE(native_tree_continuity_valid(object, layer));
        std::vector<std::uint64_t> current;
        for (const auto* entity : layer.support_fills.entities)
            current.push_back(tree_support_entity_fingerprint(*entity));
        CHECK(current == original[index]);
        for (const auto& program : layer.tree_receiver_metadata->programs) {
            if (program.obligations != TreeReceiverRejection::None || program.cooling_status != TreeReceiverCoolingStatus::Clear)
                continue;
            ++clear_programs;
            if (!validate_tree_receiver_program(object, layer, program.program_id,
                program.source_generation, program.geometry_fingerprint)) continue;
            if (program.native_continuity_proofs.empty()) continue;
            ++inherited_programs;
            for (const auto& proof : program.native_continuity_proofs) {
                REQUIRE(proof.root_index < layer.support_fills.size());
                if (dynamic_cast<const ExtrusionLoop*>(layer.support_fills.entities[proof.root_index]) != nullptr)
                    ++inherited_loops;
            }
        }
    }
    INFO("native clear programs=" << clear_programs << " inherited=" << inherited_programs << " loops=" << inherited_loops);
    REQUIRE(clear_programs > 0);
    REQUIRE(inherited_programs > 0);
    REQUIRE(inherited_loops > 0);
}


TEST_CASE("Native continuity binds uniform seam values and their percentage units across objects",
          "[TreeProgram][TreeNativeContinuity][TreeNativeSeam]")
{
    const int change = GENERATE(0, 1, 2, 3);
    // Build the peer BEFORE adding/capturing manual support. Its different
    // harmless wall count gives it a distinct PrintRegion, so this test proves
    // the all-objects seam check rather than accidentally editing an alias of
    // the receiver object's region. No production config API is bypassed to
    // construct the initial scene; const_cast below models a stale export-time
    // configuration mutation without regenerating this sealed source geometry.
    ProgramFixture fixture(true);
    auto* peer_model = fixture.model.add_object();
    auto* peer_volume = peer_model->add_volume(make_cube(20., 20., 2.));
    peer_volume->config.set_key_value("extruder", new ConfigOptionInt(1));
    peer_volume->config.set_key_value("wall_loops",
        new ConfigOptionInt(fixture.print.default_region_config().wall_loops.value + 1));
    peer_model->add_instance()->set_offset(Vec3d(80., 0., 0.));
    auto config = program_config();
    config.set_deserialize_strict("seam_gap", "10%");
    fixture.print.apply(fixture.model, config);
    REQUIRE(fixture.print.objects().size() == 2);
    fixture.object = fixture.print.get_object(std::size_t(0));
    fixture.peer = fixture.print.get_object(std::size_t(1));
    fixture.object->slice();
    fixture.peer->slice();
    const auto owner_regions = fixture.object->all_regions();
    const auto peer_regions = fixture.peer->all_regions();
    REQUIRE_FALSE(owner_regions.empty());
    REQUIRE_FALSE(peer_regions.empty());
    REQUIRE(&owner_regions.front().get() != &peer_regions.front().get());
    auto& peer_seam = const_cast<PrintRegionConfig&>(peer_regions.front().get().config()).seam_gap;
    const auto initial_seam = fixture.print.default_region_config().seam_gap;
    REQUIRE(initial_seam.value == 10.);
    REQUIRE(initial_seam.percent);
    auto& lower = fixture.layer(.4, true, true);
    fixture.add(lower, continuity_shell(0., 0.), SupportFlushPathSource::TreeBranchShell);
    auto& current = fixture.layer(.6, true, true);
    fixture.add(current, continuity_shell(.04, .03), SupportFlushPathSource::TreeBranchShell);
    const auto changed_seam = ConfigOptionFloatOrPercent(change % 2 == 0 ? 11. : 10., change % 2 == 0);
    if (change >= 2) {
        peer_seam = changed_seam;
        // No receipt exists yet: this exercises uniform_seam itself rather
        // than the separate prohibition on replacing an existing receipt.
        CHECK_FALSE(capture_native_tree_continuity(*fixture.object));
        CHECK(current.tree_receiver_metadata->native_continuity == nullptr);
        peer_seam = initial_seam;
    }
    REQUIRE(capture_native_tree_continuity(*fixture.object));
    fixture.finalize();
    REQUIRE(native_tree_continuity_valid(*fixture.object, current));
    REQUIRE_FALSE(fixture.program(current).native_continuity_proofs.empty());
    if (change < 2) {
        // Keep the NEW seam uniform everywhere. Even then, an old receipt
        // cannot approve a changed value or the same number in different units.
        const_cast<PrintRegionConfig&>(fixture.print.default_region_config()).seam_gap = changed_seam;
        for (auto* object : fixture.print.objects())
            for (const auto& region : object->all_regions())
                const_cast<PrintRegionConfig&>(region.get().config()).seam_gap = changed_seam;
    } else {
        peer_seam = changed_seam;
        CHECK(fixture.print.default_region_config().seam_gap.value == initial_seam.value);
        CHECK(fixture.print.default_region_config().seam_gap.percent == initial_seam.percent);
        CHECK(owner_regions.front().get().config().seam_gap.value == initial_seam.value);
        CHECK(owner_regions.front().get().config().seam_gap.percent == initial_seam.percent);
    }
    CHECK_FALSE(native_tree_continuity_valid(*fixture.object, current));
    CHECK_FALSE(capture_native_tree_continuity(*fixture.object));
    fixture.finalize();
    const auto& program = fixture.program(current);
    CHECK_FALSE(native_tree_continuity_valid(*fixture.object, current));
    CHECK(program.native_continuity_proofs.empty());
    // Do not assert that every actual-bead fallback must fail: this test binds
    // source continuity to seam policy, not the independent physical coverage.
}


TEST_CASE("Native research retains raw hints without waiving explicit insufficient bearing",
          "[TreeProgram][TreeNativeResearch]")
{
    const int physical_fact = GENERATE(0, 1, 2, 3, 4);
    CAPTURE(physical_fact);
    ProgramFixture fixture(true);
    auto& lower = fixture.layer(.4, true, true);
    fixture.add(lower, continuity_shell(0., 0.), SupportFlushPathSource::TreeBranchShell);
    auto& current = fixture.layer(.6, true, false);
    fixture.add(current, continuity_shell(.08, .05), SupportFlushPathSource::TreeBranchShell);
    fixture.add(current, line(3., 6., 9., 6.), SupportFlushPathSource::TreeBodyInfill);
    auto& metadata = *current.tree_receiver_metadata;
    if (physical_fact != 1) {
        metadata.regions.front().program_obligations |= TreeReceiverRejection::CoolingObligation;
        metadata.cooling_domain.regions = {rectangle(0., 0., 12., 12.)};
    }
    if (physical_fact != 0)
        metadata.regions.front().program_obligations |= TreeReceiverRejection::StructuralObligation;
    if (physical_fact == 2) {
        auto* body = dynamic_cast<ExtrusionPath*>(current.support_fills.entities.back());
        REQUIRE(body != nullptr);
        body->overhang_degree = 5.;
    }
    if (physical_fact == 3) metadata.cooling_domain.complete = false;
    if (physical_fact == 4)
        metadata.regions.front().program_obligations |= TreeReceiverRejection::InsufficientBearing;
    std::vector<std::uint64_t> native_geometry;
    for (const auto* root : current.support_fills.entities)
        native_geometry.push_back(tree_support_entity_fingerprint(*root));
    REQUIRE(capture_native_tree_continuity(*fixture.object, TreeProgramAdmission::NativeResearch));
    fixture.finalize();
    const auto& program = fixture.program(current);
    REQUIRE(program.admission == TreeProgramAdmission::NativeResearch);
    REQUIRE(program.members.size() == 2);
    const bool eligible = physical_fact != 4;
    CHECK((program.obligations == TreeReceiverRejection::None) == eligible);
    CHECK(program.raw_obligations != TreeReceiverRejection::None);
    if (physical_fact != 1) {
        CHECK(tree_receiver_has_rejection(program.raw_obligations, TreeReceiverRejection::CoolingObligation));
        CHECK(program.cooling_status != TreeReceiverCoolingStatus::Clear);
    }
    if (physical_fact != 0)
        CHECK(tree_receiver_has_rejection(program.raw_obligations, TreeReceiverRejection::StructuralObligation));
    CHECK(program.foundation_proven == eligible);
    CHECK(program.native_continuity_proofs.size() == (eligible ? 2u : 0u));
    CHECK(program.foundation_roots.empty());
    for (std::size_t i = 0; i < program.members.size(); ++i)
        CHECK(tree_support_entity_fingerprint(*current.support_fills.entities[i]) == native_geometry[i]);
    // A real lower native event exists at bottom Z=.4. Source inheritance
    // preserves the generator's coarse hints without fabricating deposited
    // supply, thermal Clear, or permission to ignore diagnosed poor bearing.
    CHECK(evaluate_tree_program_foundation(*fixture.object, current, program) ==
        (eligible ? FoundationResult::Supported : FoundationResult::UnsupportedGeometry));
    CHECK(validate_tree_receiver_program(*fixture.object, current, program.program_id,
        program.source_generation, program.geometry_fingerprint) == eligible);
    QualificationAudit audit;
    const auto collected = collect_tree_receiver_programs(*fixture.object, current, audit);
    CHECK(collected.size() == (eligible ? 1u : 0u));
    if (!eligible) CHECK(audit.count(QualificationReason::TreeInsufficientBearing) == 1);
    CHECK(current.support_fills.size() == 2);
}

TEST_CASE("Native research never remints changed source geometry order or producer facts",
          "[TreeProgram][TreeNativeResearch][TreeProgramIdentity]")
{
    const int damage = GENERATE(0, 1, 2, 3, 4, 5, 6);
    NativeContinuityFixture fixture;
    fixture.add(*fixture.receiver, line(3., 6., 9., 6.), SupportFlushPathSource::TreeBodyInfill);
    fixture.receiver->tree_receiver_metadata->regions.front().program_obligations |=
        TreeReceiverRejection::CoolingObligation | TreeReceiverRejection::StructuralObligation;
    fixture.receiver->tree_receiver_metadata->cooling_domain.regions = {rectangle(0., 0., 12., 12.)};
    REQUIRE(capture_native_tree_continuity(*fixture.object, TreeProgramAdmission::NativeResearch));
    fixture.finalize();
    REQUIRE(fixture.program(*fixture.receiver).admission == TreeProgramAdmission::NativeResearch);
    REQUIRE(fixture.program(*fixture.receiver).foundation_proven);
    if (damage == 0) {
        auto* body = dynamic_cast<ExtrusionPath*>(fixture.receiver->support_fills.entities.back());
        REQUIRE(body != nullptr);
        body->width += .01f;
    } else if (damage == 1) std::swap(fixture.receiver->support_fills.entities[0], fixture.receiver->support_fills.entities[1]);
    else if (damage == 2)
        fixture.receiver->tree_receiver_metadata->generated_entities.back().source = SupportFlushPathSource::Interface;
    else if (damage == 3)
        fixture.receiver->tree_receiver_metadata->regions.front().program_obligations = TreeReceiverRejection::CoolingObligation;
    else if (damage == 6)
        fixture.receiver->tree_receiver_metadata->regions.front().program_obligations = TreeReceiverRejection::StructuralObligation;
    else if (damage == 4)
        fixture.receiver->support_fills.append(line(4., 7., 8., 7.)); // Unknown, no producer receipt.
    else {
        // Mutating a different source event must not leave the current program
        // eligible merely because its own native geometry happens to match.
        auto* ordered = dynamic_cast<ExtrusionEntityCollection*>(fixture.foundation->support_fills.entities.front());
        REQUIRE(ordered != nullptr);
        auto* loop = dynamic_cast<ExtrusionLoop*>(ordered->entities.front());
        REQUIRE(loop != nullptr);
        loop->paths.front().width += .01f;
    }
    CHECK_FALSE(capture_native_tree_continuity(*fixture.object, TreeProgramAdmission::NativeResearch));
    fixture.finalize();
    const auto& program = fixture.program(*fixture.receiver);
    CHECK_FALSE(program.foundation_proven);
    CHECK_FALSE(validate_tree_receiver_program(*fixture.object, *fixture.receiver, program.program_id,
        program.source_generation, program.geometry_fingerprint));
    QualificationAudit audit;
    CHECK(collect_tree_receiver_programs(*fixture.object, *fixture.receiver, audit).empty());
}

TEST_CASE("Native research rejects unknown or ordered producer protocol",
          "[TreeProgram][TreeNativeResearch][TreeProgramObligations]")
{
    const int unsupported = GENERATE(0, 1, 2);
    NativeContinuityFixture fixture;
    fixture.receiver->tree_receiver_metadata->regions.front().program_obligations |=
        TreeReceiverRejection::CoolingObligation | TreeReceiverRejection::StructuralObligation;
    if (unsupported == 0)
        fixture.receiver->tree_receiver_metadata->regions.front().program_obligations |= TreeReceiverRejection::UnknownDependency;
    else if (unsupported == 1)
        fixture.receiver->tree_receiver_metadata->regions.front().program_obligations |= TreeReceiverRejection::OrderedDependency;
    else if (unsupported == 2)
        fixture.receiver->tree_receiver_metadata->regions.front().program_obligations |= TreeReceiverRejection::UnsupportedPattern;
    REQUIRE(capture_native_tree_continuity(*fixture.object, TreeProgramAdmission::NativeResearch));
    fixture.finalize();
    const auto& program = fixture.program(*fixture.receiver);
    CHECK_FALSE(validate_tree_receiver_program(*fixture.object, *fixture.receiver, program.program_id,
        program.source_generation, program.geometry_fingerprint, false));
    CHECK(native_tree_program_continuity(*fixture.object, *fixture.receiver, program) == FoundationResult::UnsupportedGeometry);
    QualificationAudit audit;
    CHECK(collect_tree_receiver_programs(*fixture.object, *fixture.receiver, audit).empty());
}

TEST_CASE("Research freezes differing actual seam contracts without requiring artificial uniformity",
          "[TreeProgram][TreeNativeResearch][TreeNativeSeam]")
{
    const bool percent_change = GENERATE(false, true);
    NativeContinuityFixture fixture;
    const auto regions = fixture.object->all_regions();
    REQUIRE_FALSE(regions.empty());
    auto& actual_seam = const_cast<PrintRegionConfig&>(regions.front().get().config()).seam_gap;
    actual_seam = ConfigOptionFloatOrPercent(12., true);
    CHECK_FALSE(capture_native_tree_continuity(*fixture.object)); // strict uniformity is unchanged
    REQUIRE(capture_native_tree_continuity(*fixture.object, TreeProgramAdmission::NativeResearch));
    fixture.finalize();
    const auto& original = fixture.program(*fixture.receiver);
    REQUIRE(original.admission == TreeProgramAdmission::NativeResearch);
    REQUIRE(validate_tree_receiver_program(*fixture.object, *fixture.receiver, original.program_id,
        original.source_generation, original.geometry_fingerprint));
    actual_seam = ConfigOptionFloatOrPercent(percent_change ? 12. : 13., !percent_change);
    CHECK_FALSE(native_tree_continuity_valid(*fixture.object, *fixture.receiver));
    CHECK_FALSE(capture_native_tree_continuity(*fixture.object, TreeProgramAdmission::NativeResearch));
    fixture.finalize();
    const auto& changed = fixture.program(*fixture.receiver);
    CHECK_FALSE(validate_tree_receiver_program(*fixture.object, *fixture.receiver, changed.program_id,
        changed.source_generation, changed.geometry_fingerprint));
}

TEST_CASE("Real inclined native 2D tree styles admit hints and reject hard receiver risks",
          "[TreeProgram][TreeNativeResearch][TreeNativeResearchReal]")
{
    const char* style = GENERATE("tree_strong", "tree_slim");
    INFO("native 2D style=" << style);
    const auto resources = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources";
    REQUIRE(boost::filesystem::is_directory(resources));
    set_resources_dir(resources.string());
    Model model;
    Print print;
    auto* item = model.add_object();
    TriangleMesh stem = make_cube(4., 14., 3.);
    stem.translate(Vec3f(10.f, 0.f, 0.f));
    TriangleMesh roof = make_cube(24., 14., .8);
    roof.translate(Vec3f(0.f, 0.f, 3.f));
    stem.merge(roof);
    item->add_volume(stem)->config.set_key_value("extruder", new ConfigOptionInt(1));
    item->add_instance()->set_offset(Vec3d(30., 30., 0.));
    item->ensure_on_bed();
    auto config = program_config("rectilinear", 1);
    config.set_deserialize_strict("support_style", style);
    auto* second = model.add_object();
    second->add_volume(make_cube(10., 10., 3.8))->config.set_key_value("extruder", new ConfigOptionInt(2));
    second->add_instance()->set_offset(Vec3d(100., 30., 0.));
    second->ensure_on_bed();
    config.set_deserialize_strict("prime_tower_toolchange_at_start", "1");
    config.set_deserialize_strict("timelapse_type", "0");
    config.set_deserialize_strict("tree_support_branch_angle", "40");
    config.set_deserialize_strict("tree_support_branch_diameter_angle", "5");
    config.set_deserialize_strict("seam_gap", "15%");
    print.apply(model, config);
    print.set_status_silent();
    print.process();
    auto& object = *print.get_object(std::size_t(0));
    std::vector<std::vector<std::uint64_t>> original;
    for (const auto* layer : object.support_layers()) {
        original.emplace_back();
        for (const auto* root : layer->support_fills.entities)
            original.back().push_back(tree_support_entity_fingerprint(*root));
    }
    REQUIRE(capture_native_tree_continuity(object, TreeProgramAdmission::NativeResearch));
    std::size_t admitted = 0;
    std::size_t admitted_above_brim = 0;
    std::size_t rejected_risks = 0;
    std::size_t observed_hints = 0;
    std::size_t admitted_hints = 0;
    std::size_t interiors = 0;
    for (std::size_t i = 0; i < object.support_layers().size(); ++i) {
        auto& layer = *object.support_layers()[i];
        finalize_tree_receiver_metadata(layer);
        std::vector<std::uint64_t> current;
        for (const auto* root : layer.support_fills.entities)
            current.push_back(tree_support_entity_fingerprint(*root));
        CHECK(current == original[i]);
        for (const auto& program : layer.tree_receiver_metadata->programs) {
            const bool valid = validate_tree_receiver_program(object, layer, program.program_id,
                program.source_generation, program.geometry_fingerprint);
            const bool hinted = tree_receiver_has_rejection(program.raw_obligations, TreeReceiverRejection::CoolingObligation) ||
                tree_receiver_has_rejection(program.raw_obligations, TreeReceiverRejection::StructuralObligation);
            observed_hints += hinted;
            const bool risky = tree_receiver_has_rejection(program.raw_obligations, TreeReceiverRejection::InsufficientBearing) ||
                tree_receiver_has_rejection(program.raw_obligations, TreeReceiverRejection::UnknownDependency) ||
                tree_receiver_has_rejection(program.raw_obligations, TreeReceiverRejection::SmallCrossSection);
            if (risky) {
                ++rejected_risks;
                CHECK_FALSE(valid);
            }
            // These real generators need not create a hard failure in this
            // cantilever. A complete source carrying only coarse hints must
            // qualify, and every actual hard fact must still reject above.
            const auto coarse_hints = TreeReceiverRejection::CoolingObligation | TreeReceiverRejection::StructuralObligation;
            if (hinted && (std::uint32_t(program.raw_obligations) & ~std::uint32_t(coarse_hints)) == 0)
                CHECK(valid);
            if (!valid) continue;
            REQUIRE(program.admission == TreeProgramAdmission::NativeResearch);
            ++admitted;
            admitted_hints += hinted;
            CHECK_FALSE(risky);
            const auto* lower = object.get_support_layer_at_printz(layer.print_z - layer.height, EPSILON);
            if (lower != nullptr && lower->support_islands.empty())
                ++admitted_above_brim;
            for (const auto& member : program.members)
                if (member.source == SupportFlushPathSource::TreeBodyInfill) ++interiors;
        }
    }
    INFO("real native research programs=" << admitted << " above brim=" << admitted_above_brim <<
        " raw hinted=" << observed_hints << " admitted hinted=" << admitted_hints <<
        " rejected hard risks=" << rejected_risks << " native interiors=" << interiors);
    REQUIRE(admitted > 0);
    REQUIRE(observed_hints > 0);
    REQUIRE(admitted_hints > 0);
    // Lower support_islands is brim/skirt bookkeeping, not the high-layer
    // bearing domain. At least one safe upper region must remain eligible.
    REQUIRE(admitted_above_brim > 0);
    REQUIRE(interiors > 0);
}


TEST_CASE("Research preserves whole continuous native compound loops and rejects missing joints",
          "[TreeProgram][TreeNativeResearch][TreeProgramIdentity]")
{
    const bool disconnected = GENERATE(false, true);
    ProgramFixture fixture(true);
    auto& lower = fixture.layer(.3, true, true);
    fixture.add(lower, continuity_shell(0., 0.), SupportFlushPathSource::TreeBranchShell);
    auto& current = fixture.layer(.6, true, true);
    auto first = line(2., 2., 10., 10.);
    first.polyline.points = {Point::new_scale(2., 2.), Point::new_scale(10., 2.), Point::new_scale(10., 10.)};
    auto second = line(disconnected ? 9. : 10., 10., 2., 2.);
    second.polyline.points = {Point::new_scale(disconnected ? 9. : 10., 10.),
        Point::new_scale(2., 10.), Point::new_scale(2., 2.)};
    ExtrusionLoop compound(ExtrusionPaths{first, second});
    fixture.add(current, compound, SupportFlushPathSource::TreeBranchShell);
    const auto fingerprint = tree_support_entity_fingerprint(*current.support_fills.entities.front());
    REQUIRE(fingerprint != 0);
    REQUIRE(capture_native_tree_continuity(*fixture.object, TreeProgramAdmission::NativeResearch));
    fixture.finalize();
    const auto& program = fixture.program(current);
    CHECK(validate_tree_receiver_program(*fixture.object, current, program.program_id,
        program.source_generation, program.geometry_fingerprint) == !disconnected);
    if (!disconnected) {
        REQUIRE(program.members.size() == 1);
        CHECK(program.native_continuity_proofs.size() == 1);
        const auto* root = dynamic_cast<const ExtrusionLoop*>(program.members.front().entity);
        REQUIRE(root != nullptr);
        CHECK(root->paths.size() == 2);
        CHECK(tree_support_entity_fingerprint(*root) == fingerprint);
    }
}


TEST_CASE("Organic regional views cannot split the complete native Base cohort",
          "[TreeProgram][OrganicNativeSource][TreeProgramIdentity]")
{
    ProgramFixture fixture(false, 2, false, 1, "organic");
    fixture.producer_style = smsTreeOrganic;
    auto& current = fixture.layer(.6, true, true);
    current.support_type = stInnerNormal;
    fixture.add(current, square(), SupportFlushPathSource::OrganicContour);
    fixture.add(current, line(3., 5., 9., 5.), SupportFlushPathSource::OrganicContour);
    current.support_fills.set_support_flush_source(0, current.support_fills.size(), SupportFlushPathSource::OrganicContour);
    record_organic_support_body_program(current, 0, current.support_fills.size(), 144., TreeReceiverRejection::None);
    REQUIRE(capture_native_organic_support_programs(*fixture.object));
    current.tree_receiver_metadata->regions.push_back(current.tree_receiver_metadata->regions.front());
    current.tree_receiver_metadata->generated_entities.back().region_index = 1;
    REQUIRE(capture_native_tree_continuity(*fixture.object, TreeProgramAdmission::NativeResearch));
    fixture.finalize();
    REQUIRE(current.tree_receiver_metadata->programs.size() == 1);
    for (const auto& program : current.tree_receiver_metadata->programs) {
        CHECK((program.region_indices == std::vector<std::size_t>{0, 1}));
        CHECK(program.admission == TreeProgramAdmission::NativeResearch);
        CHECK_FALSE(program.foundation_proven);
        CHECK_FALSE(validate_tree_receiver_program(*fixture.object, current, program.program_id,
            program.source_generation, program.geometry_fingerprint));
    }
    const auto* original = organic_support_program(current, 1);
    REQUIRE(original != nullptr);
    CHECK(original->members.size() == 2);
    CHECK(validate_organic_support_program(*fixture.object, current, 1,
        original->source_generation, original->geometry_fingerprint));
}


TEST_CASE("Organic source images retain root identity and detect exact in-place edits",
          "[TreeProgram][OrganicNativeSource][NativeSupportValidationBatch]")
{
    ProgramFixture fixture(false, 2, false, 1, "organic");
    auto& guard = *fixture.object->add_support_layer(0, 0, .2, .2);
    auto& layer = *fixture.object->add_support_layer(1, 1, .2, .4);
    const auto flange = line(1., 1., 9., 1.);
    guard.support_fills.append(flange, SupportFlushPathSource::FirstLayerFlange);
    guard.support_fills.append(flange, SupportFlushPathSource::FirstLayerFlange);
    layer.support_fills.append(square(), SupportFlushPathSource::OrganicContour);
    layer.support_fills.append(line(3., 5., 9., 5.), SupportFlushPathSource::OrganicContour);
    record_organic_support_body_program(layer, 0, 2, 144., TreeReceiverRejection::None);
    REQUIRE(capture_native_organic_support_programs(*fixture.object));
    const auto* program = organic_support_program(layer, 1);
    REQUIRE(program != nullptr);
    REQUIRE(program->members.size() == 2);
    for (const auto& member : program->members)
        REQUIRE(member.geometry_fingerprint == support_receiver_entity_fingerprint(*member.entity));
    const auto valid = [&] {
        return validate_organic_support_program(*fixture.object, layer, 1,
            program->source_generation, program->geometry_fingerprint);
    };

    TreeValidationBatch batch;
    REQUIRE(valid());
    auto* path = dynamic_cast<ExtrusionPath*>(layer.support_fills.entities.back());
    REQUIRE(path != nullptr);
    path->polyline.points.back().x() += 1;
    CHECK_FALSE(valid());
    path->polyline.points.back().x() -= 1;
    REQUIRE(valid());
    const double flow = path->mm3_per_mm;
    path->mm3_per_mm = std::nextafter(flow, 0.);
    CHECK_FALSE(valid());
    path->mm3_per_mm = flow;
    REQUIRE(valid());

    // Even byte-identical guards outside the queried layer retain their slots.
    std::swap(guard.support_fills.entities[0], guard.support_fills.entities[1]);
    CHECK_THROWS_AS(batch.validate_before_publish(), std::logic_error);
    CHECK_FALSE(valid());
}

TEST_CASE("Slim native inheritance does not grant strict geometry",
          "[TreeProgram][TreeNativeResearch][SlimNative][TreeProgramGeometry]")
{
    const bool cooling = GENERATE(false, true);
    ProgramFixture fixture(false, 2, false, 1, "tree_slim");
    auto& lower = fixture.layer(.4, false);
    fixture.dense_foundation(lower);
    auto& current = fixture.layer(.6, true, true);
    fixture.add(current, ExtrusionLoop(square()), SupportFlushPathSource::TreeBranchShell);
    if (cooling) {
        current.tree_receiver_metadata->cooling_domain.regions = {rectangle(0., 0., 12., 12.)};
        current.tree_receiver_metadata->regions.front().program_obligations |= TreeReceiverRejection::CoolingObligation;
    }
    REQUIRE(capture_native_tree_continuity(*fixture.object, TreeProgramAdmission::NativeResearch));
    fixture.finalize();
    const auto& program = fixture.program(current);
    REQUIRE(program.admission == TreeProgramAdmission::NativeResearch);
    CHECK(validate_tree_receiver_program(*fixture.object, current, program.program_id,
        program.source_generation, program.geometry_fingerprint));
    CHECK_FALSE(program.native_continuity_proofs.empty());
    if (cooling) {
        CHECK(tree_receiver_has_rejection(program.raw_obligations, TreeReceiverRejection::CoolingObligation));
        CHECK(program.cooling_status != TreeReceiverCoolingStatus::Clear);
    }
    // An admission-enum edit cannot turn a native source receipt into proof of
    // Slim's strict physical contract, even over a truly dense base.
    auto strict = program;
    strict.admission = TreeProgramAdmission::StrictGeometry;
    strict.obligations = tree_program_effective_rejections(strict);
    CHECK(evaluate_tree_program_foundation(*fixture.object, current, strict) == FoundationResult::UnsupportedGeometry);
}


namespace {
bool batch_program_valid(NativeContinuityFixture& fixture)
{
    const auto& program = fixture.program(*fixture.receiver);
    return validate_tree_receiver_program(*fixture.object, *fixture.receiver, program.program_id,
        program.source_generation, program.geometry_fingerprint, true);
}

void change_batch_layer_width(SupportLayer& layer, float delta = .01f)
{
    auto* collection = dynamic_cast<ExtrusionEntityCollection*>(layer.support_fills.entities.front());
    REQUIRE(collection != nullptr);
    auto* loop = dynamic_cast<ExtrusionLoop*>(collection->entities.front());
    REQUIRE(loop != nullptr);
    loop->paths.front().width += delta;
}

void prepare_batch_fixture(NativeContinuityFixture& fixture)
{
    REQUIRE(capture_native_tree_continuity(*fixture.object, TreeProgramAdmission::NativeResearch));
    fixture.finalize();
}
}

TEST_CASE("Strong tree preparation retains only the frozen trial generation",
          "[TreeProgram][TreeReceiverPreparation]")
{
    NativeContinuityFixture fixture;
    REQUIRE(capture_native_tree_continuity(*fixture.object, TreeProgramAdmission::NativeResearch));
    TreeReceiverPreparation preparation;
    preparation.finalize(*fixture.object);
    const auto& metadata = *fixture.receiver->tree_receiver_metadata;
    const auto generation = metadata.source_generation;
    const auto fingerprint = fixture.program(*fixture.receiver).geometry_fingerprint;
    REQUIRE(batch_program_valid(fixture));

    SECTION("unchanged density trial") {
        preparation.finalize(*fixture.object);
        CHECK(metadata.source_generation == generation);
        CHECK(fixture.program(*fixture.receiver).geometry_fingerprint == fingerprint);
        CHECK(validate_tree_protection_metadata(*fixture.receiver, generation));
        CHECK(batch_program_valid(fixture));
    }
    SECTION("changed cooling domain") {
        fixture.receiver->tree_receiver_metadata->cooling_domain.regions = {rectangle(0., 0., 12., 12.)};
        preparation.finalize(*fixture.object);
        CHECK(metadata.source_generation != generation);
        CHECK(fixture.program(*fixture.receiver).cooling_status != TreeReceiverCoolingStatus::Clear);
    }
    SECTION("changed remote root") {
        change_batch_layer_width(*fixture.foundation);
        preparation.finalize(*fixture.object);
        CHECK(metadata.source_generation != generation);
        CHECK_FALSE(batch_program_valid(fixture));
    }
    SECTION("changed protection inputs") {
        fixture.receiver->tree_receiver_metadata->regions.front().nominal_region = rectangle(0., 0., 9., 9.);
        preparation.finalize(*fixture.object);
        CHECK(metadata.source_generation != generation);
        CHECK_FALSE(validate_tree_protection_metadata(*fixture.receiver, generation));
    }
    SECTION("lost protection seal with intact source geometry") {
        fixture.receiver->tree_receiver_metadata->protection_seal = 0;
        REQUIRE(native_tree_continuity_stack_valid(*fixture.object, *fixture.receiver));
        preparation.finalize(*fixture.object);
        CHECK(metadata.source_generation != generation);
        CHECK(validate_tree_protection_metadata(*fixture.receiver));
        CHECK(batch_program_valid(fixture));
    }
    SECTION("new slice") {
        TreeReceiverPreparation next;
        next.finalize(*fixture.object);
        CHECK(metadata.source_generation != generation);
    }
}

TEST_CASE("Layer export reuses only remote native geometry and validates before publication",
          "[TreeProgram][TreeValidationBatch]")
{
    NativeContinuityFixture fixture;
    // Exercise both the serial path and the split full-stack check.
    const int extra_layers = GENERATE(0, 62);
    auto* remote = fixture.foundation;
    for (int i = 0; i < extra_layers; ++i) {
        remote = &fixture.layer(.8 + .2 * i, true, true);
        fixture.add(*remote, continuity_shell(.04, .03), SupportFlushPathSource::TreeBranchShell);
    }
    prepare_batch_fixture(fixture);
    bool published = false;
    CHECK_THROWS_AS(([&] {
        TreeValidationBatch batch;
        for (int i = 0; i < 5; ++i) REQUIRE(batch_program_valid(fixture));
        change_batch_layer_width(*remote);
        // The deliberately mutated remote layer demonstrates reuse; this is
        // invalid export input and must never reach the downstream pipeline.
        CHECK(batch_program_valid(fixture));
        CHECK_FALSE(native_tree_continuity_stack_valid(*fixture.object, *fixture.receiver));
        batch.validate_before_publish();
        published = true;
    }()), std::logic_error);
    CHECK_FALSE(published);
    CHECK_FALSE(batch_program_valid(fixture));
    TreeValidationBatch next_layer;
    CHECK_FALSE(batch_program_valid(fixture));
    next_layer.validate_before_publish(); // A failed validation was not cached.
}

TEST_CASE("Native tree identity bytes preserve the original fingerprint and whole-root limit",
          "[TreeProgram][TreeValidationBatch]")
{
    auto shell = continuity_shell(0., 0.);
    std::vector<unsigned char> bytes;
    const auto expected = tree_support_entity_fingerprint(shell);
    REQUIRE(expected != 0);
    REQUIRE(FlushReceiver::detail::capture_tree_root_identity(shell, bytes, 65536) == expected);
    REQUIRE_FALSE(bytes.empty());
    const auto first = bytes;
    const auto limit = first.size() * 2 - 1;
    CHECK(FlushReceiver::detail::capture_tree_root_identity(shell, bytes, limit) == expected);
    CHECK(bytes == first);
    REQUIRE(FlushReceiver::detail::capture_tree_root_identity(shell, bytes, limit + 1) == expected);
    REQUIRE(bytes.size() == 2 * first.size());
    const auto matches = [&] {
        return FlushReceiver::detail::matches_tree_root_identity(shell, bytes.data() + first.size(), first.size());
    };
    REQUIRE(matches());
    CHECK_FALSE(FlushReceiver::detail::matches_tree_root_identity(shell, bytes.data(), first.size() - 1));
    CHECK_FALSE(FlushReceiver::detail::matches_tree_root_identity(shell, bytes.data(), first.size() + 1));
    auto* loop = dynamic_cast<ExtrusionLoop*>(shell.entities.back());
    REQUIRE(loop != nullptr);
    auto& point = loop->paths.front().polyline.points.at(1);
    const Point saved = point;
    point.x() += 1;
    CHECK_FALSE(matches());
    point = saved;
    REQUIRE(matches());
    auto& path = loop->paths.front();
    const double flow = path.mm3_per_mm;
    path.mm3_per_mm *= 1.5;
    CHECK_FALSE(matches());
    path.mm3_per_mm = flow;
    REQUIRE(path.polyline.fitting_result.empty());
    path.polyline.fitting_result.push_back({0, path.polyline.size() - 1, EMovePathType::Linear_move, {}});
    CHECK_FALSE(matches());
    path.polyline.fitting_result.clear();
    REQUIRE(matches());
    shell.no_sort = !shell.no_sort;
    CHECK_FALSE(matches());
}

TEST_CASE("Rechecking native support keeps record ownership and mutable geometry live",
          "[TreeProgram][TreeValidationBatch]")
{
    NativeContinuityFixture fixture;
    prepare_batch_fixture(fixture);
    auto& layer = *fixture.foundation;
    auto& record = layer.tree_receiver_metadata->generated_entities.front();
    auto*& entity = layer.support_fills.entities.front();
    const auto valid = [&] { return native_tree_continuity_stack_valid(*fixture.object, *fixture.receiver); };
    REQUIRE(valid());
    // A clone may share a native receipt, but its producer record must point
    // into the current layer. Do not make raw pointer identity authoritative.
    std::unique_ptr<ExtrusionEntity> clone(entity->clone());
    auto* original = entity;
    entity = clone.get();
    const bool stale = valid();
    record.entity = entity;
    const bool rebound = valid();
    record.entity = entity = original;
    CHECK_FALSE(stale);
    CHECK(rebound);
    REQUIRE(valid());
    change_batch_layer_width(layer);
    CHECK_FALSE(valid());
}

TEST_CASE("Layer export keeps current geometry and configuration checks fresh",
          "[TreeProgram][TreeValidationBatch]")
{
    const int mutation = GENERATE(0, 1, 2, 3);
    INFO("current width / seam policy / replaced receipt / removed anchor: " << mutation);
    NativeContinuityFixture fixture;
    prepare_batch_fixture(fixture);
    TreeValidationBatch batch;
    REQUIRE(batch_program_valid(fixture));
    if (mutation == 0) change_batch_layer_width(*fixture.receiver);
    else if (mutation == 1) {
        for (const auto& region : fixture.object->all_regions())
            const_cast<PrintRegionConfig&>(region.get().config()).seam_gap = ConfigOptionFloatOrPercent(15., true);
    } else if (mutation == 2) fixture.receiver->tree_receiver_metadata->native_continuity.reset();
    else {
        fixture.object->clear_support_layers();
    }
    if (mutation != 3) CHECK_FALSE(batch_program_valid(fixture));
    CHECK_THROWS_AS(batch.validate_before_publish(), std::logic_error);
}

TEST_CASE("Layer export failure is not cached and separate sources retain their identity",
          "[TreeProgram][TreeValidationBatch]")
{
    NativeContinuityFixture first, second;
    prepare_batch_fixture(first);
    prepare_batch_fixture(second);
    TreeValidationBatch batch;
    REQUIRE(batch_program_valid(first));
    const auto original_width = dynamic_cast<ExtrusionLoop*>(
        dynamic_cast<ExtrusionEntityCollection*>(second.foundation->support_fills.entities.front())->entities.front())->paths.front().width;
    change_batch_layer_width(*second.foundation);
    CHECK_FALSE(batch_program_valid(second));
    auto* loop = dynamic_cast<ExtrusionLoop*>(
        dynamic_cast<ExtrusionEntityCollection*>(second.foundation->support_fills.entities.front())->entities.front());
    loop->paths.front().width = original_width;
    REQUIRE(batch_program_valid(second));
    const auto& program = first.program(*first.receiver);
    CHECK_FALSE(validate_tree_receiver_program(*second.object, *first.receiver, program.program_id,
        program.source_generation, program.geometry_fingerprint, true));
    batch.validate_before_publish();
    // A completed batch cannot mask later changes even before its destructor.
    change_batch_layer_width(*first.foundation);
    CHECK_FALSE(batch_program_valid(first));
}

TEST_CASE("Nested layer validation and cancellation cannot leak cached success",
          "[TreeProgram][TreeValidationBatch]")
{
    NativeContinuityFixture fixture;
    prepare_batch_fixture(fixture);
    CHECK_THROWS_AS(([&] {
        TreeValidationBatch outer;
        REQUIRE(batch_program_valid(fixture));
        CHECK_THROWS_AS(([&] {
            TreeValidationBatch inner;
            REQUIRE(batch_program_valid(fixture));
            throw std::runtime_error("cancel inner layer");
        }()), std::runtime_error);
        REQUIRE(batch_program_valid(fixture));
        throw std::runtime_error("cancel outer layer");
    }()), std::runtime_error);
    change_batch_layer_width(*fixture.foundation);
    CHECK_FALSE(batch_program_valid(fixture));
    TreeValidationBatch next;
    CHECK_FALSE(batch_program_valid(fixture));
    next.validate_before_publish();
}

TEST_CASE("Unchanged native sources can be published in successive layer batches",
          "[TreeProgram][TreeValidationBatch]")
{
    NativeContinuityFixture fixture;
    prepare_batch_fixture(fixture);
    for (int layer = 0; layer < 3; ++layer) {
        TreeValidationBatch batch;
        for (int group = 0; group < 5; ++group) REQUIRE(batch_program_valid(fixture));
        batch.validate_before_publish();
    }
    REQUIRE(batch_program_valid(fixture));
}

TEST_CASE("Native research admits complete large paths while preserving cooling and reinforcement hints",
          "[TreeProgram][TreeOverhangFilter][NativeResearchRecovery]")
{
    const auto risk = GENERATE(TreeReceiverRejection::CoolingObligation,
                               TreeReceiverRejection::StructuralObligation);
    NativeContinuityFixture fixture;
    auto& layer = *fixture.receiver;
    layer.tree_receiver_metadata->regions.front().program_obligations |= risk;
    if (risk == TreeReceiverRejection::CoolingObligation)
        layer.tree_receiver_metadata->cooling_domain.regions = {rectangle(0., 0., 12., 12.)};
    const auto roots = layer.support_fills.entities;
    const double volume = layer.support_fills.total_volume();
    REQUIRE(capture_native_tree_continuity(*fixture.object, TreeProgramAdmission::NativeResearch));
    fixture.finalize();
    const auto& program = fixture.program(layer);
    CHECK(tree_receiver_has_rejection(program.raw_obligations, risk));
    CHECK(program.obligations == TreeReceiverRejection::None);
    CHECK(program.foundation_proven);
    CHECK(program.native_continuity_proofs.size() == 1);
    CHECK(validate_tree_receiver_program(*fixture.object, layer, program.program_id,
        program.source_generation, program.geometry_fingerprint));
    QualificationAudit audit;
    REQUIRE(collect_tree_receiver_programs(*fixture.object, layer, audit).size() == 1);
    const auto scope = detail::make_native_tree_stack_validation_scope(*fixture.object, layer);
    REQUIRE(scope != nullptr);
    CHECK(detail::validate_tree_receiver_program_scoped(*fixture.object, layer, program.program_id,
        program.source_generation, program.geometry_fingerprint, true, scope.get()));
    CHECK(layer.support_fills.entities == roots);
    CHECK(layer.support_fills.total_volume() == Approx(volume));
}

TEST_CASE("Nominal tree bearing permits a half-width shift and preserves grid interiors",
          "[TreeProgram][TreeOverhangFilter][TreeBearingGeometry]")
{
    const ExPolygons lower{rectangle(0., 0., 10., 10.)};
    CHECK(tree_receiver_nominal_bearing_supported(lower, lower, .4));
    CHECK(tree_receiver_nominal_bearing_supported({rectangle(.2, 0., 10.2, 10.)}, lower, .4));
    CHECK_FALSE(tree_receiver_nominal_bearing_supported({rectangle(.2001, 0., 10.2001, 10.)}, lower, .4));
    // These are nominal Base envelopes, not the sparse bead footprints. Grid
    // infill may cross its normal internal air gaps without becoming overhang.
    CHECK(tree_receiver_nominal_bearing_supported({rectangle(2., 2., 8., 8.)}, lower, .4));
}

TEST_CASE("Nominal tree bearing never hides a projecting fork hole or remote island",
          "[TreeProgram][TreeOverhangFilter][TreeBearingGeometry]")
{
    const ExPolygons lower{rectangle(0., 0., 100., 100.)};
    const ExPolygons projecting_fork = union_ex(ExPolygons{rectangle(0., 0., 100., 100.),
        rectangle(99., 50., 101., 50.1)});
    REQUIRE(projecting_fork.size() == 1);
    CHECK_FALSE(tree_receiver_nominal_bearing_supported(projecting_fork, lower, .4));
    CHECK_FALSE(tree_receiver_nominal_bearing_supported(
        {rectangle(1., 1., 99., 99.), rectangle(101., 50., 101.1, 50.1)}, lower, .4));

    auto hollow = rectangle(0., 0., 10., 10.);
    hollow.holes.push_back(rectangle(4., 4., 6., 6.).contour);
    hollow.holes.back().make_clockwise();
    CHECK(tree_receiver_nominal_bearing_supported({hollow}, {hollow}, .4));
    CHECK_FALSE(tree_receiver_nominal_bearing_supported({rectangle(4.6, 4.6, 5.4, 5.4)}, {hollow}, .4));
    CHECK_FALSE(tree_receiver_nominal_bearing_supported({rectangle(0., 0., 10., 10.)}, {hollow}, .4));
}

TEST_CASE("Nominal tree bearing requires a real nonempty domain and finite width",
          "[TreeProgram][TreeOverhangFilter][TreeBearingGeometry]")
{
    const ExPolygons domain{rectangle(0., 0., 10., 10.)};
    CHECK_FALSE(tree_receiver_nominal_bearing_supported({}, domain, .4));
    CHECK_FALSE(tree_receiver_nominal_bearing_supported(domain, {}, .4));
    CHECK_FALSE(tree_receiver_nominal_bearing_supported({ExPolygon{}}, domain, .4));
    CHECK_FALSE(tree_receiver_nominal_bearing_supported(domain, {ExPolygon{}}, .4));
    const double width = GENERATE(0., -1., std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::infinity());
    CHECK_FALSE(tree_receiver_nominal_bearing_supported(domain, domain, width));
}

TEST_CASE("A clear complete path proof can discharge a coarse cooling flag in research",
          "[TreeProgram][TreeOverhangFilter]")
{
    NativeContinuityFixture fixture;
    auto& layer = *fixture.receiver;
    layer.tree_receiver_metadata->regions.front().program_obligations |= TreeReceiverRejection::CoolingObligation;
    layer.tree_receiver_metadata->cooling_domain.regions = {rectangle(30., 30., 40., 40.)};
    REQUIRE(capture_native_tree_continuity(*fixture.object, TreeProgramAdmission::NativeResearch));
    fixture.finalize();
    const auto& program = fixture.program(layer);
    REQUIRE(program.cooling_status == TreeReceiverCoolingStatus::Clear);
    CHECK(tree_receiver_has_rejection(program.raw_obligations, TreeReceiverRejection::CoolingObligation));
    CHECK(program.obligations == TreeReceiverRejection::None);
    CHECK(validate_tree_receiver_program(*fixture.object, layer, program.program_id,
        program.source_generation, program.geometry_fingerprint));
    QualificationAudit audit;
    CHECK(collect_tree_receiver_programs(*fixture.object, layer, audit).size() == 1);
}

TEST_CASE("Research waives whole program reinforcement while standalone interiors retain strict gates",
          "[TreeProgram][TreeOverhangFilter]")
{
    const auto admission = GENERATE(TreeProgramAdmission::StrictGeometry, TreeProgramAdmission::NativeResearch);
    const auto risk = GENERATE(TreeReceiverRejection::InsufficientBearing, TreeReceiverRejection::StructuralObligation);
    ProgramFixture fixture;
    auto& lower = fixture.layer(.4, false);
    fixture.add(lower, ExtrusionLoop(square(.8f)), SupportFlushPathSource::TreeBranchShell);
    auto& current = fixture.layer(.6);
    fixture.add(current, line(3., 6., 9., 6.), SupportFlushPathSource::TreeBodyInfill);
    fixture.add(current, ExtrusionLoop(square()), SupportFlushPathSource::TreeBranchShell);
    // Only the complete native program may inherit Research admission. The
    // independent interior adapter keeps the region's strict rejection facts.
    current.tree_receiver_metadata->regions.front().program_obligations |= risk;
    std::vector<std::uint64_t> geometry;
    for (const auto* root : current.support_fills.entities)
        geometry.push_back(tree_support_entity_fingerprint(*root));
    const auto roots = current.support_fills.entities;
    const double volume = current.support_fills.total_volume();
    if (admission == TreeProgramAdmission::NativeResearch)
        REQUIRE(capture_native_tree_continuity(*fixture.object, admission));
    fixture.finalize();
    const auto& program = fixture.program(current);
    const bool rejected = admission == TreeProgramAdmission::StrictGeometry ||
        risk == TreeReceiverRejection::InsufficientBearing;
    CHECK(tree_receiver_has_rejection(program.raw_obligations, risk));
    CHECK(tree_receiver_has_rejection(program.obligations, risk) == rejected);
    CHECK(validate_tree_receiver_program(*fixture.object, current, program.program_id,
        program.source_generation, program.geometry_fingerprint) == !rejected);
    const auto* interior = tree_receiver_descriptor(current, 0);
    REQUIRE(interior != nullptr);
    CHECK(interior->generation_rejections == TreeReceiverRejection::None);
    CHECK(tree_receiver_has_rejection(tree_receiver_effective_rejections(*interior), risk));
    CHECK_FALSE(interior->detachable);
    CHECK(evaluate_tree_support_foundation(*fixture.object, current, 0) == FoundationResult::UnsupportedGeometry);
    QualificationAudit program_audit, interior_audit;
    CHECK(collect_tree_receiver_programs(*fixture.object, current, program_audit).size() == (rejected ? 0u : 1u));
    CHECK(collect_tree_support_groups(*fixture.object, current, interior_audit).empty());
    const auto reason = risk == TreeReceiverRejection::InsufficientBearing ?
        QualificationReason::TreeInsufficientBearing : QualificationReason::TreeStructuralObligation;
    CHECK(program_audit.count(reason) == (rejected ? 1u : 0u));
    CHECK(interior_audit.count(reason) == 1);
    CHECK(current.support_fills.entities == roots);
    CHECK(current.support_fills.total_volume() == Approx(volume));
    for (std::size_t i = 0; i < roots.size(); ++i)
        CHECK(tree_support_entity_fingerprint(*roots[i]) == geometry[i]);
}
