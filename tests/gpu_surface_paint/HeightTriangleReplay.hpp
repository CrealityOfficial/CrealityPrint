// Hidden-context regression for a real Height Page followed by native
// Triangle input. No visible frame, OnInit, mouse event loop or user config.
#ifndef GPU_PAINT_TEST_HEIGHT_TRIANGLE_REPLAY_HPP
#define GPU_PAINT_TEST_HEIGHT_TRIANGLE_REPLAY_HPP
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/OpenGLManager.hpp"
#include "slic3r/GUI/GLShader.hpp"
#include "slic3r/GUI/Widgets/WebView.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/MeshResources.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Policy/Acceleration.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/LegacyEditPolicy.hpp"
#include "libslic3r/Thread.hpp"
#include "RegressionMetrics.hpp"
#include <filesystem>

namespace {
struct HeightTriangleHiddenApp {
    bool started = false;
    HeightTriangleHiddenApp(const char* resources, const std::filesystem::path& data) {
        require(WebView::CheckWebViewRuntime(), "hidden Height/Triangle WebView prerequisite");
        std::filesystem::create_directories(data);
        Slic3r::set_resources_dir(resources); Slic3r::set_data_dir(data.string(), true);
        Slic3r::save_main_thread_id();
        int count = 1; char name[] = "height_triangle_hidden_regression"; char* args[]{name, nullptr};
        require(wxEntryStart(count, args), "Height/Triangle wxEntryStart without OnInit"); started = true;
        require(wxGetApp().GetTopWindow() == nullptr && wxGetApp().get_opengl_manager().init_gl(false),
            "Height/Triangle hidden registry initialization must not create a visible frame");
        // No GUI_App::OnInit runs here. Select the GPU path explicitly for
        // this isolated process while respecting the driver and environment.
        gpu_paint_initialize_acceleration(!gpu_paint_current_driver_blocked());
        require(gpu_paint_shaders_requested(), "Height/Triangle GPU painting unavailable in this context");
    }
    ~HeightTriangleHiddenApp() { if (started) wxEntryCleanup(); }
};

SurfacePaintHierarchySnapshot height_triangle_snapshot(const BrushPageFillFixture& fixture)
{
    constexpr size_t reference_node_budget=2'000'000u;
    const auto page=fixture.owner->current_page_baseline();
    require(page.receipt&&page.semantic_identity.logical_node_count<=reference_node_budget,
        "Height/Triangle reference projection must remain within its explicit2M fixture-node bound");
    SurfacePaintSparseStructuralStore store;
    require(page.receipt->materialize_store(reference_node_budget,store),
        "Height/Triangle exact Page reference projection");
    return store.snapshot_receipt().snapshot();
}


struct HeightTriangleProbe : ConnectedFillProbe {
    using ConnectedFillProbe::ConnectedFillProbe;
    size_t apply_original_single_leaf(const std::vector<GpuPaintStrokeBrushSample>& seeds,uint32_t target,bool propagate=false) {
        std::set<int> selected;
        for(const auto& seed:seeds) {
            require(legacy_leaf(seed)>=0,"original single-leaf CPU oracle source hit must resolve");
            TriangleSelector::bucket_fill_select_triangles(seed.p0,seed.facet_hint,{},-1.f,propagate,true);
            for(size_t i=0;i<m_triangles.size();++i)
                if(m_triangles[i].valid()&&!m_triangles[i].is_split()&&m_triangles[i].is_selected_by_seed_fill())
                    selected.insert(int(i));
        }
        size_t changed=0;TriangleSelector::seed_fill_unselect_all_triangles();
        for(int leaf:selected) {changed+=uint32_t(m_triangles[leaf].get_state())!=target;m_triangles[leaf].select_by_seed_fill();}
        TriangleSelector::seed_fill_apply_on_triangles(EnforcerBlockerType(target));return changed;
    }
};
SurfacePaintHierarchySnapshot height_triangle_reference(BrushPageFillFixture& fixture,
    const TriangleSelector::TriangleSplittingData& data,const std::vector<GpuPaintStrokeBrushSample>& samples,
    uint32_t target,size_t& changed,bool propagate=false)
{
    TriangleMesh mesh(fixture.mesh);const Vec3f translation=mesh.bounding_box().center().cast<float>();
    for(auto& vertex:mesh.its.vertices){vertex-=translation;vertex.x()*=128.f;vertex.y()*=128.f;}
    auto mapped=samples;
    for(auto& seed:mapped) {
        const Vec3d bary=fill_reference_source_barycentric(fixture.mesh,seed);
        const auto& face=mesh.its.indices[size_t(seed.facet_hint)];Vec3d point=Vec3d::Zero();
        for(int axis=0;axis<3;++axis)point+=bary[axis]*mesh.its.vertices[face[axis]].cast<double>();
        seed.p0=seed.p1=point.cast<float>();
        require((fill_reference_source_barycentric(mesh,seed)-bary).cwiseAbs().maxCoeff()<2.e-6,
            "single-leaf oracle must preserve independently projected source barycentrics");
    }
    HeightTriangleProbe oracle(mesh,fixture.palette);oracle.deserialize(data,true);
    changed=oracle.apply_original_single_leaf(mapped,target,propagate);
    GpuPaintAuthorityReloadImportRequest request;
    request.volume_id=99u;request.facet_count=uint32_t(mesh.facets_count());request.new_epoch_revision={1u,1u,1u,0u};
    request.structural_node_budget=2'000'000u;request.allow_empty_value=true;
    GpuPaintSparseHierarchyStoreOwner store;GpuPaintAuthorityReloadImportReport report;
    require(gpu_paint_import_authority_store_from_annotation(oracle.serialize(),request,store,report)==
        GpuPaintAuthorityReloadImportStatus::Imported,"original CPU single-leaf complete canonical oracle");
    return store.store.snapshot_receipt().snapshot();
}

bool height_triangle_submit(BrushPageFillFixture& fixture,std::vector<GpuPaintStrokeBrushSample> samples,
    uint32_t target,FillMetrics& metrics,SurfacePaintCellKey* first_key=nullptr)
{
    require(!samples.empty()&&fixture.queue.pending.empty()&&!fixture.queue.failed,"native Triangle queue starts idle");
    for(auto& point:samples){point.cursor_type=TriangleSelector::POINTER;point.state_value=target;}
    GpuPaintQueuedStroke input;input.object_id=19u;input.volume_id=99u;input.mesh_idx=0;input.mesh_revision=1u;
    input.operation=GpuPaintOperationKind::Triangle;input.cursor=TriangleSelector::POINTER;
    input.target=target;input.radius=samples.front().radius;input.fill_angle=-1.f;
    require(fixture.queue.begin(std::move(input),samples.front()),"native Triangle POINTER queue admission");
    for(size_t i=1;i<samples.size();++i)require(fixture.queue.append(samples[i]),"native Triangle duplicate/drag sample capture");
    fixture.queue.seal();const auto sealed=fixture.queue.pending.front();
    require(sealed->sealed&&sealed->samples.size()==samples.size(),"Triangle consumes sealed input only");
    const auto before=fixture.owner->current_page_baseline();const auto cursor=fixture.owner->history_cursor();
    const auto history=fixture.owner->history_size();fixture.sample(metrics,"triangle_sealed_before_exact_projection");
    const auto data=fixture.exact_selector_data();
    HeightTriangleProbe selector(fixture.mesh,fixture.palette);selector.deserialize(data,true);selector.simulate_failed_hover_attempt();
    const auto selector_before=selector.serialize();const auto revision=selector.fill_region_revision();
    const auto topology_revision=selector.fill_region_topology_revision();
    size_t changed=0;const auto reference=height_triangle_reference(fixture,data,sealed->samples,target,changed);
    GpuPaintRegionEdit edit;
    const bool resolved=selector.build_gpu_region_edit(GpuPaintOperationKind::Triangle,
        sealed->samples.front().p0,sealed->samples.front().facet_hint,target,-1.f,0.f,edit,&sealed->samples);
    std::cout<<"HeightTriangleNativeRoute source_facets="<<fixture.mesh.facets_count()<<" height_history="<<history
        <<" sealed_pointer_samples="<<sealed->samples.size()<<" source_facet="<<samples.front().facet_hint
        <<" resolved="<<resolved<<" region_cells="<<edit.cells.size()<<" original_cpu_changed_leaves="<<changed
        <<" page_authority="<<fixture.owner->current_page_baseline().page_authority<<'\n';
    require(resolved,"HEIGHT_TRIANGLE_NATIVE_ROUTE_RED: a sealed Triangle click after GPU Height must resolve without CPU authority demotion");
    require(selector.serialize()==selector_before&&selector.fill_region_revision()==revision&&
        selector.fill_region_topology_revision()==topology_revision&&selector.has_no_hover_csr()&&
        fixture.owner->current_page_baseline().receipt==before.receipt&&fixture.owner->history_cursor()==cursor&&
        fixture.queue.pending.front()==sealed&&!fixture.queue.failed,
        "Triangle read-only resolution must preserve exact selector/Page/history/sealed queue and avoid full-leaf hover CSR");
    fixture.queue.executing=sealed->id;
    if(edit.cells.empty()) {
        require(changed==0u&&reference==height_triangle_snapshot(fixture)&&fixture.owner->history_size()==history&&
            fixture.queue.complete(sealed->id),"same-state Triangle is a history-free completed no-op");
        fixture.sample(metrics,"triangle_noop_completed_without_page_history");return false;
    }
    require(edit.cells.size()==changed,"Triangle must edit only distinct differently colored hit leaves, never a source root or flood");
    if(first_key)*first_key=edit.cells.front().key;
    edit.base_revision=before.revision;std::vector<GpuPaintPersistentHierarchyWorkingSegment> segments;
    const auto facets=uint32_t(fixture.mesh.facets_count());
    require(gpu_paint_build_region_segments(edit,facets,segments,1u),"native Triangle RegionCells producer");
    GpuPaintPersistentHierarchyWorkingWire wire;GpuPaintPersistentHierarchyWorkingWireAppendState append;
    GpuPaintPersistentHierarchyWorkingReport report;
    for(const auto& segment:segments)
        require(gpu_paint_append_persistent_hierarchy_working_wire(segment,target,facets,wire,append,report)==
            GpuPaintPersistentHierarchyWorkingStatus::Success,"native Triangle exact RegionCells wire");
    fixture.commit_wire(wire,GpuPaintCanonicalPageAuthorityOperation::RegionCells);
    require(height_triangle_snapshot(fixture)==reference&&fixture.owner->history_cursor()==cursor+1u&&
        fixture.owner->history_size()==cursor+1u&&fixture.owner->current_page_baseline().page_authority&&
        fixture.queue.mark_authority_committed(sealed->id)&&fixture.queue.complete(sealed->id)&&
        fixture.queue.pending.empty()&&!fixture.queue.failed&&fixture.queue.bytes()==0u,
        "native Triangle must publish exactly the original single-leaf result as one Page/history transaction");
    fixture.sample(metrics,"triangle_page_published_exact_single_leaf_reference");return true;
}

void height_triangle_navigate(BrushPageFillFixture& fixture,GpuPaintCanonicalStoreHistoryDirection direction,
    const SurfacePaintHierarchySnapshot& expected,FillMetrics& metrics)
{
    GpuPaintCanonicalStoreHistoryPreflight preflight;GpuPaintCanonicalPageBaseline target;GpuPaintCanonicalStoreShadowReport report;
    require(fixture.owner->prepare_page_history_transition(direction,preflight,target,report)==
        GpuPaintCanonicalStoreShadowStatus::HistoryPrepared&&fixture.owner->commit_history_transition(preflight,report)==
        GpuPaintCanonicalStoreShadowStatus::HistorySwitched,"native Height/Triangle Page Undo/Redo transition");
    fixture.source=stage_current_page(fixture.owner,fixture.work,fixture.publish,fixture.options);
    require(height_triangle_snapshot(fixture)==expected&&fixture.queue.pending.empty()&&!fixture.queue.failed,
        "Height/Triangle history must restore the complete Page and leave subsequent tools usable");
    fixture.sample(metrics,direction==GpuPaintCanonicalStoreHistoryDirection::Undo?"height_triangle_undo_exact":"height_triangle_redo_exact");
}

struct HeightTriangleTarget {
    GLuint fbo=0,color=0,depth=0;static constexpr int width=256,height=192;
    HeightTriangleTarget(){
        glGenFramebuffers(1,&fbo);glBindFramebuffer(GL_FRAMEBUFFER,fbo);
        glGenRenderbuffers(1,&color);glBindRenderbuffer(GL_RENDERBUFFER,color);glRenderbufferStorage(GL_RENDERBUFFER,GL_RGBA8,width,height);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_RENDERBUFFER,color);
        glGenRenderbuffers(1,&depth);glBindRenderbuffer(GL_RENDERBUFFER,depth);
        glRenderbufferStorage(GL_RENDERBUFFER,GL_DEPTH24_STENCIL8,width,height);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER,GL_DEPTH_STENCIL_ATTACHMENT,GL_RENDERBUFFER,depth);
        require(glCheckFramebufferStatus(GL_FRAMEBUFFER)==GL_FRAMEBUFFER_COMPLETE,"Height/Triangle actual render FBO");
    }
    void clear(){glBindFramebuffer(GL_FRAMEBUFFER,fbo);glViewport(0,0,width,height);glDisable(GL_BLEND);glDisable(GL_CULL_FACE);
        glDisable(GL_SCISSOR_TEST);glDisable(GL_STENCIL_TEST);glEnable(GL_DEPTH_TEST);glDepthFunc(GL_LESS);glDepthMask(GL_TRUE);
        glClearColor(.04f,.05f,.06f,1.f);glClearDepth(1.);glClear(GL_COLOR_BUFFER_BIT|GL_DEPTH_BUFFER_BIT|GL_STENCIL_BUFFER_BIT);}
    std::vector<uint8_t> pixels(){std::vector<uint8_t> out(width*height*4);glBindFramebuffer(GL_READ_FRAMEBUFFER,fbo);
        glReadBuffer(GL_COLOR_ATTACHMENT0);glReadPixels(0,0,width,height,GL_RGBA,GL_UNSIGNED_BYTE,out.data());return out;}
    ~HeightTriangleTarget(){glDeleteRenderbuffers(1,&depth);glDeleteRenderbuffers(1,&color);glDeleteFramebuffers(1,&fbo);}
};
struct HeightTriangleDisplay {
    GpuPaintRenderer renderer;GpuPaintMeshResources mesh;HeightTriangleTarget target;
    explicit HeightTriangleDisplay(BrushPageFillFixture& fixture){initialize(fixture.mesh,fixture.source);}
    void initialize(const TriangleMesh& source,const std::shared_ptr<GpuPaintPagedStoreResidency>& residency){
        renderer.init_mesh_resources(mesh,0,source,1u,nullptr);mesh.lightweight_overlay=true;
        mesh.canonical_frame_cache_scope_isolated=true;mesh.paged_store_residency=residency;
        require(mesh.initialized&&mesh.source_position_buffer&&mesh.source_facet_normal_tbo_texture,"actual renderer source geometry");}
    ~HeightTriangleDisplay(){renderer.release_mesh_resources(mesh);}
    std::vector<uint8_t> draw(BrushPageFillFixture& fixture,const Transform3d& camera){
        mesh.paged_store_residency=fixture.source;
        auto* shader=wxGetApp().get_shader("gpu_paint_gouraud");require(shader,"actual Height/Triangle registry shader");
        GpuPaintIndexedBodyGuides guides;guides.z_range={{-1000.f,1000.f}};
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(30);
        for(;;){target.clear();shader->start_using();
            const bool drawn=renderer.render_page_recovery(mesh,fixture.palette,Transform3d::Identity(),camera,
                Transform3d::Identity(),{{0.f,0.f,0.f,1.f}},false,&guides,nullptr,true);
            if(drawn&&!mesh.last_render_provisional)break;
            require(std::chrono::steady_clock::now()<deadline,"Height/Triangle current Page exact render must complete");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));}
        auto pixels=target.pixels();size_t painted=0;
        for(size_t i=0;i<pixels.size();i+=4)painted+=pixels[i+1]>40u||pixels[i]>40u||pixels[i+2]>40u;
        require(painted>20u,"current Height/Triangle Page renderer must not disappear or return background only");
        std::set<GLuint> buffers{mesh.vertex_vbo,mesh.index_ibo,mesh.source_position_buffer,mesh.source_facet_index_buffer,
            mesh.source_facet_normal_ssbo,mesh.root_display_buffer,mesh.compact_mixed_root_buffer,
            mesh.compact_mixed_group_buffer,mesh.compact_mixed_group_tail_buffer};
        GLint old=0;glGetIntegerv(GL_COPY_READ_BUFFER_BINDING,&old);uint64_t bytes=0;
        for(GLuint buffer:buffers)if(buffer){GLint64 size=0;glBindBuffer(GL_COPY_READ_BUFFER,buffer);
            glGetBufferParameteri64v(GL_COPY_READ_BUFFER,GL_BUFFER_SIZE,&size);require(size>=0,"actual renderer buffer inventory");bytes+=uint64_t(size);}
        glBindBuffer(GL_COPY_READ_BUFFER,GLuint(old));
        const auto draw_owner=mesh.paged_store_residency->canonical_store_owner();
        std::cout<<"HeightTriangleRender current_commit="<<draw_owner->current_page_baseline().revision.commit_revision
            <<" independent_oracle="<<(draw_owner!=fixture.owner)
            <<" nonbackground_pixels="<<painted<<" measured_public_mesh_buffers_bytes="<<bytes
            <<" page_cache_and_runtime_excluded_from_mesh_inventory=1 provisional=0\n";
        require(glGetError()==GL_NO_ERROR,"Height/Triangle exact renderer GL state");return pixels;
    }
};
Transform3d height_triangle_full_camera(){Transform3d camera=Transform3d::Identity();camera.scale(.045);
    camera.rotate(Eigen::AngleAxisd(PI/2.,Vec3d::UnitX()));camera.translate(Vec3d(0,0,-17.5));return camera;}
