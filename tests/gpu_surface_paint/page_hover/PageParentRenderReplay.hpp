#pragma once
// Include after HeightTriangleReplay.hpp. This is a tiny real-raster regression;
// native-only scale classification selects the same cache path as the large GUI
// model, without changing facet counts, authority, budgets or renderer guards.
#include "Hooks.hpp"
#include "PageParentReuse.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/PageParentReuse.hpp"

namespace {
namespace page_parent_render_regression {
struct NativeCacheScope {
    bool previous_scale=PageHoverTest::set_native_parent_page_cache_test(true);
    bool previous_reuse=PageHoverTest::set_parent_page_reuse_for_native_test(false);
    ~NativeCacheScope() {
        PageHoverTest::set_parent_page_reuse_for_native_test(previous_reuse);
        PageHoverTest::set_native_parent_page_cache_test(previous_scale);
    }
};
struct Image {
    std::vector<uint8_t> rgba;
    std::vector<float> depth;
};
TriangleMesh mesh()
{
    auto triangles=connected_fill_mesh().its;
    const auto first=int(triangles.vertices.size());
    triangles.vertices.insert(triangles.vertices.end(),{{2.5f,3.f,0.f},{4.5f,3.f,0.f},{2.5f,5.f,0.f}});
    triangles.indices.emplace_back(first,first+1,first+2); // Visible untouched origin root.
    return TriangleMesh(triangles);
}
SurfacePaintHierarchySnapshot origin(uint32_t facets)
{
    SurfacePaintHierarchySnapshot snapshot;
    for(uint32_t facet=0;facet<facets;++facet) {
        const auto root=surface_paint_root_cell_key(facet);
        snapshot.nodes.push_back({root,SurfacePaintHierarchyNodeKind::Mixed,SurfacePaintState::Invalid});
        const std::array<uint32_t,4> colors{{2u,3u,4u,2u}};
        for(uint32_t child=0;child<4u;++child) {
            SurfacePaintCellKey key;
            require(surface_paint_child_cell_key(root,SurfacePaintChild(child),key),"parent reuse fixture logical child");
            snapshot.nodes.push_back({key,SurfacePaintHierarchyNodeKind::Uniform,SurfacePaintState(colors[child])});
        }
    }
    require(surface_paint_hierarchy_snapshot_is_valid(snapshot),"parent reuse fixture canonical mixed origin");
    return snapshot;
}
GpuPaintPersistentHierarchyGlView working_prefix(BrushPageFillFixture& fixture,bool checkpoint=true,bool default_repaint=false)
{
    GpuPaintRegionEdit edit;
    edit.base_revision=fixture.owner->current_page_baseline().revision;
    edit.cells={{{0u,1u,0u},4u},{surface_paint_root_cell_key(1u),default_repaint?0u:4u},{{2u,1u,1u},4u}};
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> segments;
    require(gpu_paint_build_region_segments(edit,uint32_t(fixture.mesh.facets_count()),segments,1u),
        "parent reuse production RegionCells segment");
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingWireAppendState append;
    GpuPaintPersistentHierarchyWorkingReport wire_report;
    for(const auto& segment:segments)
        require(gpu_paint_append_persistent_hierarchy_working_wire(segment,4u,uint32_t(fixture.mesh.facets_count()),
            wire,append,wire_report)==GpuPaintPersistentHierarchyWorkingStatus::Success,
            "parent reuse production RegionCells wire");
    require(segments.size()==3u,"parent reuse fixture needs three source-facet spans");
    auto options=fixture.options;
    options.max_segments_per_continuation_slice=options.max_segments_per_catch_up_slice=1u;
    auto& runtime=fixture.fixture.runtime;
    gpu_paint_persistent_hierarchy_working_release(runtime);
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    begin_page_runtime(runtime,fixture.source,fixture.next_stroke++,options,fixture.work,report);
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(30);
    for(;;) {
        require(std::chrono::steady_clock::now()<deadline,"parent reuse WORK prefix deadline");
        check_status(gpu_paint_persistent_hierarchy_working_poll(runtime,report),"parent reuse WORK prefix poll");
        if(runtime.ready.publication_verified&&!runtime.ready.continuation_pending&&
            runtime.ready.applied_segment_count==wire.segments.size()&&runtime.ready.update_serial==1u&&
            !runtime.candidate.dispatch_pending)break;
        check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime,wire,fixture.work,1u,
            options,report),"parent reuse WORK prefix dispatch");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if(!checkpoint) {
        const auto view=gpu_paint_persistent_hierarchy_working_last_ready_view(runtime);
        require(view.resident&&view.publication_verified&&view.cow_override&&view.cow_parent_page_cache&&
            view.cow_root_override_count>0u&&view.cow_parent_page_cache->archive==
                fixture.owner->current_page_baseline().archive,
            "same-owner parent reuse needs real current COW roots over the exact frozen archive");
        return view;
    }
    // Use the same real checkpoint stage as terminal publication, but keep the
    // resulting immutable prefix private instead of sealing/publishing a Page.
    runtime.cow_checkpoint_required=true;runtime.cow_checkpoint_page_capacity_hint=0u;
    for(;;) {
        require(std::chrono::steady_clock::now()<deadline,"parent reuse immutable WORK prefix checkpoint deadline");
        check_status(gpu_paint_persistent_hierarchy_working_poll(runtime,report),"parent reuse prefix checkpoint poll");
        const auto ready=gpu_paint_persistent_hierarchy_working_last_ready_view(runtime);
        if(!runtime.cow_checkpoint_required&&!runtime.candidate.dispatch_pending&&runtime.ready.publication_verified&&
            !runtime.ready.continuation_pending&&runtime.ready.update_serial==1u&&
            runtime.ready.applied_segment_count==wire.segments.size()&&ready.cow_parent_page_cache&&
            ready.cow_root_override_count==0u&&ready.cow_override_page_count==0u)break;
        check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime,wire,fixture.work,1u,options,report),
            "parent reuse prefix checkpoint dispatch");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto view=gpu_paint_persistent_hierarchy_working_last_ready_view(runtime);
    require(view.resident&&view.publication_verified&&view.cow_override&&view.cow_parent_page_cache,
        "parent reuse needs actual verified layered WORK prefix");
    require(view.logical_hash!=fixture.owner->current_page_baseline().semantic_identity.visible_hash,
        "parent reuse prefix must differ from frozen committed painting");
    const auto* mixed=view.cow_parent_page_cache->archive->root(0u);
    const auto* uniform=view.cow_parent_page_cache->archive->root(1u);
    require(mixed&&uniform&&(mixed->node[1]&7u)==3u&&(uniform->node[1]&7u)==1u&&uniform->node[0]==(default_repaint?0u:4u),
        "parent reuse checkpoints must retain both changed mixed and changed uniform parent roots");
    require(view.cow_parent_page_cache->archive->canonical_replaced_roots.size()<
        view.cow_parent_page_cache->archive->roots.size(),"parent reuse fixture must contain an untouched explicit origin root");
    return view;
}
Image draw(HeightTriangleDisplay& display,BrushPageFillFixture& fixture,const Transform3d& camera,
    const std::array<float,4>& clip,const GpuPaintCommittedFrameBaseline& baseline,
    const GpuPaintPersistentHierarchyGlView* prefix,bool reuse)
{
    PageHoverTest::set_parent_page_reuse_for_native_test(reuse);
    display.target.clear();
    auto* shader=wxGetApp().get_shader("gpu_paint_gouraud");
    require(shader,"parent reuse actual renderer registry shader");
    shader->start_using();
    shader->set_uniform("z_range",std::array<float,2>{{-1000.f,1000.f}});
    shader->set_uniform("slope.actived",false);
    shader->set_uniform("slope.normal_z",0.f);
    const Matrix3d normal=Matrix3d::Identity();
    shader->set_uniform("slope.volume_world_normal_matrix",normal);
    shader->set_uniform("gpu_height_preview_enabled",false);
    shader->set_uniform("gpu_height_preview_z",std::array<float,2>{{0.f,0.f}});
    shader->set_uniform("uniform_color",fixture.palette.front());
    GpuPaintIndexedBodyGuides guides;guides.z_range={{-1000.f,1000.f}};
    const bool drawn=display.renderer.render_mesh(display.mesh,fixture.palette,Transform3d::Identity(),camera,
        Transform3d::Identity(),clip,false,RenderBackend::SparsePreview,false,false,0u,prefix,false,
        prefix?9001u:0u,false,nullptr,false,false,&baseline,false,&guides,false);
    require(drawn&&display.mesh.last_render_used_gpu&&!display.mesh.last_render_provisional,
        "parent reuse complete production renderer admission");
    Image image;image.rgba=display.target.pixels();
    image.depth.resize(size_t(HeightTriangleTarget::width)*HeightTriangleTarget::height);
    glBindFramebuffer(GL_READ_FRAMEBUFFER,display.target.fbo);
    glReadPixels(0,0,HeightTriangleTarget::width,HeightTriangleTarget::height,GL_DEPTH_COMPONENT,GL_FLOAT,image.depth.data());
    require(glGetError()==GL_NO_ERROR,"parent reuse full color/depth capture GL state");
    size_t visible=0;
    for(const auto value:image.depth) {
        require(std::isfinite(value),"parent reuse nonfinite depth evidence");
        visible+=value<1.f;
    }
    require(visible>20u,"parent reuse raster must contain the source surface");
    return image;
}
uint32_t require_fault_free(const HeightTriangleDisplay& display,const GpuPaintPersistentHierarchyGlView& view)
{
    const auto& query=display.mesh.hierarchy_lookup_fault_query;
    require(!display.mesh.hierarchy_lookup_fault_latched&&!query.lookup_failed&&query.id!=0u&&!query.active&&
        query.segment_count>0u&&query.segment_count<=query.max_segments&&query.segments_ended==query.segment_count&&
        query.publication_serial==view.publication_serial&&query.working_revision==view.working_revision&&
        query.logical_hash==view.logical_hash,
        "parent reuse actual lookup query must finish every segment for the current WORK tuple");
    // Full image/depth capture above has already consumed this frame's raster.
    // Read each real fault-only query without mutating its production state.
    for(uint32_t segment=0u;segment<query.segment_count;++segment) {
        const GLuint id=segment?query.segment_ids[segment-1u]:query.id;
        GLuint samples=UINT32_MAX;
        require(id!=0u,"parent reuse missing actual lookup query segment");
        glGetQueryObjectuiv(id,GL_QUERY_RESULT,&samples);
        require(glGetError()==GL_NO_ERROR&&samples==0u,
            "parent reuse actual current lookup probe reported a failed fragment or query error");
    }
    return query.segment_count;
}
size_t checkpoint_negative_replay(const GpuPaintCanonicalPageBaseline& baseline,const GpuPaintWorkingPageArchive& current)
{
    size_t rejected=0u;
    const auto reject=[&](auto mutate) {
        auto changed=std::make_shared<GpuPaintWorkingPageArchive>(current);mutate(*changed);
        const auto proof=Slic3r::GUI::page_parent_checkpoint_delta(baseline,*changed);
        require(!proof.accepted&&proof.metadata_units<=65536u,"unsafe or unbounded checkpoint delta admitted");++rejected;
    };
    const auto wrong_base=std::make_shared<const GpuPaintWorkingPageArchive>(*baseline.archive);
    reject([](auto& a){a.checkpoint_base.reset();});
    reject([&](auto& a){a.checkpoint_base=wrong_base;});
    reject([](auto& a){++a.source_page_capacity;});
    reject([](auto& a){a.checkpoint_changed_root_indices.clear();});
    reject([](auto& a){a.checkpoint_changed_root_indices.erase(a.checkpoint_changed_root_indices.begin()+1);});
    reject([](auto& a){std::reverse(a.checkpoint_changed_root_indices.begin(),a.checkpoint_changed_root_indices.end());});
    reject([](auto& a){a.checkpoint_changed_root_indices.push_back(a.checkpoint_changed_root_indices.back());});
    reject([](auto& a){a.checkpoint_changed_root_indices.back()=uint32_t(a.roots.size());});
    reject([](auto& a){a.checkpoint_changed_root_indices.resize(65537u,0u);});
    reject([](auto& a){a.roots[3u].node[0]^=1u;}); // Not in the three-root delta.
    reject([](auto& a){auto directory=std::make_shared<GpuPaintArchiveRootDirectoryPage>(*a.root_directory[0]);
        (*directory)[3u]=UINT32_MAX;a.root_directory[0]=std::move(directory);});
    reject([](auto& a){a.blocks[0]=std::make_shared<const GpuPaintWorkingPageArchive::Block>();});
    reject([](auto& a){a.page_semantic_tree.reset();});
    require(Slic3r::GUI::page_parent_checkpoint_delta(baseline,current).accepted,
        "checkpoint malformed probes changed the retained producer archive");
    return rejected;
}
void enable(HeightTriangleDisplay& display,const BrushPageFillFixture& fixture)
{
    const auto page=fixture.owner->current_page_baseline();
    const auto staged=fixture.source->staged_page_baseline();
    require(page.valid()&&page.page_authority&&page.receipt==staged.receipt&&page.archive==staged.archive&&
        page.revision==staged.revision&&page.semantic_identity==staged.semantic_identity&&
        fixture.source->matches(page.revision,page.semantic_identity)&&
        display.mesh.mesh_revision==page.revision.mesh_revision&&display.mesh.domain_revision==page.revision.domain_revision,
        "parent reuse renderer enablement must earn the real Page/source restore contract");
    // init_mesh_resources starts disabled; the real painter enables after this
    // exact authority/source restore contract, not after a fixture flag alone.
    display.mesh.enabled_for_mesh=true;
}

