// Proposed include in test_height_range_gpu_input.cpp, immediately before main.
// Component/API fixture only: no GL, Session acceptance, lease or receipt minted.
#include "slic3r/GUI/GpuSurfacePaint/Working/AcceptedHeightBuilderInput.hpp"

#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Working/AcceptedHeightTerminal.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include <wx/app.h>
#include <sstream>

static void check_i1_actual_annotation_cache_and_clip_bits_cpu()
{
    Model model;auto* object=model.add_object();auto* volume=object->add_volume(TriangleMesh(),ModelVolumeType::MODEL_PART,false,false);
    const auto& annotation=volume->surface_paint_annotation(SurfacePaintAnnotationTarget::MmuSegmentation);
    GpuPaintStrokeMeshResources cached;
    cached.authority_annotation_token_valid=true;cached.authority_annotation_token=0x13eb6265e5f6e9c6ull;
    cached.authority_annotation_token_volume_id=volume->id().id;
    cached.authority_annotation_token_commit_revision=7u;
    cached.model_annotation_timestamp=annotation.timestamp();
    const auto check=[&](bool expected,const char* message) {
        std::ostringstream out;
        const bool available=gpu_paint_i1_history_annotation_cache(out,cached,volume->id().id,annotation.timestamp());
        require(available==expected,message);
        require((out.str().find(" i1_annotation_cache_token=")!=std::string::npos)==expected,
            "I1 failed cache guard must omit token payload rather than synthesize zero");
        if(expected)require(out.str().find(" i1_annotation_cache_commit=0000000000000007")!=std::string::npos,
            "I1 cache commit is its actual epoch, independent of the later Page target");
    };
    check(true,"I1 actual resource cache epoch and annotation timestamp match");
    cached.authority_annotation_token_valid=false;check(false,"I1 invalid token cache unavailable");
    cached.authority_annotation_token_valid=true;cached.authority_annotation_token=0u;
    check(false,"I1 zero cached token unavailable");cached.authority_annotation_token=1u;
    ++cached.authority_annotation_token_volume_id;check(false,"I1 foreign cached volume unavailable");
    cached.authority_annotation_token_volume_id=volume->id().id;
    cached.model_annotation_timestamp=0u;check(false,"I1 unknown annotation epoch unavailable");
    cached.model_annotation_timestamp=annotation.timestamp()+1u;
    check(false,"I1 changed annotation epoch unavailable");
    const std::array<float,2> actual={{-0.001f,std::numeric_limits<float>::infinity()}};
    const auto bits=gpu_paint_i1_f32_pair_bits(actual);
    require(bits[0]==0xba83126fu && bits[1]==0x7f800000u,
        "I1 preserves actual finite ground and positive-unbounded shader f32 bits");
    std::cout << "I1AnnotationCacheAndClipBitsCPU guarded_actual_scalars=passed I1_verified=0\n";
}