Transform3d height_triangle_zoom_camera(const TriangleMesh& mesh,const SurfacePaintCellKey& key){
    SurfacePaintDyadicTriangle cell;require(surface_paint_cell_dyadic_triangle(key,cell),"Triangle leaf zoom logical geometry");
    const auto& face=mesh.its.indices[key.facet_id];std::array<Vec3d,3> points;
    for(int i=0;i<3;++i){points[i]=Vec3d::Zero();for(int j=0;j<3;++j)
        points[i]+=double(cell.vertices[i].numerator[j])/double(uint64_t{1u}<<cell.level)*mesh.its.vertices[face[j]].cast<double>();}
    const Vec3d u=(points[1]-points[0]).normalized(),normal=(points[1]-points[0]).cross(points[2]-points[0]).normalized();
    const Vec3d v=normal.cross(u);double lo_u=1.e30,hi_u=-1.e30,lo_v=1.e30,hi_v=-1.e30;
    for(const auto& p:points){lo_u=std::min(lo_u,p.dot(u));hi_u=std::max(hi_u,p.dot(u));lo_v=std::min(lo_v,p.dot(v));hi_v=std::max(hi_v,p.dot(v));}
    require(hi_u>lo_u&&hi_v>lo_v,"Triangle zoom nondegenerate exact leaf");
    const Vec3d centre=((lo_u+hi_u)*.5)*u+((lo_v+hi_v)*.5)*v+points[0].dot(normal)*normal;
    Transform3d camera=Transform3d::Identity();camera.linear().row(0)=(1.3/(hi_u-lo_u)*u).transpose();
    camera.linear().row(1)=(1.3/(hi_v-lo_v)*v).transpose();camera.linear().row(2)=(-normal/20.).transpose();
    camera.translation()=-camera.linear()*centre;return camera;
}
std::shared_ptr<GpuPaintPagedStoreResidency> height_triangle_reference_source(const SurfacePaintHierarchySnapshot& snapshot,
    uint32_t facets,GLuint work,GLuint publish,const GpuPaintPersistentHierarchyWorkingRuntimeOptions& options)
{
    SurfacePaintSparseStructuralSnapshotReceipt verified;
    require(SurfacePaintSparseStructuralSnapshotReceipt::validate(snapshot,verified),"independent renderer oracle canonical snapshot");
    auto archive=CanonicalPageSource::create(verified,facets);SurfacePaintRevision revision{1u,1u,2u,1u};
    auto receipt=std::make_shared<GpuPaintCanonicalPageReceipt>();
    require(archive&&GpuPaintCanonicalPageReceipt::prepare_store_projection(archive,verified,revision,
        verified.identity(),facets,snapshot.default_state,*receipt),"independent renderer oracle Page receipt");
    auto owner=std::make_shared<GpuPaintCanonicalStoreOwner>();GpuPaintCanonicalStoreShadowReport report;
    require(owner->seed_store_projection(receipt,revision,verified.identity(),verified.hierarchy_shared(),8u,report)==
        GpuPaintCanonicalStoreShadowStatus::Seeded,"independent renderer oracle Store seed");
    // Recovery correctly requires eligible Page authority. Qualify this
    // independent CPU reference through the existing complete Page/Store
    // shadow validator; never weaken the production renderer admission.
    auto shadow=std::make_shared<GpuPaintCanonicalPageReceipt>();
    require(GpuPaintCanonicalPageReceipt::prepare_terminal_working_shadow(archive,verified,revision,
        verified.identity(),facets,snapshot.default_state,1u,1u,GpuPaintCanonicalPageAuthorityOperation::RegionCells,*shadow)&&
        shadow->authority_eligible()&&shadow->canonical_shadow_matches_store(),
        "independent CPU renderer reference must earn complete eligible Page shadow proof");
    require(owner->publish_terminal_shadow(shadow,revision,verified.identity(),verified.hierarchy_shared(),8u,report)==
        GpuPaintCanonicalStoreShadowStatus::RepresentationUpgraded&&owner->page_authority_active()&&
        owner->current_page_baseline().receipt==shadow,"independent renderer reference must publish its proved eligible Page representation");
    return stage_current_page(owner,work,publish,options);
}
void height_triangle_compare_render(BrushPageFillFixture& fixture,HeightTriangleDisplay& display,
    const SurfacePaintHierarchySnapshot& expected,const Transform3d& camera,FillMetrics& metrics,bool require_red=false)
{
    const auto before=fixture.owner->current_page_baseline();const auto cursor=fixture.owner->history_cursor();
    const auto pixels=display.draw(fixture,camera);
    auto reference=height_triangle_reference_source(expected,uint32_t(fixture.mesh.facets_count()),fixture.work,fixture.publish,fixture.options);
    const auto source=fixture.source;fixture.source=reference;
    HeightTriangleDisplay oracle(fixture);const auto correct=oracle.draw(fixture,camera);fixture.source=source;
    size_t differences=0,red=0;
    for(size_t i=0;i<pixels.size();++i)differences+=std::abs(int(pixels[i])-int(correct[i]))>2;
    for(size_t i=0;i<pixels.size();i+=4)red+=pixels[i]>pixels[i+1]+20u&&pixels[i]>pixels[i+2]+20u;
    require(differences==0u&&(!require_red||red>20u),"current Triangle pixels must match complete independent Page oracle and expose the changed leaf");
    require(fixture.owner->current_page_baseline().receipt==before.receipt&&fixture.owner->history_cursor()==cursor,
        "renderer/oracle must never publish or demote current Page/history");
    fixture.sample(metrics,require_red?"triangle_zoom_current_color_pixels_equal":"height_triangle_full_model_pixels_equal");
    std::cout<<"HeightTrianglePixelOracle different_channels="<<differences<<" changed_leaf_red_pixels="<<red
        <<" test_nonuniform_leaf_zoom="<<require_red<<" page_and_history_unchanged=1\n";
}