GpuPaintPersistentHierarchyWorkingWire region_wire(const BrushPageFillFixture& fixture,const GpuPaintRegionEdit& edit)
{
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> segments;
    require(gpu_paint_build_region_segments(edit,uint32_t(fixture.mesh.facets_count()),segments,1u),
        "dead-slot production RegionCells segments");
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingWireAppendState append;
    GpuPaintPersistentHierarchyWorkingReport report;
    for(const auto& segment:segments)
        require(gpu_paint_append_persistent_hierarchy_working_wire(segment,4u,uint32_t(fixture.mesh.facets_count()),
            wire,append,report)==GpuPaintPersistentHierarchyWorkingStatus::Success,"dead-slot production RegionCells wire");
    return wire;
}

GpuPaintPersistentHierarchyGlView private_checkpoint(BrushPageFillFixture& fixture,const GpuPaintRegionEdit& edit)
{
    const auto wire=region_wire(fixture,edit);
    auto& runtime=fixture.fixture.runtime;
    gpu_paint_persistent_hierarchy_working_release(runtime);
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    begin_page_runtime(runtime,fixture.source,fixture.next_stroke++,fixture.options,fixture.work,report);
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(30);
    for(;;) {
        require(std::chrono::steady_clock::now()<deadline,"dead-slot actual WORK deadline");
        check_status(gpu_paint_persistent_hierarchy_working_poll(runtime,report),"dead-slot actual WORK poll");
        if(runtime.ready.publication_verified&&!runtime.ready.continuation_pending&&
            runtime.ready.applied_segment_count==wire.segments.size()&&runtime.ready.update_serial==1u&&
            !runtime.candidate.dispatch_pending)break;
        check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime,wire,fixture.work,1u,fixture.options,report),
            "dead-slot actual WORK dispatch");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    runtime.cow_checkpoint_required=true;runtime.cow_checkpoint_page_capacity_hint=0u;
    for(;;) {
        require(std::chrono::steady_clock::now()<deadline,"dead-slot actual checkpoint deadline");
        check_status(gpu_paint_persistent_hierarchy_working_poll(runtime,report),"dead-slot actual checkpoint poll");
        const auto view=gpu_paint_persistent_hierarchy_working_last_ready_view(runtime);
        if(!runtime.cow_checkpoint_required&&!runtime.candidate.dispatch_pending&&runtime.ready.publication_verified&&
            !runtime.ready.continuation_pending&&runtime.ready.update_serial==1u&&
            runtime.ready.applied_segment_count==wire.segments.size()&&view.cow_parent_page_cache&&
            view.cow_root_override_count==0u&&view.cow_override_page_count==0u)return view;
        check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime,wire,fixture.work,1u,fixture.options,report),
            "dead-slot actual checkpoint dispatch");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