static void check_i1_actual_bed_exclusion_descriptor_cpu()
{
    // Null Plater/no wx application: set_shapes updates actual CPU containers
    // and four-point cached boxes, then PartPlate::set_shape returns before GL.
    require(wxTheApp==nullptr,"I1 bed descriptor CPU fixture requires no wx application");
    Model model;
    PartPlateList list(350,350,350,nullptr,&model,ptSLA);
    Pointfs shape;shape.emplace_back(0.,0.);shape.emplace_back(350.,0.);
    shape.emplace_back(350.,350.);shape.emplace_back(0.,350.);
    Pointfs raw;raw.emplace_back(0.,0.);
    require(list.set_shapes(shape,raw,"",350.f,350.f),"I1 real CPU bed shape installed");
    const auto* plate=list.get_curr_plate();
    require(plate && !list.exclude_area_empty() && !plate->exclude_area_empty(),
        "I1 actual singleton raw exclusion remains nonempty");
    const auto one=gpu_paint_i1_observe_bed_exclusions(list,*plate);
    require(one.observed && one.counts_bounded && one.list_raw_points==1u &&
        one.plate_raw_points==1u && one.cached_derived_boxes==0u && !one.cached_color_exclusion_enabled,
        "I1 actual singleton has no complete four-point cached exclusion box");
    raw.emplace_back(10.,0.);raw.emplace_back(10.,10.);raw.emplace_back(0.,10.);
    list.set_shapes(shape,raw,"",350.f,350.f);
    const auto four=gpu_paint_i1_observe_bed_exclusions(list,*plate);
    require(four.observed && four.counts_bounded && four.list_raw_points==4u &&
        four.plate_raw_points==4u && four.cached_derived_boxes==1u,
        "I1 actual quad exclusion cannot borrow singleton no-box evidence");
    raw.resize(65u,Vec2d(0.,0.));list.set_shapes(shape,raw,"",350.f,350.f);
    const auto over=gpu_paint_i1_observe_bed_exclusions(list,*plate);
    require(over.observed && !over.counts_bounded && over.list_raw_points==65u &&
        over.plate_raw_points==65u && over.cached_derived_boxes==16u,
        "I1 descriptor retains actual over-limit counts without truncation");
    std::cout << "I1BedDescriptorCPU actual_containers_and_cached_boxes=passed descriptor_bytes="
        << sizeof(GpuPaintAcceptedHeightBedExclusions) << " context_bytes="
        << sizeof(GpuPaintAcceptedHeightContext) << " I1_verified=0\n";
}