void height_triangle_deferred_selector_lifecycle(BrushPageFillFixture& fixture,
    GpuPaintStrokeBrushSample triangle,FillMetrics& metrics)
{
    const auto data=fixture.exact_selector_data();const auto page=fixture.owner->current_page_baseline();
    const auto history=fixture.owner->history_size(),cursor=fixture.owner->history_cursor();
    triangle.cursor_type=TriangleSelector::POINTER;triangle.state_value=3u;
    GpuPaintQueuedStroke input;input.object_id=19;input.volume_id=99;input.mesh_idx=0;input.mesh_revision=1;
    input.operation=GpuPaintOperationKind::Triangle;input.cursor=TriangleSelector::POINTER;input.target=3;input.radius=triangle.radius;
    require(fixture.queue.begin(std::move(input),triangle),"deferred selector actual sealed Triangle queue");
    fixture.queue.seal();const auto sealed=fixture.queue.pending.front();
    HeightTriangleProbe live(fixture.mesh,fixture.palette);
    require(live.defer_deserialize(data)&&live.has_deferred_state()&&live.serialize()==data&&live.has_deferred_state(),
        "serialized equality must retain deferred status rather than masquerade as a materialized exact selector");
    fixture.sample(metrics,"deferred_equal_serialized_page_selector_before_preflight");
    GpuPaintRegionEdit rejected;rejected.cells.push_back({surface_paint_root_cell_key(17u),1u});
    require(!live.build_gpu_region_edit(GpuPaintOperationKind::Triangle,triangle.p0,triangle.facet_hint,3u,-1.f,0.f,rejected,&sealed->samples)&&
        live.has_deferred_state()&&live.serialize()==data&&rejected.cells.size()==1u&&
        rejected.cells[0].key==surface_paint_root_cell_key(17u)&&rejected.cells[0].target==1u,
        "native Triangle must reject a deferred exact-data source atomically without implicit materialization");
    TriangleSelector::StateOnlySyncPlan plan;TriangleSelector::StateOnlySyncFailure failure;
    require(!live.prepare_state_only_deserialize(data,plan,uint64_t(-1),&failure)&&
        failure==TriangleSelector::StateOnlySyncFailure::UnavailableGeometry&&!plan.ready()&&
        live.has_deferred_state()&&live.serialize()==data,
        "existing state-only preflight must reject unavailable deferred geometry and preserve the exact source");
    HeightTriangleProbe prepared(fixture.mesh,fixture.palette);prepared.deserialize(data,true);
    require(!prepared.has_deferred_state()&&prepared.serialize()==data&&live.can_replace_mutable_state_from(prepared)&&
        live.replace_mutable_state_from(prepared)&&!live.has_deferred_state()&&prepared.has_deferred_state()&&live.serialize()==data,
        "full prepared-selector admission and atomic mutable-state swap must materialize the exact derived value");
    GpuPaintRegionEdit ready;
    require(live.build_gpu_region_edit(GpuPaintOperationKind::Triangle,triangle.p0,triangle.facet_hint,3u,-1.f,0.f,ready,&sealed->samples)&&
        ready.cells.size()==1u&&ready.cells[0].key.level>0u&&fixture.owner->current_page_baseline().receipt==page.receipt&&
        fixture.owner->history_size()==history&&fixture.owner->history_cursor()==cursor&&
        fixture.queue.pending.front()==sealed&&sealed->sealed&&!sealed->authority_committed&&sealed->next_sample==0u&&!fixture.queue.failed,
        "materialized selector lifecycle must allow native Triangle while retaining Page/history/sealed input until actual publication");
    fixture.queue.executing=sealed->id;require(fixture.queue.complete(sealed->id),"release only the private selector-lifecycle probe input");
    fixture.sample(metrics,"prepared_selector_swapped_materialized_native_triangle_ready");
    std::cout<<"HeightTriangleDeferredLifecycle covered_scope=selector_projection_lifecycle_only direct_private_gizmo_method=0"
        <<" serialized_equal_before_materialization=1 deferred_query_atomic_rejection=1 state_only_unavailable=1"
        <<" full_prepared_swap=1 native_triangle_after_swap=1 page_history_queue_unchanged=1\n";
}