template<class T> struct RestoreTestMetadata {
    T& live;T saved;
    explicit RestoreTestMetadata(T& value):live(value),saved(std::move(value)){}
    ~RestoreTestMetadata(){live=std::move(saved);}
    RestoreTestMetadata(const RestoreTestMetadata&)=delete;
    RestoreTestMetadata& operator=(const RestoreTestMetadata&)=delete;
};

nlohmann::json dead_slot_replay(GLuint work,GLuint publish,const Transform3d& camera,const std::array<float,4>& clip)
{
    BrushPageFillFixture fixture(work,publish,mesh());
    fixture.source=height_triangle_reference_source(origin(4u),4u,work,publish,fixture.options);
    fixture.owner=fixture.source->canonical_store_owner();
    fixture.brush(true); // Real GPU brush creates private mixed pages on root 2.
    const auto brushed=fixture.owner->current_page_baseline();
    GpuPaintRegionEdit clear;clear.base_revision=brushed.revision;
    clear.cells={{surface_paint_root_cell_key(2u),0u}};
    fixture.commit_wire(region_wire(fixture,clear),GpuPaintCanonicalPageAuthorityOperation::RegionCells);
    const auto baseline=fixture.owner->current_page_baseline();
    const auto history=fixture.owner->history_cursor(),history_size=fixture.owner->history_size();
    const auto painting=fixture.snapshot();
    uint32_t retired_slot=UINT32_MAX;
    require(baseline.valid()&&baseline.page_authority&&baseline.archive->page_visit_counts_valid&&
        baseline.archive->block_root_references.size()==baseline.archive->blocks.size()&&
        baseline.archive->block_page_visits.size()==baseline.archive->blocks.size(),"dead-slot exact baseline reference directories");
    for(uint32_t slot=0u;slot<brushed.archive->blocks.size();++slot)
        if(brushed.archive->blocks[slot]&&!baseline.archive->has_block(slot)&&
            baseline.archive->block_root_references[slot]==0u&&baseline.archive->block_page_visits[slot]==0u)
            retired_slot=slot;
    const auto* default_root=baseline.archive->root(2u);
    require(retired_slot!=UINT32_MAX&&default_root&&(default_root->node[1]&7u)==1u&&default_root->node[0]==0u,
        "real uniform/default publication must retire an actual brush Page provider");
    GpuPaintCommittedFrameBaseline frame;
    frame.page_owner=fixture.source;frame.view=fixture.source->view();frame.revision=fixture.source->revision();
    frame.default_state=baseline.default_state;
    HeightTriangleDisplay control(fixture),candidate(fixture);enable(control,fixture);enable(candidate,fixture);
    const auto before=draw(control,fixture,camera,clip,frame,nullptr,false);
    (void)draw(candidate,fixture,camera,clip,frame,nullptr,false);
    GpuPaintRegionEdit partial;partial.base_revision=baseline.revision;
    partial.cells={{{2u,1u,0u},4u}};
    const auto current=private_checkpoint(fixture,partial);
    require(current.resident&&current.publication_verified&&current.cow_parent_page_cache,
        "dead-slot actual private checkpoint must be published to its renderer cache");
    const auto& archive=*current.cow_parent_page_cache->archive;
    const auto proof=Slic3r::GUI::page_parent_checkpoint_delta(baseline,archive);
    require(archive.checkpoint_base.lock()==baseline.archive&&archive.checkpoint_changed_root_indices.size()==1u&&
        archive.blocks.size()==baseline.archive->blocks.size()&&archive.blocks[retired_slot]&&archive.has_block(retired_slot)&&
        proof.accepted&&proof.reused_dead_slots>0u&&proof.metadata_units<=65536u,
        "real partial RegionCells must reuse the retired physical slot and earn the checkpoint delta proof");
    size_t rejected=0u;
    auto& mutable_base=const_cast<GpuPaintWorkingPageArchive&>(*baseline.archive);
    const auto reject_counts=[&] {
        const auto invalid=Slic3r::GUI::page_parent_checkpoint_delta(baseline,archive);
        require(!invalid.accepted&&std::string(invalid.reason)=="dead_slot_counts"&&invalid.metadata_units<=65536u,
            "claimed dead slot with invalid/nonzero reference evidence admitted");++rejected;
    };
    {RestoreTestMetadata<bool> restore(mutable_base.page_visit_counts_valid);mutable_base.page_visit_counts_valid=false;reject_counts();}
    {RestoreTestMetadata<uint32_t> restore(mutable_base.block_root_references[retired_slot]);
        mutable_base.block_root_references[retired_slot]=1u;reject_counts();}
    {RestoreTestMetadata<uint64_t> restore(mutable_base.block_page_visits[retired_slot]);
        mutable_base.block_page_visits[retired_slot]=1u;reject_counts();}
    {RestoreTestMetadata<decltype(mutable_base.block_root_references)> restore(mutable_base.block_root_references);reject_counts();}
    {RestoreTestMetadata<decltype(mutable_base.block_page_visits)> restore(mutable_base.block_page_visits);reject_counts();}
    auto replaced=std::make_shared<GpuPaintWorkingPageArchive>(archive);
    replaced->blocks[0u]=std::make_shared<const GpuPaintWorkingPageArchive::Block>();
    require(baseline.archive->has_block(0u)&&!Slic3r::GUI::page_parent_checkpoint_delta(baseline,*replaced).accepted,
        "dead-slot exception must still reject replacement of a live baseline provider");++rejected;replaced.reset();
    require(Slic3r::GUI::page_parent_checkpoint_delta(baseline,archive).accepted,
        "dead-slot malformed evidence probes failed to restore the immutable baseline metadata");
    const auto expected=draw(control,fixture,camera,clip,frame,&current,false);
    const auto counters_before=PageHoverTest::page_parent_draw_evidence;
    const auto actual=draw(candidate,fixture,camera,clip,frame,&current,true);
    const auto counters_after=PageHoverTest::page_parent_draw_evidence;
    const auto segments=require_fault_free(candidate,current);
    require(counters_after.full_skips==counters_before.full_skips&&counters_after.prepare_calls>counters_before.prepare_calls&&
        counters_after.visible_roots-counters_before.visible_roots==1u&&counters_after.probe_roots-counters_before.probe_roots==1u&&
        actual.rgba==expected.rgba&&actual.depth==expected.depth&&actual.rgba!=before.rgba,
        "dead-slot checkpoint must really prepare/probe/draw its one changed root with identical full RGBA/depth");
    const auto& face=fixture.mesh.its.indices[2u];
    const Vec3d a=fixture.mesh.its.vertices[face[0]].cast<double>(),b=fixture.mesh.its.vertices[face[1]].cast<double>(),
        c=fixture.mesh.its.vertices[face[2]].cast<double>();
    const auto color_at=[&](const Image& image,const Vec3d& point) {
        const Vec3d projected=camera*point;
        const int x=int(std::floor((projected.x()+1.)*.5*HeightTriangleTarget::width));
        const int y=int(std::floor((projected.y()+1.)*.5*HeightTriangleTarget::height));
        require(x>=0&&x<HeightTriangleTarget::width&&y>=0&&y<HeightTriangleTarget::height,"dead-slot source witness outside raster");
        const size_t pixel=size_t(y)*HeightTriangleTarget::width+size_t(x),offset=pixel*4u;
        require(image.depth[pixel]<1.f,"dead-slot color witness must be visible");
        return std::array<uint32_t,3>{{image.rgba[offset],image.rgba[offset+1u],image.rgba[offset+2u]}};
    };
    const auto green=[](const auto& color){return color[1]>color[0]+16u&&color[1]>color[2]+16u;};
    const auto blue=[](const auto& color){return color[2]>color[0]+16u&&color[2]>color[1]+16u;};
    const Vec3d changed_point=(a*4.+b+c)/6.,default_point=(a+b+c)/3.;
    require(green(color_at(before,changed_point))&&blue(color_at(expected,changed_point))&&blue(color_at(actual,changed_point))&&
        green(color_at(before,default_point))&&green(color_at(expected,default_point))&&green(color_at(actual,default_point)),
        "dead-slot partial fill must independently replace green by blue while retaining its default-green remainder");
    require(fixture.owner->current_page_baseline().receipt==baseline.receipt&&fixture.owner->history_cursor()==history&&
        fixture.owner->history_size()==history_size&&fixture.snapshot()==painting,"dead-slot replay changed authority/history");
    return {{"passed",true},{"actual_gpu_brush_default_partial_sequence",true},{"retired_slot",retired_slot},
        {"reused_dead_slots",proof.reused_dead_slots},{"metadata_units",proof.metadata_units},{"malformed_rejections",rejected},
        {"parent_prepares",counters_after.prepare_calls-counters_before.prepare_calls},{"parent_visible_roots",1u},
        {"parent_probe_roots",1u},{"lookup_probe_segments",segments},{"lookup_failed_samples",0u},
        {"full_rgba_bytes_equal",true},{"full_depth_samples_equal",true},{"independent_blue_and_default_green",true},
        {"source_and_history_unchanged",true}};
}
} // namespace page_parent_render_regression