static void check_i1_actual_height_builder_wire_cpu()
{
    require(gpu_paint_i1_opted_in(),
        "I1 actual builder/wire regression requires its registered child opt-in");
    check_i1_actual_bed_exclusion_descriptor_cpu();
    check_i1_actual_annotation_cache_and_clip_bits_cpu();
    indexed_triangle_set its;
    its.vertices = {Vec3f(-1.f,0.f,-1.f), Vec3f(1.f,0.f,4.f), Vec3f(0.f,1.f,9.f),
                    Vec3f(3.f,0.f,1.f), Vec3f(4.f,0.f,4.f), Vec3f(3.f,1.f,7.f)};
    its.indices.emplace_back(0,1,2);
    its.indices.emplace_back(3,4,5);
    TriangleMesh mesh(its);
    MeshChunkTree tree;
    PaintChunkBuildParams params;
    params.target_facets_per_chunk = 1u;
    tree.build_from_mesh(mesh,params);
    GpuPaintStrokeBrushSample sample;
    sample.cursor_type=TriangleSelector::HEIGHT_RANGE;
    sample.p0=Vec3f::Zero();sample.radius=8.f;sample.state_value=3u;
    const auto metric=make_surface_paint_transform_metric(Transform3d::Identity());
    const auto precision=surface_paint_default_precision_contract();
    auto same_height=sample;same_height.p0.x()=17.f;same_height.facet_hint=1;
    require(gpu_paint_height_samples_equivalent(sample,same_height,metric),
        "I1 reuse follows the production affine Height predicate, not all sample bytes");
    auto different_height=sample;different_height.p0.z()=.25f;
    require(!gpu_paint_height_samples_equivalent(sample,different_height,metric),
        "I1 changed affine plane cannot reuse the original builder");
    GpuPaintPersistentHierarchyWorkingSegment segment;
    GpuPaintPersistentHierarchySegmentBuildReport report;
    require(gpu_paint_build_height_range_segment(mesh,tree,metric,sample,precision,segment,report)==
        GpuPaintPersistentHierarchySegmentBuildStatus::Success,"I1 actual tiny Height builder success");
    require(segment.height_roots.size()==2u && segment.roots.empty(),"I1 actual selected compact roots");
    GpuPaintStrokeMeshResources borrowed;
    // Actual fixture sources; these two borrowed pointers grant no initialized
    // renderer, Session, authority, admission or publication state.
    borrowed.cpu_mesh=&mesh;borrowed.cpu_chunk_tree=&tree;
    GpuPaintPersistentHierarchyWorkingWire wire;
    const auto snap=gpu_paint_i1_capture_height_builder(sample,segment,report,wire,borrowed);
    require(snap.observed && snap.source_mesh_owner==uint64_t(reinterpret_cast<uintptr_t>(&mesh)) &&
        snap.source_tree_owner==uint64_t(reinterpret_cast<uintptr_t>(&tree)) && snap.source_facets==2u &&
        snap.selected_roots==2u && snap.segment_roots==2u &&
        snap.wire_segments_before==0u && snap.wire_roots_before==0u,"I1 snapshot uses actual builder source/count");
    const auto& a=snap.fixed_point;const auto& b=segment.fixed_point;
    require(a.quantum_world==b.quantum_world && a.relation_dimensions==b.relation_dimensions &&
        a.brush_end_q==b.brush_end_q && a.inside_radius_q==b.inside_radius_q &&
        a.outside_radius_q==b.outside_radius_q && a.precision_edge_limit_q==b.precision_edge_limit_q &&
        a.coordinate_error_q==b.coordinate_error_q && a.inside_proof_enabled==b.inside_proof_enabled &&
        a.max_lod==b.max_lod,"I1 snapshot must copy every actual fixed-point field");
    require(snap.coverage.pattern_version==segment.coverage.pattern_version &&
        snap.coverage.sample_count==segment.coverage.sample_count &&
        snap.coverage.coverage_radius_q==segment.coverage.coverage_radius_q &&
        snap.coverage.categorical_threshold_u16==segment.coverage.categorical_threshold_u16,
        "I1 snapshot must copy every actual coverage field");
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> batches;
    require(gpu_paint_partition_height_range_segment(std::move(segment),batches,1u) && batches.size()==2u,
        "I1 actual partition into two deterministic batches");
    GpuPaintPersistentHierarchyWorkingWireAppendState append;
    GpuPaintPersistentHierarchyWorkingReport wr;
    require(gpu_paint_append_persistent_hierarchy_working_wire(batches[0],3u,2u,wire,append,wr)==
        GpuPaintPersistentHierarchyWorkingStatus::Success,"I1 first real wire batch admitted");
    uint64_t prefix=0u,checked=0u;
    require(gpu_paint_persistent_hierarchy_working_wire_cached_prefix_hash(wire,1u,prefix),"I1 first actual cached hash");
    auto invalid=batches[1];invalid.roots.clear();invalid.height_roots.clear();
    require(gpu_paint_append_persistent_hierarchy_working_wire(invalid,3u,2u,wire,append,wr)==
        GpuPaintPersistentHierarchyWorkingStatus::EmptyRootSet && wire.segments.size()==1u && wire.roots.size()==1u,
        "I1 builder success followed by partial append is not a complete input");
    require(gpu_paint_persistent_hierarchy_working_wire_cached_prefix_hash(wire,1u,checked) && checked==prefix,
        "I1 rejected second batch preserves the real admitted prefix");
    require(gpu_paint_append_persistent_hierarchy_working_wire(batches[1],3u,2u,wire,append,wr)==
        GpuPaintPersistentHierarchyWorkingStatus::Success && wire.segments.size()==2u && wire.roots.size()==snap.segment_roots,
        "I1 complete real append has exact selected-root delta");
    require(gpu_paint_persistent_hierarchy_working_wire_cached_prefix_hash(wire,2u,prefix) &&
        gpu_paint_persistent_hierarchy_working_wire_prefix_hash(wire,2u,checked) && checked==prefix,
        "I1 existing append cache agrees with independent full validation on the tiny CPU wire");
    std::cout << "I1BuilderWireCPU actual_builder_and_append_checks=passed bridge_ordering_verified=0 I1_verified=0\n";
}