void height_triangle_native_chain(GLuint work, GLuint publish, FillMetrics& metrics)
{
    BrushPageFillFixture fixture(work, publish, make_cone(17.5,35.), true);
    const uint32_t facets = uint32_t(fixture.mesh.its.indices.size());
    const auto original_owner=fixture.owner;
    require(gpu_paint_legacy_edit_preserves_page_history(nullptr)&&
        gpu_paint_legacy_edit_preserves_page_history(fixture.owner.get()),
        "production legacy-edit gate must permit a genuinely pristine initial owner");
    require(facets == 722u, "Height/Triangle must exercise the application's generated35mm/722-face cone");
    // Production work quantum, rather than the old tiny fixture's512-test
    // continuation stress. Precision remains the production default.
    fixture.options = gpu_paint_persistent_hierarchy_working_options_for_source(facets, true,
        kGpuPaintMemoryFallbackBudgetBytes, false, true);
    MeshChunkTree tree; tree.build_from_mesh(fixture.mesh, PaintChunkBuildParams{});
    GpuPaintStrokeBrushSample height;
    height.cursor_type = TriangleSelector::HEIGHT_RANGE; height.radius = 4.f; height.state_value = 2u;
    height.p0 = height.p1 = Vec3f(0.f,0.f,10.f); height.dir = Vec3f::UnitZ();
    GpuPaintQueuedStroke input;
    input.object_id=19u; input.volume_id=99u; input.mesh_idx=0; input.mesh_revision=1u;
    input.operation=GpuPaintOperationKind::Brush; input.cursor=TriangleSelector::HEIGHT_RANGE;
    input.target=2u; input.radius=height.radius; input.precision=surface_paint_default_precision_contract();
    require(fixture.queue.begin(std::move(input),height), "real Height sealed queue admission");
    fixture.queue.seal(); const auto queued_height=fixture.queue.pending.front();
    GpuPaintPersistentHierarchyWorkingSegment segment;
    GpuPaintPersistentHierarchySegmentBuildReport build;
    require(gpu_paint_build_height_range_segment(fixture.mesh,tree,
        make_surface_paint_transform_metric(Transform3d::Identity()),queued_height->samples.front(),
        queued_height->precision,segment,build)==GpuPaintPersistentHierarchySegmentBuildStatus::Success,
        "real HeightRange source builder");
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> batches; GpuPaintHeightRangeBatchReport partition;
    require(gpu_paint_partition_height_range_segment(std::move(segment),batches,
        kGpuPaintHeightRangeRootsPerBatch,kGpuPaintHeightRangeWorkPerBatch,&partition), "real Height input partition");
    GpuPaintPersistentHierarchyWorkingWire wire; GpuPaintPersistentHierarchyWorkingWireAppendState append;
    GpuPaintPersistentHierarchyWorkingReport wire_report;
    for(const auto& batch:batches)
        require(gpu_paint_append_persistent_hierarchy_working_wire(batch,2u,facets,wire,append,wire_report)==
            GpuPaintPersistentHierarchyWorkingStatus::Success,"real Height wire append");
    fixture.sample(metrics,"height_sealed_input_before_production_gpu");
    fixture.queue.executing=queued_height->id;
    fixture.commit_wire(wire,GpuPaintCanonicalPageAuthorityOperation::HeightRange);
    require(fixture.queue.mark_authority_committed(queued_height->id)&&fixture.queue.complete(queued_height->id)&&
        fixture.owner->history_size()==1u&&fixture.owner->history_cursor()==1u&&
        fixture.owner->current_page_baseline().page_authority,"Height predecessor must be a genuinely GPU-produced Page/history unit");
    fixture.sample(metrics,"height_gpu_page_committed_before_triangle");
    const auto height_page=fixture.owner->current_page_baseline();
    std::cout<<"HeightTriangleProjection semantic_nodes="<<height_page.semantic_identity.logical_node_count
        <<" reference_node_budget=2000000 production_precision_epsilon_abs=.05\n";
    const auto height_snapshot=height_triangle_snapshot(fixture);
    require(fixture.owner==original_owner&&!gpu_paint_legacy_edit_preserves_page_history(fixture.owner.get()),
        "the production demotion gate must reject real native Height history before any legacy edit begins");
    {
        GpuPaintCanonicalStoreHistoryPreflight proof;GpuPaintCanonicalPageBaseline target;GpuPaintCanonicalStoreShadowReport report;
        require(fixture.owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Undo,proof,target,report)==
            GpuPaintCanonicalStoreShadowStatus::HistoryPrepared&&fixture.owner->commit_history_transition(proof,report)==
            GpuPaintCanonicalStoreShadowStatus::HistorySwitched&&fixture.owner->history_cursor()==0u&&
            fixture.owner->history_size()==1u&&!gpu_paint_legacy_edit_preserves_page_history(fixture.owner.get()),
            "cursor-zero retained native redo must still reject unsafe CPU demotion through the actual production gate");
        require(fixture.owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Redo,proof,target,report)==
            GpuPaintCanonicalStoreShadowStatus::HistoryPrepared&&fixture.owner->commit_history_transition(proof,report)==
            GpuPaintCanonicalStoreShadowStatus::HistorySwitched&&fixture.owner->current_page_baseline().receipt==height_page.receipt,
            "production demotion guard testing must restore the same Height receipt before Triangle");
    }
    auto triangle=cone_fill_drag_samples(fixture.mesh,12.,3u)[1];triangle.cursor_type=TriangleSelector::POINTER;
    triangle.p1=triangle.p0;
    {HeightTriangleProbe selector(fixture.mesh,fixture.palette);selector.deserialize(fixture.exact_selector_data(),true);
        require(selector.source_is_mixed(triangle.facet_hint)&&selector.state_at_source_hit(fixture.mesh,triangle)==2u,
            "Triangle must hit a genuinely Height-split yellow leaf inside a Mixed source facet");}
    height_triangle_deferred_selector_lifecycle(fixture,triangle,metrics);
    HeightTriangleDisplay display(fixture);
    height_triangle_compare_render(fixture,display,height_snapshot,height_triangle_full_camera(),metrics);
    SurfacePaintCellKey triangle_key;
    require(height_triangle_submit(fixture,{triangle},3u,metrics,&triangle_key),"first native Triangle must edit its Height leaf");
    require(triangle_key.level>0u,"Triangle after Height must retain the exact hit leaf rather than replacing the source facet root");
    const auto painted=height_triangle_snapshot(fixture);
    height_triangle_compare_render(fixture,display,painted,height_triangle_full_camera(),metrics);
    height_triangle_compare_render(fixture,display,painted,height_triangle_zoom_camera(fixture.mesh,triangle_key),metrics,true);
    require(!height_triangle_submit(fixture,{triangle,triangle},3u,metrics),"duplicate same-color Triangle samples must be a no-op");
    auto second=cone_fill_drag_samples(fixture.mesh,12.5,4u)[0];second.cursor_type=TriangleSelector::POINTER;
    require(height_triangle_submit(fixture,{triangle,second,triangle},4u,metrics),"multi-sample Triangle drag must edit distinct hit leaves once");
    const auto dragged=height_triangle_snapshot(fixture);
    height_triangle_navigate(fixture,GpuPaintCanonicalStoreHistoryDirection::Undo,painted,metrics);
    height_triangle_navigate(fixture,GpuPaintCanonicalStoreHistoryDirection::Redo,dragged,metrics);
    height_triangle_navigate(fixture,GpuPaintCanonicalStoreHistoryDirection::Undo,painted,metrics);
    require(height_triangle_submit(fixture,{triangle},0u,metrics),"Triangle erase after Undo must create a native branch");
    const auto erased=height_triangle_snapshot(fixture);
    height_triangle_navigate(fixture,GpuPaintCanonicalStoreHistoryDirection::Undo,painted,metrics);
    height_triangle_navigate(fixture,GpuPaintCanonicalStoreHistoryDirection::Redo,erased,metrics);
    require(!height_triangle_submit(fixture,{triangle},0u,metrics),"repeated Triangle erase must remain history-free");
    GpuPaintCanonicalStoreHistoryPreflight missing;GpuPaintCanonicalPageBaseline ignored;GpuPaintCanonicalStoreShadowReport history_report;
    require(fixture.owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Redo,missing,ignored,history_report)==
        GpuPaintCanonicalStoreShadowStatus::MissingHistory&&fixture.owner->history_size()==3u,"Triangle erase must replace only the previous redo branch");

    // Invalid finite source input reaches the real resolver but cannot mutate
    // its caller output, the exact selector, the sealed queue, or Page/history.
    auto outside=triangle;outside.state_value=3u;outside.p0=outside.p1=Vec3f::Constant(1.e6f);
    GpuPaintQueuedStroke bad;bad.object_id=19;bad.volume_id=99;bad.mesh_idx=0;bad.mesh_revision=1;
    bad.operation=GpuPaintOperationKind::Triangle;bad.cursor=TriangleSelector::POINTER;bad.target=3;bad.radius=outside.radius;
    require(fixture.queue.begin(std::move(bad),outside),"finite outside Triangle capture");fixture.queue.seal();const auto sealed=fixture.queue.pending.front();
    HeightTriangleProbe selector(fixture.mesh,fixture.palette);selector.deserialize(fixture.exact_selector_data(),true);selector.simulate_failed_hover_attempt();
    const auto unchanged=selector.serialize();const auto before=fixture.owner->current_page_baseline();
    GpuPaintRegionEdit rejected;rejected.cells.push_back({surface_paint_root_cell_key(17u),1u});
    require(!selector.build_gpu_region_edit(GpuPaintOperationKind::Triangle,outside.p0,outside.facet_hint,3u,-1.f,0.f,rejected,&sealed->samples)&&
        rejected.cells.size()==1u&&rejected.cells[0].key==surface_paint_root_cell_key(17u)&&rejected.cells[0].target==1u&&
        selector.serialize()==unchanged&&fixture.owner->current_page_baseline().receipt==before.receipt&&
        fixture.owner->history_size()==3u&&fixture.queue.pending.front()==sealed&&!fixture.queue.failed,
        "invalid Triangle must reject atomically and preserve previously committed Height/Page/history");
    fixture.queue.executing=sealed->id;require(fixture.queue.complete(sealed->id),"cancel only the rejected Triangle test input");
    fixture.sample(metrics,"invalid_triangle_source_atomic_no_publication");

    // A later real Brush and connected Fill must remain operational on the
    // same owner instead of inheriting a demoted stale display source.
    auto brush=cone_fill_drag_samples(fixture.mesh,25.,4u)[1];brush.cursor_type=TriangleSelector::SPHERE;
    brush.mode=GpuPaintStrokeBrushMode::Sphere;brush.radius=2.f;brush.p1=brush.p0;
    GpuPaintPersistentHierarchyWorkingSegment brush_segment;GpuPaintPersistentHierarchySegmentBuildReport brush_report;
    require(gpu_paint_build_persistent_hierarchy_working_segment(fixture.mesh,fixture.topology,fixture.geometry,brush,
        surface_paint_default_precision_contract(),brush_segment,brush_report)==GpuPaintPersistentHierarchySegmentBuildStatus::Success,
        "Brush after Triangle production builder");
    GpuPaintPersistentHierarchyWorkingWire brush_wire;GpuPaintPersistentHierarchyWorkingWireAppendState brush_append;
    GpuPaintPersistentHierarchyWorkingReport brush_wire_report;
    require(gpu_paint_append_persistent_hierarchy_working_wire(brush_segment,4u,facets,brush_wire,brush_append,brush_wire_report)==
        GpuPaintPersistentHierarchyWorkingStatus::Success,"Brush after Triangle actual wire");
    GpuPaintQueuedStroke brush_input;brush_input.object_id=19;brush_input.volume_id=99;brush_input.mesh_idx=0;brush_input.mesh_revision=1;
    brush_input.operation=GpuPaintOperationKind::Brush;brush_input.cursor=TriangleSelector::SPHERE;brush_input.target=4;brush_input.radius=brush.radius;
    require(fixture.queue.begin(std::move(brush_input),brush),"Brush after Triangle real queued capture");fixture.queue.seal();
    const auto brush_sealed=fixture.queue.pending.front();fixture.queue.executing=brush_sealed->id;
    fixture.commit_wire(brush_wire,GpuPaintCanonicalPageAuthorityOperation::Brush);
    require(fixture.queue.mark_authority_committed(brush_sealed->id)&&fixture.queue.complete(brush_sealed->id),
        "Brush after Triangle must complete its real sealed input exactly once");
    const auto brushed=height_triangle_snapshot(fixture);
    auto fill=brush;fill.state_value=3u;
    const auto fill_before=fixture.owner->current_page_baseline();const auto fill_cursor=fixture.owner->history_cursor();
    const auto fill_data=fixture.exact_selector_data();size_t fill_changed=0;
    const auto fill_reference=height_triangle_reference(fixture,fill_data,{fill},3u,fill_changed,true);
    require(fill_changed>0u,"subsequent Fill must have a nonempty independently selected original-color component");
    HeightTriangleProbe fill_selector(fixture.mesh,fixture.palette);
    fill_selector.deserialize(fill_data,true);fill_selector.simulate_failed_hover_attempt();
    GpuPaintQueuedStroke fill_input;fill_input.object_id=19;fill_input.volume_id=99;fill_input.mesh_idx=0;fill_input.mesh_revision=1;
    fill_input.operation=GpuPaintOperationKind::Fill;fill_input.cursor=TriangleSelector::SPHERE;fill_input.target=3;fill_input.radius=fill.radius;
    require(fixture.queue.begin(std::move(fill_input),fill),"Fill after Triangle actual queue");fixture.queue.seal();const auto fill_sealed=fixture.queue.pending.front();
    GpuPaintRegionEdit region;
    require(fill_selector.build_gpu_region_edit(GpuPaintOperationKind::Fill,fill.p0,fill.facet_hint,3u,-1.f,0.f,region,&fill_sealed->samples)&&
        !region.cells.empty(),"same-color Fill must remain native after Triangle");
    region.base_revision=fill_before.revision;std::vector<GpuPaintPersistentHierarchyWorkingSegment> fill_segments;
    require(gpu_paint_build_region_segments(region,facets,fill_segments,1u),"Fill after Triangle RegionCells producer");
    GpuPaintPersistentHierarchyWorkingWire fill_wire;GpuPaintPersistentHierarchyWorkingWireAppendState fill_append;
    for(const auto& item:fill_segments)require(gpu_paint_append_persistent_hierarchy_working_wire(item,3u,facets,fill_wire,fill_append,brush_wire_report)==
        GpuPaintPersistentHierarchyWorkingStatus::Success,"Fill after Triangle exact wire");
    fixture.queue.executing=fill_sealed->id;fixture.commit_wire(fill_wire,GpuPaintCanonicalPageAuthorityOperation::RegionCells);
    require(fixture.owner->history_cursor()==fill_cursor+1u&&fixture.queue.mark_authority_committed(fill_sealed->id)&&
        fixture.queue.complete(fill_sealed->id),"Fill after Triangle publishes one native Page/history unit");
    const auto filled=height_triangle_snapshot(fixture);
    require(filled==fill_reference,"Fill after Triangle must match the original CPU connected-component oracle completely");
    height_triangle_navigate(fixture,GpuPaintCanonicalStoreHistoryDirection::Undo,brushed,metrics);
    height_triangle_navigate(fixture,GpuPaintCanonicalStoreHistoryDirection::Redo,filled,metrics);
    height_triangle_compare_render(fixture,display,filled,height_triangle_full_camera(),metrics);
    display.renderer.release_mesh_resources(display.mesh);
    gpu_paint_persistent_hierarchy_working_release(fixture.fixture.runtime);fixture.source->release();
    fixture.sample(metrics,"closed_runtime_and_renderer_residency_owners");
    fixture.source=stage_current_page(fixture.owner,work,publish,fixture.options);display.initialize(fixture.mesh,fixture.source);
    require(height_triangle_snapshot(fixture)==filled&&fixture.owner==original_owner&&fixture.owner->history_size()==5u&&fixture.owner->page_authority_active()&&
        !gpu_paint_legacy_edit_preserves_page_history(fixture.owner.get()),
        "released/reentered renderer residency must retain the complete native Height/Triangle/Brush/Fill history");
    height_triangle_compare_render(fixture,display,filled,height_triangle_full_camera(),metrics);
    require(fixture.queue.pending.empty()&&!fixture.queue.failed&&fixture.queue.bytes()==0u,"all native tool inputs released without queue failure");
    std::cout<<"HeightTriangleChainResult native_single_leaf_exact=1 duplicate_drag_erase_noop_verified=1 invalid_atomic=1"
        <<" undo_redo_branch_verified=1 subsequent_brush_fill=1 renderer_nonblank_current_pixels=1 residency_reentry=1"
        <<" final_history=5 cpu_authority_demotion=0 actual_mouse_event_loop=0\n";
}
}

void test_height_triangle_runtime(GLuint work,GLuint publish,const char* output,const char* resources)
{
    const std::filesystem::path metrics_path=output?output:"gpu_paint_height_triangle_gl_metrics.json";
    HeightTriangleHiddenApp app(resources,metrics_path.parent_path()/"height_triangle_isolated_app_data");
    GpuPaintTest::RegressionMetrics metrics("gpu_paint_height_triangle_gl",
        "Hidden OpenGL production722-face cone Height builder/shader/Page followed by sealed POINTER Triangle input, exact original single-leaf CPU oracle, native publication/history, real renderer/FBO pixels and subsequent tools. "
        "Isolated wx shader registry without OnInit/visible frame/event loop; no actual user mouse automation or3MF importer. Renderer residency reentry is tested; full gizmo close/entry and application Undo stack are not directly driven. Public mesh-buffer inventory excludes Page/runtime buffers and is not physical VRAM.");
    metrics.run("real_height_page_to_sealed_triangle_native_transition",[&](auto& sample){height_triangle_native_chain(work,publish,sample);});
    metrics.write(metrics_path);require(metrics.passed(),"Height/Triangle native regression failed; see per-case metrics");
}
#endif