nlohmann::json page_parent_render_replay(GLuint work,GLuint publish,const char* resources,
    const std::filesystem::path& isolated_data)
{
    HeightTriangleHiddenApp app(resources,isolated_data);
    page_parent_render_regression::NativeCacheScope scope;
    BrushPageFillFixture fixture(work,publish,page_parent_render_regression::mesh());
    fixture.source=height_triangle_reference_source(page_parent_render_regression::origin(4u),4u,work,publish,fixture.options);
    fixture.owner=fixture.source->canonical_store_owner();
    fixture.brush(true); // Frozen Page successor already differs from origin.
    const auto frozen=fixture.owner->current_page_baseline();
    const auto history=fixture.owner->history_cursor(),history_size=fixture.owner->history_size();
    const auto value=fixture.snapshot();
    GpuPaintCommittedFrameBaseline baseline;
    baseline.page_owner=fixture.source;baseline.view=fixture.source->view();
    baseline.revision=fixture.source->revision();baseline.default_state=frozen.default_state;
    HeightTriangleDisplay old_path(fixture),reused(fixture);
    page_parent_render_regression::enable(old_path,fixture);
    page_parent_render_regression::enable(reused,fixture);
    Transform3d camera=Transform3d::Identity();
    camera.linear()*=.24;camera.translation()=Vec3d(-.84,-.6,0.);
    const std::array<float,4> unclipped{{0.f,0.f,0.f,1.f}};
    const auto before=page_parent_render_regression::draw(old_path,fixture,camera,unclipped,baseline,nullptr,false);
    (void)page_parent_render_regression::draw(reused,fixture,camera,unclipped,baseline,nullptr,false);
    require(old_path.mesh.hover_frame_cache_valid&&reused.mesh.hover_frame_cache_valid&&
        old_path.mesh.hover_frame_cache_source_surface_depth&&reused.mesh.hover_frame_cache_source_surface_depth,
        "parent reuse needs actual complete source-surface frozen frame caches");
    auto rows=nlohmann::json::array();
    {
        const auto live=page_parent_render_regression::working_prefix(fixture,false);
        const auto witness=PageHoverTest::parent_page_reuse_hits();
        const auto before_control=PageHoverTest::page_parent_draw_evidence;
        const auto expected=page_parent_render_regression::draw(old_path,fixture,camera,unclipped,baseline,&live,false);
        const auto control=PageHoverTest::page_parent_draw_evidence;
        require(PageHoverTest::parent_page_reuse_hits()==witness&&
            control.prepare_calls>before_control.prepare_calls&&control.visible_roots>before_control.visible_roots,
            "same-owner control must really prepare and draw its parent roots");
        const auto control_probe_segments=page_parent_render_regression::require_fault_free(old_path,live);
        const auto actual=page_parent_render_regression::draw(reused,fixture,camera,unclipped,baseline,&live,true);
        const auto accepted=PageHoverTest::parent_page_reuse_hits();
        const auto evidence=PageHoverTest::page_parent_draw_evidence;
        require(accepted>witness&&evidence.full_skips>control.full_skips&&
            evidence.prepare_calls==control.prepare_calls&&evidence.visible_roots==control.visible_roots&&
            evidence.probe_roots==control.probe_roots&&evidence.current_visible_roots>control.current_visible_roots&&
            evidence.current_probe_roots>control.current_probe_roots,
            "same-owner cached Page must skip every parent prepare/probe/draw while drawing real current COW roots");
        const auto actual_probe_segments=page_parent_render_regression::require_fault_free(reused,live);
        require(actual.rgba==expected.rgba&&actual.depth==expected.depth&&actual.rgba!=before.rgba,
            "same-owner parent skip changed a full RGBA/depth sample or lost the actual current edit");
        require(fixture.owner->current_page_baseline().receipt==frozen.receipt&&
            fixture.owner->history_cursor()==history&&fixture.owner->history_size()==history_size&&fixture.snapshot()==value,
            "same-owner parent skip modified authority/history");
        rows.push_back({{"name","same_owner_current_cow"},{"full_rgba_bytes_equal",true},{"full_depth_samples_equal",true},
            {"reuse_hit_delta",accepted-witness},{"full_skip_delta",evidence.full_skips-control.full_skips},
            {"control_parent_prepares",control.prepare_calls-before_control.prepare_calls},
            {"control_parent_visible_roots",control.visible_roots-before_control.visible_roots},
            {"parent_prepares",evidence.prepare_calls-control.prepare_calls},
            {"parent_visible_roots",evidence.visible_roots-control.visible_roots},
            {"parent_probe_roots",evidence.probe_roots-control.probe_roots},
            {"current_visible_roots",evidence.current_visible_roots-control.current_visible_roots},
            {"current_probe_roots",evidence.current_probe_roots-control.current_probe_roots},
            {"control_lookup_probe_segments",control_probe_segments},{"lookup_probe_segments",actual_probe_segments},
            {"lookup_failed_samples",0u},
            {"source_and_history_unchanged",true},{"passed",true}});
    }
    const auto prefix=page_parent_render_regression::working_prefix(fixture);
    require(prefix.cow_parent_page_cache->archive!=frozen.archive,
        "checkpoint prefix regression must exercise a different immutable parent archive");
    const auto checkpoint_proof=Slic3r::GUI::page_parent_checkpoint_delta(frozen,*prefix.cow_parent_page_cache->archive);
    require(prefix.cow_parent_page_cache->archive->checkpoint_base.lock()==frozen.archive&&
        prefix.cow_parent_page_cache->archive->checkpoint_changed_root_indices.size()==3u&&checkpoint_proof.accepted,
        "real checkpoint prefix must earn the exact-ancestor three-root COW metadata proof");
    const auto malformed_rejections=page_parent_render_regression::checkpoint_negative_replay(frozen,*prefix.cow_parent_page_cache->archive);
    for(uint32_t index=0;index<4u;++index) {
        Transform3d view=camera;
        if(index>=2u)view.translation().x()+=.08;
        const auto clip=index==3u?std::array<float,4>{{1.f,0.f,0.f,-1.f}}:unclipped;
        const auto old_capture=old_path.mesh.hover_frame_cache_capture_count;
        const auto new_capture=reused.mesh.hover_frame_cache_capture_count;
        const auto old_hits=old_path.mesh.hover_frame_cache_hit_count,new_hits=reused.mesh.hover_frame_cache_hit_count;
        const auto witness=PageHoverTest::parent_page_reuse_hits();
        const auto expected=page_parent_render_regression::draw(old_path,fixture,view,clip,baseline,&prefix,false);
        require(PageHoverTest::parent_page_reuse_hits()==witness,"old-path control consumed test Page parent reuse");
        const auto before_reuse=PageHoverTest::page_parent_draw_evidence;
        const auto actual=page_parent_render_regression::draw(reused,fixture,view,clip,baseline,&prefix,true);
        const auto accepted=PageHoverTest::parent_page_reuse_hits();
        const auto evidence=PageHoverTest::page_parent_draw_evidence;
        require(accepted>witness&&old_path.mesh.hover_frame_cache_hit_count>old_hits&&
            reused.mesh.hover_frame_cache_hit_count>new_hits,"actual production draw did not consume cached Page parent proof");
        require(evidence.full_skips==before_reuse.full_skips&&evidence.prepare_calls>before_reuse.prepare_calls&&
            evidence.visible_roots>before_reuse.visible_roots,
            "different-archive checkpoint prefix must retain actual parent preparation/draw");
        require(actual.rgba==expected.rgba&&actual.depth==expected.depth,
            "parent Page reuse changed an actual RGBA byte or full source-surface depth sample");
        if(index==0u)require(actual.rgba!=before.rgba,"parent Page comparison accidentally retained pre-fill colors");
        if(index>=2u)require(old_path.mesh.hover_frame_cache_capture_count>old_capture&&
            reused.mesh.hover_frame_cache_capture_count>new_capture,"camera/clip change failed to invalidate frozen framebuffer");
        require(fixture.owner->current_page_baseline().receipt==frozen.receipt&&
            fixture.owner->history_cursor()==history&&fixture.owner->history_size()==history_size&&
            fixture.snapshot()==value,"parent Page renderer modified paint authority or history");
        rows.push_back({{"name",index==0u?"working_prefix":index==1u?"repeat_prefix":index==2u?"camera_change":"clip_change"},
            {"full_rgba_bytes_equal",true},{"full_depth_samples_equal",true},{"reuse_hit_delta",accepted-witness},
            {"full_skip_delta",evidence.full_skips-before_reuse.full_skips},
            {"parent_prepares",evidence.prepare_calls-before_reuse.prepare_calls},
            {"parent_visible_roots",evidence.visible_roots-before_reuse.visible_roots},
            {"parent_probe_roots",evidence.probe_roots-before_reuse.probe_roots},
            {"source_and_history_unchanged",true},{"passed",true}});
    }
    // Independent renderer instances have no certificate for any earlier WORK
    // tuple. Warm P0 first, then require a fresh real probe of this checkpoint.
    HeightTriangleDisplay default_control(fixture),default_reused(fixture);
    page_parent_render_regression::enable(default_control,fixture);
    page_parent_render_regression::enable(default_reused,fixture);
    const auto frozen_default=page_parent_render_regression::draw(default_control,fixture,camera,unclipped,baseline,nullptr,false);
    const auto frozen_default_reused=page_parent_render_regression::draw(default_reused,fixture,camera,unclipped,baseline,nullptr,false);
    require(frozen_default.rgba==frozen_default_reused.rgba&&frozen_default.depth==frozen_default_reused.depth,
        "fresh default replay controls must begin with the same actual frozen Page image");
    const auto erased=page_parent_render_regression::working_prefix(fixture,true,true);
    const auto erased_proof=Slic3r::GUI::page_parent_checkpoint_delta(frozen,*erased.cow_parent_page_cache->archive);
    require(erased_proof.accepted&&erased.cow_parent_page_cache->archive->checkpoint_base.lock()==frozen.archive&&
        erased.cow_parent_page_cache->archive->checkpoint_changed_root_indices.size()==3u,
        "uniform/default checkpoint must retain the exact three-root producer delta");
    const auto expected_default=page_parent_render_regression::draw(default_control,fixture,camera,unclipped,baseline,&erased,false);
    const auto checkpoint_before=PageHoverTest::page_parent_draw_evidence;
    const auto actual_default=page_parent_render_regression::draw(default_reused,fixture,camera,unclipped,baseline,&erased,true);
    const auto checkpoint_after=PageHoverTest::page_parent_draw_evidence;
    size_t rgba_differences=0u,depth_differences=0u;
    for(size_t index=0u;index<actual_default.rgba.size();++index)
        rgba_differences+=actual_default.rgba[index]!=expected_default.rgba[index];
    for(size_t index=0u;index<actual_default.depth.size();++index)
        depth_differences+=actual_default.depth[index]!=expected_default.depth[index];
    const auto& face=fixture.mesh.its.indices[1u];
    const Vec3d centroid=(fixture.mesh.its.vertices[face[0]].cast<double>()+
        fixture.mesh.its.vertices[face[1]].cast<double>()+fixture.mesh.its.vertices[face[2]].cast<double>())/3.;
    const Vec3d projected=camera*centroid;
    const int witness_x=int(std::floor((projected.x()+1.)*.5*HeightTriangleTarget::width));
    const int witness_y=int(std::floor((projected.y()+1.)*.5*HeightTriangleTarget::height));
    require(witness_x>=0&&witness_x<HeightTriangleTarget::width&&witness_y>=0&&witness_y<HeightTriangleTarget::height,
        "uniform default witness must project inside the actual framebuffer");
    const size_t witness_pixel=size_t(witness_y)*HeightTriangleTarget::width+size_t(witness_x);
    const auto color_at=[&](const page_parent_render_regression::Image& image) {
        const auto offset=witness_pixel*4u;
        return std::array<uint32_t,4>{{image.rgba[offset],image.rgba[offset+1u],image.rgba[offset+2u],image.rgba[offset+3u]}};
    };
    const auto green=[](const std::array<uint32_t,4>& color){return color[1]>color[0]+16u&&color[1]>color[2]+16u;};
    const auto old_color=color_at(frozen_default),expected_color=color_at(expected_default),actual_color=color_at(actual_default);
    const nlohmann::json diagnostic{{"full_skip_delta",checkpoint_after.full_skips-checkpoint_before.full_skips},
        {"parent_prepares",checkpoint_after.prepare_calls-checkpoint_before.prepare_calls},
        {"parent_visible_roots",checkpoint_after.visible_roots-checkpoint_before.visible_roots},
        {"parent_probe_roots",checkpoint_after.probe_roots-checkpoint_before.probe_roots},
        {"current_visible_roots",checkpoint_after.current_visible_roots-checkpoint_before.current_visible_roots},
        {"current_probe_roots",checkpoint_after.current_probe_roots-checkpoint_before.current_probe_roots},
        {"metadata_units",erased_proof.metadata_units},{"rgba_difference_bytes",rgba_differences},
        {"depth_difference_samples",depth_differences},{"witness_pixel",{witness_x,witness_y}},
        {"frozen_witness_rgba",old_color},{"control_witness_rgba",expected_color},{"candidate_witness_rgba",actual_color},
        {"candidate_witness_depth",actual_default.depth[witness_pixel]},
        {"query_segment_count",default_reused.mesh.hierarchy_lookup_fault_query.segment_count},
        {"query_segments_ended",default_reused.mesh.hierarchy_lookup_fault_query.segments_ended},
        {"query_completed",default_reused.mesh.hierarchy_lookup_fault_query.completed}};
    std::cout<<"PageParentCheckpointDefault "<<diagnostic.dump()<<std::endl;
    const auto default_probe_segments=page_parent_render_regression::require_fault_free(default_reused,erased);
    require(checkpoint_after.full_skips==checkpoint_before.full_skips,"checkpoint delta incorrectly skipped the entire parent");
    require(checkpoint_after.prepare_calls>checkpoint_before.prepare_calls,"checkpoint delta omitted actual parent preparation");
    require(checkpoint_after.visible_roots-checkpoint_before.visible_roots==3u,"checkpoint delta must visibly draw exactly three parent roots");
    require(checkpoint_after.probe_roots-checkpoint_before.probe_roots==3u,"fresh checkpoint delta must actually probe exactly three parent roots");
    require(rgba_differences==0u&&depth_differences==0u,"checkpoint delta changed a control RGBA byte or full depth sample");
    require(!green(old_color)&&green(expected_color)&&green(actual_color)&&actual_default.depth[witness_pixel]<1.f,
        "uniform default root must independently repaint its former non-green centroid to visible green");
    require(fixture.owner->current_page_baseline().receipt==frozen.receipt&&
        fixture.owner->history_cursor()==history&&fixture.owner->history_size()==history_size&&fixture.snapshot()==value,
        "default checkpoint replay modified authority/history");
    rows.push_back({{"name","checkpoint_uniform_default"},{"full_rgba_bytes_equal",true},{"full_depth_samples_equal",true},
        {"checkpoint_manifest_roots",3u},{"metadata_units",erased_proof.metadata_units},
        {"parent_prepares",checkpoint_after.prepare_calls-checkpoint_before.prepare_calls},
        {"parent_visible_roots",checkpoint_after.visible_roots-checkpoint_before.visible_roots},
        {"parent_probe_roots",checkpoint_after.probe_roots-checkpoint_before.probe_roots},
        {"default_witness_pixel",{witness_x,witness_y}},{"default_witness_green",true},
        {"lookup_probe_segments",default_probe_segments},{"lookup_failed_samples",0u},
        {"source_and_history_unchanged",true},{"passed",true}});
    return {{"cases",rows},{"fixture_scale_classification_only",true},{"actual_source_facets",4u},
        {"dead_slot_replay",page_parent_render_regression::dead_slot_replay(work,publish,camera,unclipped)},
        {"checkpoint_malformed_rejections",malformed_rejections},{"checkpoint_metadata_units",checkpoint_proof.metadata_units},
        {"working_prefix_not_published",true},{"acceptance_complete",false}};
}
} // namespace
