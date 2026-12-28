// Real cube Brush/Height -> changed section plane -> Edge/SameColor native Fill.
// Old/new production APIs are selected by the shared C++17 SFINAE adapter.
#ifndef GPU_PAINT_TEST_CLIPPED_FILL_REPLAY_HPP
#define GPU_PAINT_TEST_CLIPPED_FILL_REPLAY_HPP
#include "ClippedFillAdapter.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/QueuedInputPolicy.hpp"
#include <limits>
namespace {
constexpr size_t clipped_fill_reference_nodes=2'000'000u;
using ClipPlane=TriangleSelector::ClippingPlane;
struct ClippedFillProbe:ConnectedFillProbe {
    using ConnectedFillProbe::ConnectedFillProbe;
    size_t cpu_apply(const std::vector<GpuPaintStrokeBrushSample>& seeds,const ClipPlane& clip,float angle,uint32_t target){
        std::set<int> selected;
        for(const auto& seed:seeds){
            require(legacy_leaf(seed)>=0,"original clipped bucket oracle must resolve a real source hit");
            TriangleSelector::bucket_fill_select_triangles(seed.p0,seed.facet_hint,clip,angle,true,true);
            for(size_t i=0u;i<m_triangles.size();++i)if(m_triangles[i].valid()&&!m_triangles[i].is_split()&&
                m_triangles[i].is_selected_by_seed_fill())selected.insert(int(i));
        }
        TriangleSelector::seed_fill_unselect_all_triangles();
        for(int leaf:selected)m_triangles[leaf].select_by_seed_fill();
        TriangleSelector::seed_fill_apply_on_triangles(EnforcerBlockerType(target));return selected.size();
    }
};
void clipped_fill_sample(BrushPageFillFixture& fixture,FillMetrics& metrics,const char* phase){
    metrics.sample(phase,fixture.queue.bytes(),fixture.queue.pending.size());
    metrics.checkpoints.back().paint_host_accounted_bytes=surface_paint_host_memory().stats().used_bytes;
    std::cout<<"ClippedFillMemory phase="<<phase<<" runtime_requested_gpu_bytes="
        <<gpu_paint_persistent_hierarchy_working_owned_resident_bytes(fixture.fixture.runtime)
        <<" paint_host_accounted_bytes="<<surface_paint_host_memory().stats().used_bytes
        <<" queue_bytes="<<fixture.queue.bytes()<<'\n';
}
SurfacePaintHierarchySnapshot clipped_fill_snapshot(const BrushPageFillFixture& fixture){
    const auto page=fixture.owner->current_page_baseline();SurfacePaintSparseStructuralStore projected;
    require(page.valid()&&page.receipt&&page.semantic_identity.logical_node_count<=clipped_fill_reference_nodes&&
        page.receipt->materialize_store(clipped_fill_reference_nodes,projected),"complete clipped Fill Page reference within explicit2M node bound");
    return projected.snapshot_receipt().snapshot();
}
GpuPaintStrokeBrushSample clipped_fill_source_hit(const TriangleMesh& mesh,const Vec3f& point,uint32_t target){
    GpuPaintStrokeBrushSample seed;seed.p0=seed.p1=point;seed.state_value=target;
    seed.cursor_type=TriangleSelector::SPHERE;seed.mode=GpuPaintStrokeBrushMode::Sphere;seed.radius=4.f;
    seed.dir=Vec3f(0.f,1.f,0.f);seed.facet_hint=-1;
    for(size_t i=0;i<mesh.its.indices.size();++i){
        const auto& face=mesh.its.indices[i];const Vec3d a=mesh.its.vertices[face[0]].cast<double>();
        const Vec3d u=mesh.its.vertices[face[1]].cast<double>()-a,v=mesh.its.vertices[face[2]].cast<double>()-a;
        const Vec3d q=point.cast<double>()-a,n=u.cross(v);const double d=u.squaredNorm()*v.squaredNorm()-u.dot(v)*u.dot(v);
        if(d<=0.||std::abs(n.dot(q))>1.e-8*std::max(1.,n.norm()))continue;
        const double b=(v.squaredNorm()*q.dot(u)-u.dot(v)*q.dot(v))/d;
        const double c=(u.squaredNorm()*q.dot(v)-u.dot(v)*q.dot(u))/d;
        if(std::min({1.-b-c,b,c})<0.)continue;
        seed.facet_hint=seed.seed_cell_id=int(i);seed.hit_barycentric=Vec3f(float(1.-b-c),float(b),float(c));break;
    }
    require(seed.facet_hint>=0,"cube source sample must lie on one original geometric source facet");
    require((fill_reference_source_barycentric(mesh,seed)-seed.hit_barycentric.cast<double>()).norm()<1.e-6,
        "cube input barycentrics must be independently checked, never a pre-resolved leaf");
    return seed;
}
SurfacePaintHierarchySnapshot clipped_fill_cpu_reference(const TriangleMesh& mesh,
    const TriangleSelector::TriangleSplittingData& data,const std::vector<GpuPaintStrokeBrushSample>& seeds,
    const ClipPlane& clip,float angle,uint32_t target,size_t& selected){
    const std::vector<ColorRGBA> palette{{0.f,1.f,0.f,1.f},{0.f,1.f,0.f,1.f},{1.f,1.f,0.f,1.f},
        {1.f,0.f,0.f,1.f},{0.f,0.f,1.f,1.f}};
    ClippedFillProbe oracle(mesh,palette);oracle.deserialize(data,true);selected=oracle.cpu_apply(seeds,clip,angle,target);
    GpuPaintAuthorityReloadImportRequest request;request.volume_id=99u;request.facet_count=uint32_t(mesh.facets_count());
    request.new_epoch_revision={1u,1u,1u,0u};request.structural_node_budget=clipped_fill_reference_nodes;request.allow_empty_value=true;
    GpuPaintSparseHierarchyStoreOwner imported;GpuPaintAuthorityReloadImportReport report;
    require(gpu_paint_import_authority_store_from_annotation(oracle.serialize(),request,imported,report)==
        GpuPaintAuthorityReloadImportStatus::Imported&&report.semantic_equivalence_verified,
        "original clipped CPU bucket result must import with exact complete semantic proof");
    return imported.store.snapshot_receipt().snapshot();
}
void clipped_fill_prepaint(BrushPageFillFixture& fixture,bool height,FillMetrics& metrics){
    fixture.options=gpu_paint_persistent_hierarchy_working_options_for_source(fixture.mesh.facets_count(),height,
        kGpuPaintMemoryFallbackBudgetBytes,!height,true);
    auto sample=clipped_fill_source_hit(fixture.mesh,Vec3f(15.f,0.f,17.f),2u);
    if(height){sample.cursor_type=TriangleSelector::HEIGHT_RANGE;sample.radius=8.f;sample.p0=sample.p1=Vec3f(0.f,0.f,10.f);}
    GpuPaintQueuedStroke input;input.object_id=19u;input.volume_id=99u;input.mesh_idx=0;input.mesh_revision=1u;
    input.operation=GpuPaintOperationKind::Brush;input.cursor=sample.cursor_type;input.target=2u;input.radius=sample.radius;
    input.precision=surface_paint_default_precision_contract();
    require(fixture.queue.begin(std::move(input),sample),"real cube predecessor Brush/Height queue admission");fixture.queue.seal();
    const auto queued=fixture.queue.pending.front();const auto start=std::chrono::steady_clock::now();
    GpuPaintPersistentHierarchyWorkingSegment segment;GpuPaintPersistentHierarchySegmentBuildReport build;
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> batches;
    if(height){MeshChunkTree tree;tree.build_from_mesh(fixture.mesh,PaintChunkBuildParams{});
        require(gpu_paint_build_height_range_segment(fixture.mesh,tree,make_surface_paint_transform_metric(Transform3d::Identity()),
            queued->samples.front(),queued->precision,segment,build)==GpuPaintPersistentHierarchySegmentBuildStatus::Success,
            "cube default-precision Height predecessor builder");
        GpuPaintHeightRangeBatchReport report;
        require(gpu_paint_partition_height_range_segment(std::move(segment),batches,kGpuPaintHeightRangeRootsPerBatch,
            kGpuPaintHeightRangeWorkPerBatch,&report),"cube production Height partition");
    }else{
        require(gpu_paint_build_persistent_hierarchy_working_segment(fixture.mesh,fixture.topology,fixture.geometry,
            queued->samples.front(),queued->precision,segment,build)==GpuPaintPersistentHierarchySegmentBuildStatus::Success,
            "cube default-precision Sphere predecessor builder");
        require(gpu_paint_partition_paged_brush_segment(std::move(segment),nullptr,batches),"cube production Brush partition");
    }
    GpuPaintPersistentHierarchyWorkingWire wire;GpuPaintPersistentHierarchyWorkingWireAppendState append;
    GpuPaintPersistentHierarchyWorkingReport report;
    for(const auto& batch:batches)require(gpu_paint_append_persistent_hierarchy_working_wire(batch,2u,
        uint32_t(fixture.mesh.facets_count()),wire,append,report)==GpuPaintPersistentHierarchyWorkingStatus::Success,
        "cube predecessor actual typed wire");
    clipped_fill_sample(fixture,metrics,"clipped_fill_prepaint_sealed_before_gpu");fixture.queue.executing=queued->id;
    fixture.commit_wire(wire,height?GpuPaintCanonicalPageAuthorityOperation::HeightRange:GpuPaintCanonicalPageAuthorityOperation::Brush);
    require(fixture.queue.mark_authority_committed(queued->id)&&fixture.queue.complete(queued->id)&&fixture.owner->history_size()==1u&&
        fixture.owner->page_authority_active()&&!gpu_paint_legacy_edit_preserves_page_history(fixture.owner.get()),
        "cube predecessor must be real GPU Page/history1, with CPU authority fallback still rejected");
    fixture.options=gpu_paint_persistent_hierarchy_working_options_for_source(fixture.mesh.facets_count(),false,
        kGpuPaintMemoryFallbackBudgetBytes,false,true);
    std::cout<<"ClippedFillPredecessor tool="<<(height?"height":"brush")<<" source_facets="<<fixture.mesh.facets_count()
        <<" history=1 native_page=1 default_precision=1 elapsed_ms="
        <<std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count()<<'\n';
    clipped_fill_sample(fixture,metrics,"clipped_fill_real_predecessor_committed");
}
std::vector<SurfacePaintHierarchyNodeSnapshot> clipped_fill_facet_nodes(const SurfacePaintHierarchySnapshot& snapshot,uint32_t facet){
    std::vector<SurfacePaintHierarchyNodeSnapshot> result;
    for(const auto& node:snapshot.nodes)if(node.key.facet_id==facet)result.push_back(node);return result;
}
void clipped_fill_hidden_roots_unchanged(const TriangleMesh& mesh,const SurfacePaintHierarchySnapshot& before,
    const SurfacePaintHierarchySnapshot& after,const ClipPlane& clip){
    size_t protected_roots=0u;
    for(uint32_t facet=0;facet<mesh.facets_count();++facet){
        const auto& face=mesh.its.indices[facet];bool entirely_hidden=true;
        for(int vertex:face)entirely_hidden&=clip.is_mesh_point_clipped(mesh.its.vertices[vertex]);
        if(entirely_hidden){++protected_roots;require(clipped_fill_facet_nodes(before,facet)==clipped_fill_facet_nodes(after,facet),
            "clipped distant source roots outside the seed must retain their complete original painting");}
    }
    require(protected_roots>=2u,"cube clipping witness must protect at least the two fully hidden opposite-face source roots");
}
bool clipped_fill_submit(BrushPageFillFixture& fixture,const GpuPaintStrokeBrushSample& seed,
    const ClipPlane& requested_clip,float angle,FillMetrics& metrics){
    require(fixture.queue.pending.empty()&&!fixture.queue.failed,"clipped Fill begins with an idle real queue");
    const auto before=fixture.owner->current_page_baseline();const auto history=fixture.owner->history_size(),cursor=fixture.owner->history_cursor();
    ClipPlane configured_clip=requested_clip;
    GpuPaintQueuedStroke input;input.object_id=19u;input.volume_id=99u;input.mesh_idx=0;input.mesh_revision=1u;
    input.operation=GpuPaintOperationKind::Fill;input.cursor=TriangleSelector::SPHERE;input.target=3u;input.radius=seed.radius;
    input.fill_angle=angle;input.clipping=configured_clip;
    require(fixture.queue.begin(std::move(input),seed),"actual clipped Fill queued source click");fixture.queue.seal();
    configured_clip.offset=-100.f; // Later view changes cannot alter this accepted input.
    const auto sealed=fixture.queue.pending.front();
    require(sealed->sealed&&sealed->clipping.offset==requested_clip.offset&&sealed->clipping.normal==requested_clip.normal,
        "native Fill must consume the frozen queue clipping tuple rather than current view or hover state");
    const auto start=std::chrono::steady_clock::now();const auto data=fixture.exact_selector_data();
    ClippedFillProbe selector(fixture.mesh,fixture.palette);selector.deserialize(data,true);selector.simulate_failed_hover_attempt();
    const auto selector_before=selector.serialize();const auto revision=selector.fill_region_revision(),topology=selector.fill_region_topology_revision();
    size_t selected=0u,unclipped_selected=0u;
    const auto expected=clipped_fill_cpu_reference(fixture.mesh,data,sealed->samples,sealed->clipping,angle,3u,selected);
    const auto unclipped=clipped_fill_cpu_reference(fixture.mesh,data,sealed->samples,{},angle,3u,unclipped_selected);
    clipped_fill_sample(fixture,metrics,"clipped_fill_exact_projection_and_original_cpu_oracle");
    GpuPaintRegionEdit edit;bool api=false,deferred=false;
    const auto resolve_start=std::chrono::steady_clock::now();
    require(GpuPaintTest::clipped_region(selector,sealed->clipping,api,GpuPaintOperationKind::Fill,
        sealed->samples.front().p0,sealed->samples.front().facet_hint,3u,angle,0.f,edit,&sealed->samples,&deferred)&&!deferred,
        "exact clipped Fill must resolve without a full-leaf hover graph or CPU edit fallback");
    const auto resolve_end=std::chrono::steady_clock::now();
    require(selector.serialize()==selector_before&&selector.fill_region_revision()==revision&&selector.fill_region_topology_revision()==topology&&
        selector.has_no_hover_csr()&&fixture.owner->current_page_baseline().receipt==before.receipt&&fixture.owner->history_cursor()==cursor&&
        fixture.queue.pending.front()==sealed&&!fixture.queue.failed,"readonly clipped selection must retain selector/Page/history/accepted input");
    std::cout<<"ClippedFillResolve production_clipping_api="<<api<<" angle="<<angle<<" clip_nx="<<sealed->clipping.normal.x()
        <<" clip_offset="<<sealed->clipping.offset<<" seeds="<<sealed->samples.size()<<" expected_selected_leaves="<<selected
        <<" unclipped_selected_leaves="<<unclipped_selected<<" cells="<<edit.cells.size()<<" consumed_sealed_clip=1"
        <<" resolve_ms="<<std::chrono::duration<double,std::milli>(resolve_end-resolve_start).count()<<'\n';
    fixture.queue.executing=sealed->id;
    if(edit.cells.empty()){
        require(expected==clipped_fill_snapshot(fixture)&&fixture.owner->history_size()==history&&fixture.owner->history_cursor()==cursor&&
            fixture.queue.complete(sealed->id),"clipped target noop must complete input without changing history or Page");
        clipped_fill_sample(fixture,metrics,"clipped_fill_noop_history_free");return false;
    }
    require(expected!=unclipped,"cube clipping fixture must differ from unclipped traversal, not merely carry an ignored parameter");
    edit.base_revision=before.revision;std::vector<GpuPaintPersistentHierarchyWorkingSegment> segments;
    require(gpu_paint_build_region_segments(edit,uint32_t(fixture.mesh.facets_count()),segments,1u),"clipped Fill production Region span producer");
    size_t bound=0u;std::vector<size_t> per_facet(fixture.mesh.facets_count(),0u);
    for(const auto& cell:edit.cells)++per_facet.at(cell.key.facet_id);
    for(size_t cells:per_facet)bound+=(cells+4095u)/4096u;
    require(segments.size()<=bound,"clipped Fill must retain packed span work bounds");
    GpuPaintPersistentHierarchyWorkingWire wire;GpuPaintPersistentHierarchyWorkingWireAppendState append;GpuPaintPersistentHierarchyWorkingReport report;
    for(const auto& segment:segments)require(gpu_paint_append_persistent_hierarchy_working_wire(segment,3u,uint32_t(fixture.mesh.facets_count()),
        wire,append,report)==GpuPaintPersistentHierarchyWorkingStatus::Success,"clipped Fill actual typed Region wire");
    clipped_fill_sample(fixture,metrics,"clipped_fill_region_wire_before_gpu");
    fixture.commit_wire(wire,GpuPaintCanonicalPageAuthorityOperation::RegionCells);
    const auto actual=clipped_fill_snapshot(fixture);
    if(!api&&actual!=expected){
        require(actual==unclipped,"old native output must match the original unclipped bucket, isolating the missing clipping context");
        require(false,"CLIPPED_FILL_CONTEXT_RED: actual old native Region Page is unclipped and differs from the original clipped CPU bucket oracle");
    }
    require(actual==expected&&fixture.owner->current_page_baseline().receipt->authority_operation()==GpuPaintCanonicalPageAuthorityOperation::RegionCells&&
        fixture.owner->current_page_baseline().receipt->provenance()==GpuPaintCanonicalPageReceiptProvenance::TerminalWorkingCandidate&&
        fixture.owner->history_size()==cursor+1u&&fixture.owner->history_cursor()==cursor+1u&&fixture.owner->page_authority_active()&&
        !gpu_paint_legacy_edit_preserves_page_history(fixture.owner.get()),
        "clipped native GPU result must equal the complete CPU oracle and retain Page/history authority without demotion");
    require(fixture.queue.mark_authority_committed(sealed->id)&&fixture.queue.complete(sealed->id)&&fixture.queue.pending.empty()&&!fixture.queue.failed,
        "successful clipped Fill releases its one accepted queue transaction");
    std::cout<<"ClippedFillPublished angle="<<angle<<" clip_offset="<<sealed->clipping.offset<<" production_clipping_api="<<api
        <<" snapshot_nodes="<<actual.nodes.size()<<" native_history="<<fixture.owner->history_size()<<" cpu_demotion=0 queue_paused=0"
        <<" operation_total_with_reference_ms="<<std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count()<<'\n';
    clipped_fill_sample(fixture,metrics,"clipped_fill_actual_gpu_page_published");return true;
}
void clipped_fill_navigate(BrushPageFillFixture& fixture,GpuPaintCanonicalStoreHistoryDirection direction,
    const SurfacePaintHierarchySnapshot& expected,FillMetrics& metrics){
    GpuPaintCanonicalStoreHistoryPreflight proof;GpuPaintCanonicalPageBaseline target;GpuPaintCanonicalStoreShadowReport report;
    require(fixture.owner->prepare_page_history_transition(direction,proof,target,report)==GpuPaintCanonicalStoreShadowStatus::HistoryPrepared&&
        fixture.owner->commit_history_transition(proof,report)==GpuPaintCanonicalStoreShadowStatus::HistorySwitched,"clipped Fill native Page UndoRedo");
    fixture.source=stage_current_page(fixture.owner,fixture.work,fixture.publish,fixture.options);
    require(clipped_fill_snapshot(fixture)==expected&&fixture.queue.pending.empty()&&!fixture.queue.failed,
        "clipped Fill history must restore the entire exact predecessor/terminal Page");
    clipped_fill_sample(fixture,metrics,direction==GpuPaintCanonicalStoreHistoryDirection::Undo?"clipped_fill_undo_exact":"clipped_fill_redo_exact");
}
Transform3d clipped_fill_camera(){Transform3d camera=Transform3d::Identity();camera.scale(.045);
    camera.rotate(Eigen::AngleAxisd(PI/2.,Vec3d::UnitX()));camera.translate(Vec3d(-17.5,-17.5,-17.5));return camera;}
struct ClippedFillDisplay:HeightTriangleDisplay {
    using HeightTriangleDisplay::HeightTriangleDisplay;
    std::vector<uint8_t> draw_clipped(BrushPageFillFixture& fixture,const ClipPlane& clip){
        mesh.paged_store_residency=fixture.source;
        auto* shader=wxGetApp().get_shader("gpu_paint_gouraud");require(shader,"real clipped Fill renderer registry shader");
        const std::array<float,4> plane=clip.is_active()?std::array<float,4>{{-clip.normal.x(),-clip.normal.y(),-clip.normal.z(),clip.offset}}:
            std::array<float,4>{{0.f,0.f,0.f,1.f}};
        GpuPaintIndexedBodyGuides guides;guides.z_range={{-1000.f,1000.f}};
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(30);
        for(;;){target.clear();shader->start_using();
            const bool drawn=renderer.render_page_recovery(mesh,fixture.palette,Transform3d::Identity(),clipped_fill_camera(),
                Transform3d::Identity(),plane,false,&guides,nullptr,true);
            if(drawn&&!mesh.last_render_provisional)break;
            require(std::chrono::steady_clock::now()<deadline,"actual clipped current Page renderer finite completion");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const auto pixels=target.pixels();size_t nonblank=0u;
        for(size_t i=0;i<pixels.size();i+=4u)nonblank+=pixels[i]>30u||pixels[i+1u]>30u||pixels[i+2u]>30u;
        require(nonblank>20u&&glGetError()==GL_NO_ERROR,"section-adjusted actual Page display must remain nonblank and exact");
        return pixels;
    }
};
std::array<uint8_t,4> clipped_fill_pixel(const std::vector<uint8_t>& pixels,const Vec3d& source){
    const Vec3d ndc=clipped_fill_camera()*source;
    const int x=int(std::floor((ndc.x()+1.)*.5*HeightTriangleTarget::width));
    const int y=int(std::floor((ndc.y()+1.)*.5*HeightTriangleTarget::height));
    require(x>=0&&x<HeightTriangleTarget::width&&y>=0&&y<HeightTriangleTarget::height,"independent cube witness pixel inside FBO");
    const size_t i=(size_t(y)*HeightTriangleTarget::width+size_t(x))*4u;
    return {{pixels[i],pixels[i+1u],pixels[i+2u],pixels[i+3u]}};
}
void clipped_fill_compare_render(BrushPageFillFixture& fixture,ClippedFillDisplay& display,const ClipPlane& clip,
    const SurfacePaintHierarchySnapshot& expected,float visible_x,FillMetrics& metrics){
    const auto before=fixture.owner->current_page_baseline();const auto cursor=fixture.owner->history_cursor();
    const auto actual=display.draw_clipped(fixture,clip);
    const auto current=fixture.source;auto reference=height_triangle_reference_source(expected,uint32_t(fixture.mesh.facets_count()),
        fixture.work,fixture.publish,fixture.options);fixture.source=reference;
    ClippedFillDisplay oracle(fixture);const auto correct=oracle.draw_clipped(fixture,clip);fixture.source=current;
    size_t differences=0u;for(size_t i=0;i<actual.size();++i)differences+=std::abs(int(actual[i])-int(correct[i]))>2;
    require(differences==0u,"clipped renderer pixels must equal the complete independent CPU bucket Page reference");
    const auto front=clipped_fill_pixel(actual,Vec3d(visible_x,0.,25.));
    require(front[0]>front[1]+20u&&front[0]>front[2]+20u,"legal visible fill seed region must display its current red Page color");
    const auto hidden=clipped_fill_pixel(actual,Vec3d(30.,0.,25.));
    if(clip.is_active())require(std::abs(int(hidden[0])-10)<=2&&std::abs(int(hidden[1])-13)<=2&&std::abs(int(hidden[2])-15)<=2,
        "plane-hidden cube surface must equal the independently fixed FBO clear color");
    else require(hidden[1]>hidden[0]+20u&&hidden[1]>hidden[2]+20u,"disabling section view must reveal preserved original hidden background paint");
    require(fixture.owner->current_page_baseline().receipt==before.receipt&&fixture.owner->history_cursor()==cursor,
        "FBO/reference rendering must not change Page/owner/history");
    std::cout<<"ClippedFillPixels clip_active="<<clip.is_active()<<" offset="<<clip.offset<<" different_channels="<<differences
        <<" visible_current_color=1 hidden_surface_contract=1 page_history_unchanged=1 object_clipper_cap_geometry_not_driven=1\n";
    clipped_fill_sample(fixture,metrics,"clipped_fill_current_pixels_equal_to_cpu_page");
}
void clipped_fill_admission_contract(){
    const ClipPlane active({1.f,0.f,0.f,17.5f});
    require(gpu_paint_fill_region_input_supported(active,false),
        "the production Fill input gate must admit a finite active section plane");
    require(!gpu_paint_fill_region_input_supported(active,true)&&
        !gpu_paint_fill_region_input_supported(ClipPlane{},true),
        "overhang-only Fill must remain rejected with active and inactive clipping");
    require(gpu_paint_fill_region_input_supported(ClipPlane({0.f,0.f,0.f,3.f}),false)&&
        gpu_paint_fill_region_input_supported(ClipPlane({2.f,0.f,0.f,3.f}),false),
        "legacy finite zero and nonunit plane normals must retain their exact half-space admission");
    auto invalid_normal=active;invalid_normal.normal.x()=std::numeric_limits<float>::quiet_NaN();
    auto invalid_offset=active;invalid_offset.offset=std::numeric_limits<float>::quiet_NaN();
    require(!gpu_paint_fill_region_input_supported(invalid_normal,false)&&
        !gpu_paint_fill_region_input_supported(invalid_offset,false),
        "active nonfinite clipping context must be rejected before queue capture");
    auto inactive=ClipPlane{};inactive.normal.x()=std::numeric_limits<float>::quiet_NaN();
    require(gpu_paint_fill_region_input_supported(inactive,false),
        "inactive clipping ignores its unused normal and must remain admitted");
    std::cout<<"ClippedFillAdmission shared_production_gate=1 active_finite_allowed=1 overhang_rejected=1"
        <<" finite_zero_nonunit_allowed=1 active_nan_normal_offset_rejected=1 inactive_nan_normal_allowed=1"
        <<" actual_wx_slider_mouse=0\n";
}
// Exercise the production Direct Page path on the same mixed predecessor as
// the clipped RegionCells replay. Switching modes must replace the contour.
void check_fill_handoff_after_paint(BrushPageFillFixture& fixture, bool height, FillMetrics& metrics,
    const SurfacePaintHierarchySnapshot& predecessor, const TriangleSelector::TriangleSplittingData& data)
{
    using Mode = PageFill::SelectionMode;
    using Clock = std::chrono::steady_clock;
    const auto baseline = fixture.owner->current_page_baseline();
    const auto geometry = std::make_shared<const TriangleMesh>(fixture.mesh);
    auto topology = std::make_shared<SurfacePaintFacetTopology>();
    PaintTopologyBuildReport topology_report;
    require(surface_paint_build_facet_topology(geometry->its, *topology, topology_report) == PaintTopologyBuildResult::Success,
        "Fill handoff topology");
    ClippedFillProbe selector(*geometry, fixture.palette);
    PageFill::SmartFillParameters smart;
    smart.neighbors = selector.source_neighbors_owner();
    HeightTriangleDisplay display(fixture);
    display.target.clear();
    Camera camera;
    camera.set_viewport(0, 0, HeightTriangleTarget::width, HeightTriangleTarget::height);
    PageFill::PageFillSession session;
    const auto hit = clipped_fill_source_hit(*geometry, Vec3f(15.f, 0.f, 17.f), 0u);
    const auto background = clipped_fill_source_hit(*geometry, Vec3f(8.f, 0.f, 25.f), 0u);
    const auto angle = [](Mode mode) { return mode == Mode::SmartFill ? 30.f : -1.f; };
    const auto hover = [&](Mode mode) {
        session.move(0, uint32_t(hit.facet_hint), hit.p0);
        const auto until = Clock::now() + std::chrono::seconds(15);
        for (;;) {
            session.render(0, &display.mesh, geometry, topology, Transform3d::Identity(), Vec4f::Zero(),
                angle(mode), 0., true, camera, mode, smart);
            const auto observed = session.observation();
            require(observed.status != PageFill::HoverStatus::Rejected, observed.error.data());
            if (observed.status == PageFill::HoverStatus::Ready) {
                require(observed.selection_mode == mode && observed.commit_revision == baseline.revision.commit_revision &&
                    observed.selection_ready && observed.edges > 0u, "Fill hover reused a stale Page or contour");
                return observed;
            }
            require(Clock::now() < until, "Fill hover after paint stalled");
            std::this_thread::yield();
        }
    };
    const auto connected = hover(Mode::Connected);
    const auto edge = hover(Mode::SmartFill);
    require(connected.selected > 2u && edge.selected == 2u && edge.request != connected.request,
        "Smart Fill must replace the painted component with both coplanar source triangles");

    size_t erased = 0u;
    const auto cpu_erase = fixture.cpu_reference(data, {hit}, 0u, erased);
    require(erased > 0u && cpu_erase != predecessor, "CPU erase must actually remove the painted component");
    const auto resolve = [&](const PageFill::Observation& ready, bool extend) {
        auto click = std::make_shared<GpuPaintQueuedStroke>();
        click->id = ready.request;
        click->operation = GpuPaintOperationKind::Fill;
        click->fill_mode = ready.selection_mode;
        click->fill_angle = angle(click->fill_mode);
        click->smart_fill = smart;
        click->mesh_idx = 0;
        click->mesh_revision = display.mesh.mesh_revision;
        // A target-colored Smart Fill seed still needs to repaint its neighbors.
        click->target = click->fill_mode == Mode::SmartFill ? 2u : 0u;
        click->samples.push_back(hit);
        click->samples.back().state_value = click->target;
        session.prepare_fill(click);
        session.cancel();
        // Outside the retained component, the second seed forces a new query.
        // It is already unpainted, so the exact connected erase must stay equal.
        if (extend) click->samples.push_back(background);
        click->sealed = true;
        std::shared_ptr<GpuPaintRegionEdit> edit;
        const auto until = Clock::now() + std::chrono::seconds(15);
        for (;;) {
            const auto status = session.resolve_fill(click, display.mesh, geometry, topology, edit);
            if (status == PageFill::FillStatus::Ready) break;
            require(status == PageFill::FillStatus::Pending && Clock::now() < until,
                "Fill selection handoff failed or stalled");
            std::this_thread::yield();
        }
        const auto result = session.observation();
        require(edit && edit->member_source && edit->cell_count() == ready.selected &&
            edit->base_revision == baseline.revision && result.fill_samples == click->samples.size(),
            "Direct Fill lost selected members or used the wrong revision");
        require(extend ? (!result.fill_reused && result.fill_queries == 1u) :
            (result.fill_reused && result.fill_queries == 0u && result.fill_page_reads == 0u),
            "Fill must reuse a valid hover without querying again and recompute outside it");
        auto next = baseline.revision;
        ++next.commit_revision;
        next.stroke_id = fixture.next_stroke;
        const auto candidate = gpu_paint_prepare_page_region_edit(baseline, *edit, next,
            std::make_shared<std::atomic<bool>>(false));
        require(candidate.status == GpuPaintTerminalPageCandidateStatus::Prepared && candidate.receipt,
            "Direct Fill must produce a private Page even for an already-colored Smart Fill seed");
        const auto after = page_snapshot(candidate.receipt);
        if (ready.selection_mode == Mode::Connected) {
            require(after == cpu_erase, "Connected erase Page differs from the original CPU bucket fill");
        } else {
            for (uint32_t i = 0; i < geometry->its.indices.size(); ++i) {
                bool front = true;
                for (int vertex : geometry->its.indices[i])
                    front &= geometry->its.vertices[vertex].y() == 0.f;
                const auto nodes = clipped_fill_facet_nodes(after, i);
                if (front) {
                    require(nodes.size() == 1u && nodes.front().key.level == 0u &&
                        nodes.front().kind == SurfacePaintHierarchyNodeKind::Uniform &&
                        uint32_t(nodes.front().state) == click->target, "Smart Fill left a partial front face");
                } else {
                    require(nodes == clipped_fill_facet_nodes(predecessor, i), "Smart Fill crossed a 90-degree edge");
                }
            }
        }
        std::cout << "FillHandoff predecessor=" << (height ? "height" : "brush")
            << " mode=" << (ready.selection_mode == Mode::SmartFill ? "smart_fill" : "connected")
            << " selected=" << ready.selected << " hover_ms=" << ready.first_draw_ms
            << " queries=" << result.fill_queries << " reused=" << result.fill_reused
            << " click_ms=" << result.fill_elapsed_ms << " edit_us=" << candidate.elapsed_us << '\n';
        session.cancel_fill();
        return edit;
    };
    resolve(edge, false);
    const auto reused = resolve(hover(Mode::Connected), false);
    const auto recomputed = resolve(hover(Mode::Connected), true);
    require(reused->cell_count() == connected.selected && recomputed->cell_count() == connected.selected,
        "Switching back from Smart Fill changed the connected selection");
    for (size_t i = 0; i < reused->cell_count(); ++i) {
        const auto a = reused->cell_at(i), b = recomputed->cell_at(i);
        require(a.key == b.key && a.target == 0u && b.target == 0u,
            "Recomputed connected erase differs from retained hover");
    }
    require(fixture.owner->current_page_baseline().receipt == baseline.receipt &&
        fixture.owner->history_cursor() == 1u && fixture.owner->history_size() == 1u,
        "Preparing private fills must leave the committed brush or height stroke intact");
    clipped_fill_sample(fixture, metrics, "fill_handoff_mode_switch_and_recompute");
}
void clipped_fill_chain(GLuint work,GLuint publish,bool height,bool edge,FillMetrics& metrics){
    clipped_fill_admission_contract();
    BrushPageFillFixture fixture(work,publish,make_cube(35.,35.,35.),false);
    require(fixture.mesh.facets_count()==12u,"clipped Fill must use real35mm twelve-face application cube");
    clipped_fill_prepaint(fixture,height,metrics);const auto owner=fixture.owner;const auto predecessor=clipped_fill_snapshot(fixture);
    const auto initial_page=fixture.owner->current_page_baseline();
    ClipPlane clip({1.f,0.f,0.f,17.5f});const float angle=edge?30.f:-1.f;
    auto seed=clipped_fill_source_hit(fixture.mesh,Vec3f(8.f,0.f,25.f),3u);
    require(!clip.is_mesh_point_clipped(seed.p0),"source click must remain on the visible side of the actual section plane");
    require(fixture.owner->current_page_baseline().receipt==initial_page.receipt&&fixture.owner->history_size()==1u,
        "adjusting the section plane alone must not change already committed Page/history");
    const auto data=fixture.exact_selector_data();size_t edge_leaves=0u,same_leaves=0u;
    if (edge) check_fill_handoff_after_paint(fixture, height, metrics, predecessor, data);
    const auto edge_expected=clipped_fill_cpu_reference(fixture.mesh,data,{seed},clip,30.f,3u,edge_leaves);
    const auto same_expected=clipped_fill_cpu_reference(fixture.mesh,data,{seed},clip,-1.f,3u,same_leaves);
    require(edge_expected!=same_expected&&same_leaves>edge_leaves,
        "cube edge detection must block90degree boundaries while connected same-color may reach the adjacent visible face");
    require(clipped_fill_submit(fixture,seed,clip,angle,metrics),"first clipped Fill must actually change the native Page");
    const auto first=clipped_fill_snapshot(fixture);
    require(first==(edge?edge_expected:same_expected),"both radio modes must preserve their precise independent CPU semantics");
    clipped_fill_hidden_roots_unchanged(fixture.mesh,predecessor,first,clip);
    ClippedFillDisplay display(fixture);clipped_fill_compare_render(fixture,display,clip,first,8.f,metrics);
    require(!clipped_fill_submit(fixture,seed,clip,angle,metrics)&&fixture.owner->history_size()==2u,
        "repeated target fill after clipping is a native history-free noop");
    clipped_fill_navigate(fixture,GpuPaintCanonicalStoreHistoryDirection::Undo,predecessor,metrics);
    clipped_fill_navigate(fixture,GpuPaintCanonicalStoreHistoryDirection::Redo,first,metrics);
    clipped_fill_navigate(fixture,GpuPaintCanonicalStoreHistoryDirection::Undo,predecessor,metrics);
    const auto restored=fixture.owner->current_page_baseline();clip.offset=8.f;
    seed=clipped_fill_source_hit(fixture.mesh,Vec3f(4.f,0.f,25.f),3u);
    require(fixture.owner->current_page_baseline().receipt==restored.receipt&&fixture.owner->history_cursor()==1u&&fixture.owner->history_size()==2u,
        "second clip adjustment must preserve retained native redo until an actual new fill commits");
    require(clipped_fill_submit(fixture,seed,clip,angle,metrics),"changed clip plane must recompute the new exact connected selection");
    const auto moved=clipped_fill_snapshot(fixture);
    require(moved!=first&&fixture.owner==owner&&fixture.owner->history_size()==2u&&fixture.owner->history_cursor()==2u,
        "clip17.5to8 must change actual result and replace only the previous native redo branch");
    clipped_fill_hidden_roots_unchanged(fixture.mesh,predecessor,moved,clip);
    clipped_fill_compare_render(fixture,display,clip,moved,4.f,metrics);
    clipped_fill_compare_render(fixture,display,ClipPlane{},moved,4.f,metrics);
    clipped_fill_navigate(fixture,GpuPaintCanonicalStoreHistoryDirection::Undo,predecessor,metrics);
    clipped_fill_navigate(fixture,GpuPaintCanonicalStoreHistoryDirection::Redo,moved,metrics);
    require(fixture.owner==owner&&fixture.owner->page_authority_active()&&fixture.queue.pending.empty()&&fixture.queue.bytes()==0u&&!fixture.queue.failed,
        "clipped fill and native history must leave subsequent input usable without CPU fallback");
    std::cout<<"ClippedFillChainResult predecessor="<<(height?"height":"brush")<<" mode="<<(edge?"edge":"same_color")
        <<" source_facets=12 cube_mm=35 sealed_clipping_context=1 clip17_5_to8=1 exact_cpu_oracle=1 packed_spans=1"
        <<" native_undo_redo_branch=1 hidden_paint_preserved=1 current_fbo_pixels=1 history=2 cpu_fallback=0 queue_paused=0"
        <<" actual_wx_slider_mouse=0\n";
}
} // namespace
void test_clipped_fill_runtime(GLuint work,GLuint publish,const char* output,const char* resources){
    const std::filesystem::path path=output?output:"gpu_paint_clipped_fill_gl_metrics.json";
    HeightTriangleHiddenApp app(resources,path.parent_path()/"clipped_fill_isolated_app_data");
    GpuPaintTest::RegressionMetrics metrics("gpu_paint_clipped_fill_gl",
        "Production hover, mode switch, direct Page reuse and recomputation after painting. Real generated35mm/12-face cube Brush orHeight GPU Page -> changed/frozen clipping -> Edge orSameColor native Region GPU Page; original clipped CPU bucket full canonical oracle, clip17.5to8/noop/UndoRedo/branch, preserved hidden paint and real FBO current pixels. SFINAE calls actual old unclipped API for RED and new trailing clipping API for GREEN. Hidden shader registry withoutOnInit/visible app, no real wx slider/mouse or ObjectClipper cap generation. OS process/host ledger/requestedGL allocations are not physicalVRAM; oracle/render costs are not click latency. Production precision/budgets unchanged.");
    metrics.run("brush_then_edge_fill_with_clipping",[&](auto& sample){clipped_fill_chain(work,publish,false,true,sample);});
    metrics.run("brush_then_same_color_fill_with_clipping",[&](auto& sample){clipped_fill_chain(work,publish,false,false,sample);});
    metrics.run("height_then_edge_fill_with_clipping",[&](auto& sample){clipped_fill_chain(work,publish,true,true,sample);});
    metrics.run("height_then_same_color_fill_with_clipping",[&](auto& sample){clipped_fill_chain(work,publish,true,false,sample);});
    metrics.write(path);require(metrics.passed(),"clipped Fill regression failed; see per-case metrics");
}
#endif
