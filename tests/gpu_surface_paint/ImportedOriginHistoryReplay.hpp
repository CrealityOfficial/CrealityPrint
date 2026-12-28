// Real public residency/annotation/Registry handoff at an imported StoreProjection origin.
#ifndef GPU_PAINT_TEST_IMPORTED_ORIGIN_HISTORY_REPLAY_HPP
#define GPU_PAINT_TEST_IMPORTED_ORIGIN_HISTORY_REPLAY_HPP
#include "slic3r/GUI/GpuSurfacePaint/Integration/AuthorityRuntimeRestore.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/ApplicationHistoryRetention.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/PageHistoryNavigationPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/PageClosePublication.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/PageRecoveryPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/PageHistoryAnnotationPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/SingleStrokeInputPolicy.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include <cstdlib>
void test_actual_imported_origin_history_runtime(GLuint work,GLuint publish,const char* output,const char* resources,const char* asset);
namespace {
struct ImportedOriginGlFixture {
    BrushPageFillFixture gpu;
    std::vector<ColorRGBA> palette=gpu.palette;
    Model model; ModelVolume* volume=nullptr;
    GpuPaintAuthorityProjectRegistry registry;
    GpuPaintAuthorityRuntimeRestoreRequest request;
    GpuPaintHierarchyCompatibilityOwner compatibility;
    GpuPaintSparseHierarchyStoreOwner imported_origin;
    GpuPaintRenderer renderer;GpuPaintMeshResources render;
    GpuPaintStrokePipeline pipeline;GpuPaintStrokeMeshResources stroke;
    HeightTriangleTarget target;
    std::vector<std::unique_ptr<Model>> snapshots;
    std::vector<GpuPaintCanonicalPageBaseline> baselines;
    std::vector<SurfacePaintHierarchySnapshot> values;
    std::vector<uint64_t> tokens;
    std::atomic<bool> cancelled{false};
    bool resources_initialized=false;
    size_t application_snapshot=1u;
    size_t reference_node_limit=clipped_fill_reference_nodes;
    bool actual_asset=false;
    bool fresh_empty_origin=false;
    uint64_t source_geometry_bytes=0u,full_budget=0u;
    const MeshChunkTree* source_chunk_tree=nullptr;
    Transform3d render_camera=clipped_fill_camera();
    std::weak_ptr<const GpuPaintCanonicalStoreValue> warm_projection_original;
    explicit ImportedOriginGlFixture(GLuint work,GLuint publish,FillMetrics& metrics,
        TriangleMesh source_mesh=make_cube(35.,35.,35.),
        const TriangleSelector::TriangleSplittingData* source_paint=nullptr,
        size_t reference_nodes=clipped_fill_reference_nodes,bool actual=false,bool fresh_empty=false,
        const MeshChunkTree* chunks=nullptr)
        :gpu(work,publish,std::move(source_mesh),false,!fresh_empty),reference_node_limit(reference_nodes),actual_asset(actual),fresh_empty_origin(fresh_empty),source_chunk_tree(chunks){
        volume=model.add_object()->add_volume(gpu.mesh);
        if(source_paint)volume->mmu_segmentation_facets.set_serialized(*source_paint);
        else {TriangleSelector painted(gpu.mesh);painted.set_facet(10,EnforcerBlockerType(2));
            volume->mmu_segmentation_facets.set_serialized(painted.serialize());}
        require(gpu_paint_hierarchy_compatibility_mesh_hash(gpu.mesh,request.key.mesh_hash),"origin GL real mesh hash");
        request.key.project_identity=model.id().id;request.key.object_id=model.objects.front()->id().id;
        request.key.volume_id=volume->id().id;request.facet_count=uint32_t(gpu.mesh.facets_count());
        request.rollout_stage=GpuPaintHierarchyRolloutStage::HierarchyAuthority;
        request.new_epoch_revision={1u,1u,1u,0u};request.structural_node_budget=reference_node_limit;
        GpuPaintAuthorityProjectReport project;
        require(registry.reset_project(model.id().id,project)==GpuPaintAuthorityProjectStatus::Applied,"origin GL project");
        request.allow_empty_annotation_import=fresh_empty_origin;
        GpuPaintAuthorityRuntimeRestoreCandidate imported;GpuPaintAuthorityRuntimeRestoreReport report;
        const auto import_status=gpu_paint_prepare_authority_runtime_restore(registry,volume->mesh(),volume->mmu_segmentation_facets,
            request,imported,report);
        if(fresh_empty_origin){
            require(source_paint&&source_paint->triangles_to_split.empty()&&source_paint->bitstream.empty()&&!gpu.owner&&!gpu.source,
                "empty GL fixture starts with genuinely empty Model and no manually seeded Page authority");
            std::cout<<"EmptyAnnotationGlEntry status="<<gpu_paint_authority_runtime_restore_status_name(import_status)
                <<" import_status="<<gpu_paint_authority_reload_import_status_name(report.import_status)
                <<" ready="<<imported.ready<<" manual_page_seed=0 topology_prepublication=0"<<std::endl;
            if(import_status==GpuPaintAuthorityRuntimeRestoreStatus::NotApplicable&&report.import_status==GpuPaintAuthorityReloadImportStatus::EmptyLegacyValue)
                require(false,"EMPTY_ANNOTATION_NATIVE_GL_ENTRY_RED: actual empty runtime entry cannot bootstrap the first native Fill");
        }
        require(import_status==GpuPaintAuthorityRuntimeRestoreStatus::ReadyImported&&imported.ready&&
            imported.private_registry&&report.published_registry_proof&&!imported.compatibility.has_published_compatibility(),
            "origin GL real exact import must publish its topology-free initial seal");
        registry.swap(*imported.private_registry);compatibility=std::move(imported.compatibility);imported_origin=imported.store;
        // Install the actual source's mesh-only derived cache required by the
        // subsequent native Page final producer. This is not an annotation
        // publication and cannot fabricate a missing imported-origin proof.
        auto raw=std::make_shared<SurfacePaintCompatibilityTopology>();
        auto canonical=std::make_shared<SurfacePaintCanonicalCompatibilityTopology>();
        SurfacePaintCompatibilityBuildReport topology_report;
        require(gpu_paint_build_hierarchy_compatibility_topology(gpu.mesh,gpu.topology,*raw)==SurfacePaintCompatibilityResult::Success&&
            surface_paint_build_canonical_compatibility_topology(*raw,*canonical,topology_report)==SurfacePaintCompatibilityResult::Success,
            "origin GL actual mesh-only topology cache");
        GpuPaintHierarchyCompatibilityPrewarmSnapshot warm;warm.status=GpuPaintHierarchyCompatibilityPrewarmStatus::Ready;
        warm.result=SurfacePaintCompatibilityResult::Success;warm.volume_id=volume->id().id;warm.mesh_hash=request.key.mesh_hash;
        warm.mesh_revision=1u;warm.facet_count=request.facet_count;warm.topology=raw;warm.canonical_topology=canonical;
        require(gpu_paint_install_hierarchy_compatibility_prewarm(compatibility,warm)==GpuPaintHierarchyCompatibilityStatus::Prepared&&
            !compatibility.has_published_compatibility(),"origin GL cache-only topology does not grant a full origin publication");
        if(!fresh_empty_origin){
            const auto receipt=imported.store.store.snapshot_receipt();auto archive=CanonicalPageSource::create(receipt,request.facet_count);
            auto projection=std::make_shared<GpuPaintCanonicalPageReceipt>();
            require(archive&&GpuPaintCanonicalPageReceipt::prepare_store_projection(archive,receipt,imported.store.store.revision(),
                receipt.identity(),request.facet_count,receipt.snapshot().default_state,*projection),"origin GL actual StoreProjection");
            gpu.owner=std::make_shared<GpuPaintCanonicalStoreOwner>();GpuPaintCanonicalStoreShadowReport shadow;
            require(gpu.owner->seed_store_projection(projection,imported.store.store.revision(),receipt.identity(),
                receipt.hierarchy_shared(),8u,shadow)==GpuPaintCanonicalStoreShadowStatus::Seeded,"origin GL seed");
        }
        gpu.options=gpu_paint_persistent_hierarchy_working_options_for_source(request.facet_count,false,
            kGpuPaintMemoryFallbackBudgetBytes,false,true);
        full_budget=gpu.options.total_residency_budget_bytes;
        if(actual_asset){
            initialize_resources();source_geometry_bytes=mesh_buffer_inventory(render);
            const auto budget=gpu_paint_query_memory_budget(source_geometry_bytes);
            require(budget.selected&&budget.budget_bytes>source_geometry_bytes,"actual STL production GPU memory budget must admit real source geometry");
            full_budget=budget.budget_bytes;
            gpu.options=gpu_paint_persistent_hierarchy_working_options_for_source(request.facet_count,false,full_budget-source_geometry_bytes,false,true);
            const auto bounds=gpu.mesh.bounding_box();const double extent=bounds.size().maxCoeff();
            require(extent>0.,"actual STL view bounds");render_camera=Transform3d::Identity();render_camera.scale(1.45/extent);
            render_camera.rotate(Eigen::AngleAxisd(PI/3.,Vec3d::UnitX()));render_camera.rotate(Eigen::AngleAxisd(PI/9.,Vec3d::UnitZ()));
            render_camera.translate(-bounds.center());
        }
        if(fresh_empty_origin){
            require(imported_origin.store.hierarchy().explicit_node_count()==0u&&
                imported_origin.store.undo_depth()==0u&&imported_origin.store.redo_depth()==0u,
                "genuine empty runtime import is a complete history-free canonical Store");
            if(!resources_initialized)initialize_resources();
            stroke.sparse_hierarchy_store=imported_origin;
            stroke.hierarchy_compatibility=compatibility;
            const auto start=std::chrono::steady_clock::now(),deadline=start+std::chrono::seconds(10);
            require(pipeline.stage_persistent_hierarchy_preview(render,stroke,imported_origin.store.revision().commit_revision)&&
                render.paged_store_residency,"empty entry must stage through the real production Store-to-Page display bootstrap");
            size_t polls=0u;
            while(render.paged_store_residency->poll()==GpuPaintPagedStoreResidencyStatus::Pending){
                require(++polls<=10000u&&std::chrono::steady_clock::now()<deadline,"real empty entry Page bootstrap must finish finitely");
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            require(render.paged_store_residency->status()==GpuPaintPagedStoreResidencyStatus::Ready,
                "real empty Store Page display bootstrap must be GPU verified Ready");
            gpu.source=render.paged_store_residency;gpu.owner=gpu.source->canonical_store_owner();
            require(gpu.owner&&gpu.owner->initialized()&&gpu.owner->history_size()==0u&&gpu.owner->history_cursor()==0u&&
                gpu.owner->current()->kind()==GpuPaintCanonicalStoreValueKind::StoreProjection&&
                gpu.owner->current()->cpu_hierarchy_owner()==imported_origin.store.hierarchy_shared(),
                "empty native owner must come from the actual pipeline bootstrap and exact imported shared Store");
            std::cout<<"EmptyAnnotationGlBootstrap actual_runtime_import=1 actual_pipeline_store_preview=1"
                <<" manual_page_seed=0 topology_prepublication=0 gpu_verified=1 history0=1 polls="<<polls
                <<" elapsed_ms="<<std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count()<<'\n';
            sample(metrics,"empty_native_origin_real_pipeline_bootstrap");
        }else gpu.source=stage_current_page(gpu.owner,work,publish,gpu.options);
        require(!gpu.owner->page_authority_active()&&!gpu.owner->current_page_baseline().page_authority&&
            gpu_paint_page_close_publication_current(registry,request.key,gpu.owner,gpu.owner->current_page_baseline(),report.annotation_token),
            "origin GL Store classification and unchanged close proof");
        if(!resources_initialized)initialize_resources();
        render.paged_store_residency=gpu.source;stroke.persistent_hierarchy_memory_budget.budget_bytes=full_budget;
        capture(report.annotation_token);
        sample(metrics,"origin_gl_exact_import_projection_and_real_resources");
    }
    ~ImportedOriginGlFixture(){release_resources();}
    static uint64_t mesh_buffer_inventory(const GpuPaintMeshResources& mesh){
        const GLuint buffers[]={mesh.vertex_vbo,mesh.index_ibo,mesh.source_position_buffer,mesh.source_facet_index_buffer,
            mesh.source_chunk_facet_buffer,mesh.source_facet_normal_ssbo,mesh.facet_neighbor_ssbo,mesh.facet_state_tbo_buffer,
            mesh.domain_facet_desc_ssbo,mesh.domain_page_desc_ssbo,mesh.domain_cell_desc_ssbo,mesh.domain_neighbor_ssbo,
            mesh.domain_cell_state_tbo_buffer,mesh.sparse_domain.root_link_ssbo,mesh.sparse_domain.child_block_pool_ssbo,
            mesh.sparse_domain.pool_metadata_ssbo};
        GLint old=0;glGetIntegerv(GL_COPY_READ_BUFFER_BINDING,&old);std::set<GLuint> seen;uint64_t bytes=0u;
        for(GLuint buffer:buffers)if(buffer&&seen.insert(buffer).second){require(glIsBuffer(buffer),"actual source buffer is live");
            glBindBuffer(GL_COPY_READ_BUFFER,buffer);GLint64 size=0;glGetBufferParameteri64v(GL_COPY_READ_BUFFER,GL_BUFFER_SIZE,&size);
            require(size>0,"actual source positive GL allocation");bytes+=uint64_t(size);}
        glBindBuffer(GL_COPY_READ_BUFFER,GLuint(old));require(glGetError()==GL_NO_ERROR&&bytes>0u,"actual source unique buffer inventory");return bytes;
    }
    SurfacePaintHierarchySnapshot snapshot()const{
        const auto page=gpu.owner->current_page_baseline();SurfacePaintSparseStructuralStore projected;
        require(page.valid()&&page.receipt&&page.semantic_identity.logical_node_count<=reference_node_limit&&
            page.receipt->materialize_store(reference_node_limit,projected),"complete origin history reference within explicit fixture node bound");
        return projected.snapshot_receipt().snapshot();
    }
    SurfacePaintHierarchySnapshot cpu_reference(const TriangleSelector::TriangleSplittingData& data,
        const std::vector<GpuPaintStrokeBrushSample>& seeds,const ClipPlane& clip,float angle,uint32_t state,size_t& selected){
        ClippedFillProbe oracle(gpu.mesh,palette);oracle.deserialize(data,true);selected=oracle.cpu_apply(seeds,clip,angle,state);
        GpuPaintAuthorityReloadImportRequest import;import.volume_id=volume->id().id;import.facet_count=request.facet_count;
        import.new_epoch_revision={1u,1u,1u,0u};import.structural_node_budget=reference_node_limit;import.allow_empty_value=true;
        GpuPaintSparseHierarchyStoreOwner canonical;GpuPaintAuthorityReloadImportReport report;
        require(gpu_paint_import_authority_store_from_annotation(oracle.serialize(),import,canonical,report)==
            GpuPaintAuthorityReloadImportStatus::Imported&&report.semantic_equivalence_verified,"original CPU bucket complete independent canonical reference");
        return canonical.store.snapshot_receipt().snapshot();
    }
    void initialize_resources(){
        renderer.init_mesh_resources(render,0,gpu.mesh,1u,source_chunk_tree);render.lightweight_overlay=true;
        render.canonical_frame_cache_scope_isolated=true;render.paged_store_residency=gpu.source;
        pipeline.init_mesh_resources(stroke,0,gpu.mesh,source_chunk_tree,1u,&render);resources_initialized=true;
        require(render.initialized&&stroke.initialized&&render.mesh_revision==1u&&render.domain_revision==1u&&
            stroke.source_facet_count==request.facet_count&&stroke.render_mesh_resources==&render,
            "origin GL pipeline tuple must come from actual production resource initialization");
        stroke.persistent_hierarchy_memory_budget.budget_bytes=full_budget?full_budget:gpu.options.total_residency_budget_bytes;
    }
    void release_resources(){if(resources_initialized){pipeline.release_mesh_resources(stroke);renderer.release_mesh_resources(render);resources_initialized=false;}}
    void sample(FillMetrics& metrics,const char* phase){
        metrics.sample_host(phase,surface_paint_host_memory().stats().used_bytes);
        std::cout<<"ImportedOriginMemory phase="<<phase<<" runtime_requested_bytes="
            <<gpu_paint_persistent_hierarchy_working_owned_resident_bytes(gpu.fixture.runtime)
            <<" residency_requested_bytes="<<(render.paged_store_residency?render.paged_store_residency->resident_bytes():0u)
            <<" host_accounted_bytes="<<surface_paint_host_memory().stats().used_bytes<<" queue_bytes="<<gpu.queue.bytes()<<'\n';
    }
    void capture(uint64_t token){snapshots.emplace_back(std::make_unique<Model>(model));baselines.push_back(gpu.owner->current_page_baseline());
        values.push_back(snapshot());tokens.push_back(token);}
    uint64_t publish_model(){
        const auto baseline=gpu.owner->current_page_baseline();GpuPaintHierarchyCompatibilityPrepareRequest prep;
        prep.rollout_stage=GpuPaintHierarchyRolloutStage::HierarchyAuthority;prep.volume_id=volume->id().id;
        prep.mesh_hash=request.key.mesh_hash;prep.revision=baseline.revision;prep.source_annotation_timestamp=volume->mmu_segmentation_facets.timestamp();
        prep.structural_store_published=true;prep.has_pending_work=false;prep.immutable_worker_inputs=true;prep.cancellation_requested=&cancelled;prep.budget=SurfacePaintCompatibilityBudget::unlimited();
        prep.budget.max_accounted_bytes=SurfacePaintCompatibilityEncodedMemoryLease::process_limit_bytes();prep.preparation_byte_limit=24u<<20u;
        GpuPaintHierarchyCompatibilityCandidate candidate;GpuPaintHierarchyCompatibilityReport report;
        require(gpu_paint_prepare_page_final_compatibility(compatibility,baseline,gpu.mesh,prep,candidate,report)==
            GpuPaintHierarchyCompatibilityStatus::Prepared,"origin GL native exact Model publication candidate");
        GpuPaintHierarchyCompatibilityHistoryReceipt history;
        require(gpu_paint_capture_hierarchy_compatibility_history_receipt(candidate,history),"origin GL exact history receipt");
        GpuPaintAuthorityProjectClaim claim;claim.key=request.key;claim.authority.volume_id=volume->id().id;
        claim.authority.mesh_hash=request.key.mesh_hash;claim.authority.store_revision=baseline.revision;
        claim.authority.store_identity=candidate.store_identity();
        GpuPaintAuthorityProjectPublication publication;publication.key=request.key;publication.authority.claim=claim.authority;
        publication.authority.barrier=candidate.barrier_token();publication.authority.annotation_token=candidate.annotation_token();
        GpuPaintAuthorityCompatibilityReceipt proof;proof.source_revision=history.revision;proof.store_identity=history.store_identity;
        proof.annotation_token=history.annotation_token;proof.barrier=history.barrier;proof.source_topology_hash=history.topology_hash;
        proof.topology=history.topology;proof.canonical_topology=history.canonical_topology;proof.composed_projection=history.composed_projection;
        publication.compatibility_receipt=std::move(proof);const uint64_t token=candidate.annotation_token();
        GpuPaintAuthorityProjectRegistry prepared(registry);GpuPaintAuthorityProjectReport project;
        require(prepared.claim_canonical_page(claim,gpu.owner,baseline,candidate,project)==GpuPaintAuthorityProjectStatus::Applied&&
            gpu_paint_publish_page_final_compatibility(compatibility,candidate,baseline,gpu.mesh,volume->mmu_segmentation_facets,report)==
                GpuPaintHierarchyCompatibilityStatus::Published&&prepared.publish(publication,project)==GpuPaintAuthorityProjectStatus::Applied,
            "origin GL actual Model and Registry publication");
        registry.swap(prepared);return token;
    }
    TriangleSelector::TriangleSplittingData current_selector_data(){
        const auto baseline=gpu.owner->current_page_baseline();
        if(!baseline.page_authority){
            const auto current=gpu.owner->current();uint64_t model_token=0u;
            require(current&&current->kind()==GpuPaintCanonicalStoreValueKind::StoreProjection&&
                baseline.cpu_store_fallback_available&&baseline.compatibility_identity_available&&baseline.receipt&&
                baseline.receipt->store_receipt().valid()&&imported_origin.initialized&&
                baseline.compatibility_identity==imported_origin.store.identity()&&
                baseline.receipt->store_receipt().hierarchy_shared()==imported_origin.store.hierarchy_shared()&&
                gpu_paint_authority_annotation_token(volume->mmu_segmentation_facets.get_data(),model_token)&&
                !tokens.empty()&&model_token==tokens.front()&&
                gpu_paint_page_close_publication_current(registry,request.key,gpu.owner,baseline,model_token),
                "CPU-origin selector input must retain the genuine exact imported Store/Model publication proof");
            // This Model payload was exactly imported into the shared Store.
            // Page-only on-demand projection is inapplicable to this origin.
            std::cout<<"ImportedOriginSelectionSource source=published_cpu_store_projection shared_import_backing=1"
                <<" exact_model_token=1 page_authority=0\n";
            return volume->mmu_segmentation_facets.get_data();
        }
        const auto original=gpu.owner->current();warm_projection_original=original;
        auto data=gpu.exact_selector_data();
        require(gpu.owner->current()!=original&&gpu.owner->current_page_baseline().receipt==baseline.receipt&&
            !gpu.owner->current()->compatibility_identity_available(),
            "real native selector projection replaces only the Value backing and retains the exact Page/history proof");
        return data;
    }
    void fill(const Vec3f& hit,uint32_t target_state,FillMetrics& metrics){
        fill_sample(clipped_fill_source_hit(gpu.mesh,hit,target_state),target_state,metrics);
    }
    void fill_sample(GpuPaintStrokeBrushSample seed,uint32_t target_state,FillMetrics& metrics){
        seed.state_value=target_state;
        const auto started=std::chrono::steady_clock::now();
        GpuPaintQueuedStroke input;input.object_id=request.key.object_id;input.volume_id=volume->id().id;
        input.mesh_idx=0;input.mesh_revision=1u;input.operation=GpuPaintOperationKind::Fill;input.cursor=seed.cursor_type;
        input.target=target_state;input.radius=seed.radius;input.fill_angle=30.f;
        require(gpu.queue.begin(std::move(input),seed),"origin GL real sealed EdgeFill30 queue");gpu.queue.seal();
        const auto sealed=gpu.queue.pending.front();auto stage=std::chrono::steady_clock::now();
        const auto record=[&](const char* phase){const auto now=std::chrono::steady_clock::now();
            std::cout<<"ImportedOriginGlStage phase="<<phase<<" actual_asset="<<actual_asset<<" elapsed_ms="
                <<std::chrono::duration<double,std::milli>(now-stage).count()<<'\n';stage=now;sample(metrics,phase);};
        const auto data=current_selector_data();size_t selected=0u;record("selector_projection");
        const auto expected=cpu_reference(data,sealed->samples,sealed->clipping,30.f,target_state,selected);record("original_cpu_bucket_oracle");
        ClippedFillProbe selector(gpu.mesh,palette);selector.deserialize(data,true);selector.simulate_failed_hover_attempt();
        GpuPaintRegionEdit edit;
        require(selector.build_gpu_region_edit(GpuPaintOperationKind::Fill,sealed->samples.front().p0,sealed->samples.front().facet_hint,
            target_state,30.f,0.f,edit,&sealed->samples)&&!edit.cells.empty(),"origin GL actual native edge resolver from sealed source samples");
        record("native_readonly_resolve");
        edit.base_revision=gpu.owner->current_page_baseline().revision;
        std::vector<GpuPaintPersistentHierarchyWorkingSegment> segments;
        require(gpu_paint_build_region_segments(edit,request.facet_count,segments,1u),"origin GL native Region producer");
        GpuPaintPersistentHierarchyWorkingWire wire;GpuPaintPersistentHierarchyWorkingWireAppendState append;
        GpuPaintPersistentHierarchyWorkingReport report;
        for(const auto& segment:segments)require(gpu_paint_append_persistent_hierarchy_working_wire(segment,target_state,request.facet_count,
            wire,append,report)==GpuPaintPersistentHierarchyWorkingStatus::Success,"origin GL actual typed Region wire");
        record("typed_region_transport");
        gpu.queue.executing=sealed->id;gpu.commit_wire(wire,GpuPaintCanonicalPageAuthorityOperation::RegionCells);
        record("native_gpu_page_work");
        require(snapshot()==expected&&gpu.queue.mark_authority_committed(sealed->id)&&gpu.queue.complete(sealed->id),
            "origin GL exact CPU bucket versus native GPU Page and queue completion");
        render.paged_store_residency=gpu.source;const auto token=publish_model();record("exact_model_registry_publication");capture(token);
        record("complete_canonical_snapshot_capture");
        application_snapshot=gpu.owner->history_cursor()+1u;
        std::cout<<"ImportedOriginEdgeFill angle=30 selected_leaves="<<selected<<" cells="<<edit.cells.size()
            <<" descriptors="<<segments.size()<<" target="<<target_state<<" history="<<gpu.owner->history_size()
            <<" exact_cpu_oracle=1 consumed_sealed_samples=1 cpu_fallback=0 elapsed_ms="
            <<std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count()<<'\n';
        sample(metrics,"origin_gl_real_edge_fill_and_model_published");
    }
    void check_application_edge(size_t destination){
        std::vector<UndoRedo::Snapshot> snapshots;
        for(size_t time=0;time<4u;++time){UndoRedo::SnapshotData data;
            data.snapshot_type=time==0u?UndoRedo::SnapshotType::EnteringGizmo:UndoRedo::SnapshotType::GizmoAction;
            snapshots.emplace_back("Paint origin history",time,model.id().id,data);}
        const std::map<size_t,uint64_t> transitions{{2u,volume->id().id},{3u,volume->id().id}};
        const GpuPaintApplicationHistoryProofs proofs{{2u,{1u,volume->id().id}},{3u,{2u,volume->id().id}}};
        const std::vector<GpuPaintApplicationHistoryPosition> positions{{volume->id().id,gpu.owner->history_cursor(),gpu.owner->history_size(),gpu.owner->history_horizon()}};
        GpuPaintPageHistoryNavigationAdmission facts;facts.painter_on=true;facts.same_project=true;facts.local_unpublished_page=true;
        facts.coordinator_not_required=true;facts.accepted_input_idle=gpu.queue.pending.empty();facts.finalization_idle=true;
        facts.history_idle=true;facts.no_close_request=true;facts.no_conversion=true;facts.no_scene_handoff=true;
        facts.exact_page_context=gpu.owner->current_page_baseline().valid()&&gpu.owner->current()->page_backed()&&gpu.owner->history_size()!=0u;
        facts.exact_page_transition=gpu_paint_history_target_available(snapshots,application_snapshot,destination)&&
            gpu_paint_history_target_is_exact(proofs,transitions,positions,application_snapshot,destination);
        facts.within_application_boundary=!gpu_paint_history_crosses_application_boundary(snapshots,application_snapshot,destination);
        require(gpu_paint_unpublished_page_history_navigation_allowed(facts),"real directed application policies must admit this adjacent retained history edge");
    }
    void navigate(size_t index,FillMetrics& metrics){
        check_application_edge(index+1u);
        volume->mmu_segmentation_facets.assign(snapshots.at(index)->objects.front()->volumes.front()->mmu_segmentation_facets);
        const auto payload=volume->mmu_segmentation_facets.get_data();const auto epoch=volume->mmu_segmentation_facets.timestamp();
        const auto previous=gpu.owner->current();const auto previous_cursor=gpu.owner->history_cursor();
        const auto installed=render.paged_store_residency;
        GpuPaintCanonicalStoreHistoryPreflight preflight;GpuPaintCanonicalPageBaseline target_baseline;GpuPaintCanonicalStoreShadowReport shadow;
        const auto direction=index<previous_cursor?GpuPaintCanonicalStoreHistoryDirection::Undo:GpuPaintCanonicalStoreHistoryDirection::Redo;
        require(gpu.owner->prepare_page_history_transition(direction,preflight,target_baseline,shadow)==GpuPaintCanonicalStoreShadowStatus::HistoryPrepared&&
            target_baseline.receipt==baselines.at(index).receipt,"origin GL official adjacent preflight");
        size_t polls=0u;const auto started=std::chrono::steady_clock::now();
        const auto deadline=started+std::chrono::seconds(30);
        GpuPaintPageResidencyTransitionStatus status;
        do{require(++polls<=10000u&&std::chrono::steady_clock::now()<deadline,"origin GL residency preparation must finish without an indefinite retry loop");
            status=pipeline.stage_or_poll_page_authority_residency(render,stroke,target_baseline,target_baseline.revision,
                render.page_authority_residency_pending,true);
            require(status!=GpuPaintPageResidencyTransitionStatus::Rejected,"origin GL lower residency preparation is an independent positive precondition");
            if(status==GpuPaintPageResidencyTransitionStatus::Pending)std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }while(status==GpuPaintPageResidencyTransitionStatus::Pending);
        require(status==GpuPaintPageResidencyTransitionStatus::Prepared&&gpu.owner->current()==previous&&
            gpu.owner->history_cursor()==previous_cursor&&render.paged_store_residency==installed,
            "Prepared GPU target must retain both old authority and installed renderer until annotation proof is ready");
        sample(metrics,"origin_gl_real_pipeline_prepared_owner_unchanged");
        std::shared_ptr<GpuPaintCanonicalStoreOwner> leased_owner;std::shared_ptr<const GpuPaintCanonicalStoreValue> checkpoint;
        GpuPaintAuthorityCompatibilityReceipt receipt;GpuPaintAuthorityProjectReport project;
        auto reject_owner=gpu.owner;auto reject_value=previous;GpuPaintAuthorityCompatibilityReceipt reject_receipt;
        GpuPaintAuthorityProjectReport rejected;
        require(registry.lease_published_page_checkpoint_for_painter(request.key,target_baseline.root_count,
            target_baseline.revision.mesh_revision,target_baseline.revision.domain_revision,tokens.at(index)^1u,
            reject_owner,reject_value,reject_receipt,rejected)!=GpuPaintAuthorityProjectStatus::Ready&&
            gpu_paint_page_history_annotation_project_admission(rejected)==GpuPaintHierarchyCompatibilityAdmission::Rejected&&
            !gpu_paint_page_history_annotation_automatic_retry(gpu_paint_page_history_annotation_project_admission(rejected))&&
            reject_owner==gpu.owner&&reject_value==previous&&gpu.owner->current()==previous&&
            render.paged_store_residency==installed&&gpu.owner->history_cursor()==previous_cursor,
            "real invalid annotation token must reject with Prepared GPU target and unchanged owner/renderer rather than infinite retry");
        const auto lease=registry.lease_published_page_checkpoint_for_painter(request.key,target_baseline.root_count,
            target_baseline.revision.mesh_revision,target_baseline.revision.domain_revision,tokens.at(index),leased_owner,checkpoint,receipt,project);
        uint64_t live_model_token=0u;
        require(gpu_paint_authority_annotation_token(volume->mmu_segmentation_facets.get_data(),live_model_token),
            "origin GL loaded Model token computation");
        const auto live=gpu.owner->current_page_baseline();
        std::cout<<"ImportedOriginGlLease index="<<index<<" is_origin="<<(index==0u)
            <<" status="<<unsigned(lease)<<" core_status="<<unsigned(project.core_status)
            <<" expected_model_token="<<tokens.at(index)<<" live_model_token="<<live_model_token
            <<" target_mesh_revision="<<target_baseline.revision.mesh_revision
            <<" target_domain_revision="<<target_baseline.revision.domain_revision
            <<" target_commit_revision="<<target_baseline.revision.commit_revision
            <<" target_stroke="<<target_baseline.revision.stroke_id
            <<" target_page_authority="<<target_baseline.page_authority
            <<" current_commit_revision="<<live.revision.commit_revision<<" current_stroke="<<live.revision.stroke_id
            <<" roots="<<target_baseline.root_count<<" leased_owner_matches="<<(leased_owner==gpu.owner)
            <<" checkpoint_present="<<bool(checkpoint)<<" actual_pipeline_prepared=1\n";
        if(index==0u&&lease!=GpuPaintAuthorityProjectStatus::Ready)
            require(false,"IMPORTED_ORIGIN_GL_ANNOTATION_BASELINE_RED: actual GPU residency is Prepared but the published imported-origin annotation checkpoint is unavailable");
        require(lease==GpuPaintAuthorityProjectStatus::Ready&&leased_owner==gpu.owner&&checkpoint,"origin GL actual annotation checkpoint lease");
        require(gpu_paint_page_history_annotation_project_admission(project)==GpuPaintHierarchyCompatibilityAdmission::Ready,
            "real valid retained checkpoint is ready under the production annotation policy");
        if(index==0u)require(receipt.proof_kind==GpuPaintAuthorityCompatibilityProofKind::ExactImportOrigin&&
            !receipt.topology&&!receipt.canonical_topology&&receipt.source_topology_hash==0u&&
            receipt.barrier.barrier_version==kSurfacePaintExactImportBarrierVersion,
            "imported-origin annotation proof retains exact v2 seal without synthetic topology");
        else require(receipt.proof_kind==GpuPaintAuthorityCompatibilityProofKind::FullTopology&&receipt.topology&&receipt.canonical_topology,
            "native Page history retains complete real topology publication");
        if(index==1u&&previous_cursor==2u){
            require(warm_projection_original.expired()&&checkpoint&&checkpoint->page_baseline().receipt==baselines.at(1u).receipt&&
                !checkpoint->compatibility_identity_available(),
                "expired original Published Value must rebind the actual retained warm replacement through complete Page proof");
            std::cout<<"ImportedOriginWarmProjection original_value_expired=1 actual_retained_replacement=1 optional_compat_identity=0 full_page_proof=1\n";
        }
        GpuPaintHierarchyCompatibilityOwner prepared;GpuPaintHierarchyCompatibilityReport compatibility_report;
        const auto baseline_status=gpu_paint_prepare_published_page_history_baseline(registry,request.key,gpu.owner,target_baseline,
            *volume,volume->mesh_ptr(),epoch,compatibility,prepared,compatibility_report);
        require(gpu_paint_page_history_annotation_compatibility_admission(baseline_status)==GpuPaintHierarchyCompatibilityAdmission::Ready,
            "actual completed annotation baseline is ready under the production History policy");
        if(index==0u&&baseline_status!=GpuPaintHierarchyCompatibilityStatus::Published)
            require(false,"IMPORTED_ORIGIN_GL_ANNOTATION_BASELINE_RED: real Prepared GPU target cannot pass the imported-origin private annotation baseline");
        require(baseline_status==GpuPaintHierarchyCompatibilityStatus::Published&&gpu.owner->current()==previous&&
            render.paged_store_residency==installed&&volume->mmu_segmentation_facets.timestamp()==epoch&&
            volume->mmu_segmentation_facets.get_data()==payload,"private origin annotation baseline must be atomic");
        GpuPaintAuthorityProjectRegistry private_registry(registry);GpuPaintAuthorityCompatibilityHistoryReuse reuse;
        require(private_registry.rebind_published_page_checkpoint_for_painter(request.key,gpu.owner,checkpoint,target_baseline,
            tokens.at(index),reuse,project)==GpuPaintAuthorityProjectStatus::Applied,"origin GL private Registry rebind");
        require(gpu.owner->commit_history_transition(preflight,shadow)==GpuPaintCanonicalStoreShadowStatus::HistorySwitched,"origin GL commit official epoch");
        status=pipeline.stage_or_poll_page_authority_residency(render,stroke,target_baseline,target_baseline.revision,
            render.page_authority_residency_pending,false);
        require(status==GpuPaintPageResidencyTransitionStatus::Ready&&!render.page_authority_residency_pending&&
            render.paged_store_residency!=installed&&render.paged_store_residency->staged_page_baseline().receipt==target_baseline.receipt,
            "actual pipeline install must use the exact verified target after owner commit");
        compatibility=std::move(prepared);registry.swap(private_registry);gpu.source=render.paged_store_residency;application_snapshot=index+1u;
        require(snapshot()==values.at(index)&&gpu.owner->history_size()==2u&&gpu.owner->history_cursor()==index&&
            gpu_paint_page_close_publication_current(registry,request.key,gpu.owner,target_baseline,tokens.at(index)),
            "origin GL complete Page/cursor/close proof after real application history handoff");
        std::cout<<"ImportedOriginGlHistory index="<<index<<" target_page_authority="<<target_baseline.page_authority
            <<" target_store_projection="<<(index==0u)<<" actual_pipeline_prepared=1 annotation_baseline_prepared=1"
            <<" owner_commit_then_install=1 polls="<<polls<<" history=2 canonical_equal=1 cpu_fallback=0"
            <<" elapsed_ms="<<std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count()<<'\n';
        sample(metrics,"origin_gl_annotation_registry_owner_and_residency_switched");
    }
    void compare_render(size_t index,FillMetrics& metrics,const SurfacePaintHierarchySnapshot* expected_value=nullptr){
        const auto started=std::chrono::steady_clock::now();
        const auto source=gpu.source;const auto current=gpu.owner->current();const auto cursor=gpu.owner->history_cursor();
        const auto draw=[&](GpuPaintMeshResources& mesh){
            auto* shader=wxGetApp().get_shader("gpu_paint_gouraud");require(shader,"origin actual registry shader");
            require(mesh.paged_store_residency&&mesh.initialized,"actual renderer has initialized geometry and a bound residency");
            const auto draw_owner=mesh.paged_store_residency->canonical_store_owner();
            const auto current_value=draw_owner?draw_owner->current():nullptr;
            const auto baseline=draw_owner?draw_owner->current_page_baseline():GpuPaintCanonicalPageBaseline{};
            const auto staged=mesh.paged_store_residency->staged_page_baseline();
            const bool trusted_origin=current_value&&current_value->kind()==GpuPaintCanonicalStoreValueKind::StoreProjection&&
                baseline.cpu_store_fallback_available&&baseline.compatibility_identity_available;
            require(draw_owner&&current_value&&baseline.valid()&&!draw_owner->page_authority_circuit_broken()&&
                (draw_owner->page_authority_active()||trusted_origin)&&baseline.default_state==SurfacePaintState::Unpainted&&
                baseline.receipt==staged.receipt&&baseline.archive==staged.archive&&baseline.revision==staged.revision&&
                baseline.semantic_identity==staged.semantic_identity&&baseline.root_count==mesh.source_facet_count&&
                mesh.mesh_revision==baseline.revision.mesh_revision&&mesh.domain_revision==baseline.revision.domain_revision&&
                mesh.source_position_buffer&&mesh.source_position_tbo_texture&&mesh.source_facet_index_buffer&&
                mesh.source_facet_index_tbo_texture&&mesh.source_facet_normal_ssbo&&mesh.source_facet_normal_tbo_texture&&mesh.index_count>0,
                "normal draw enablement requires the genuine exact owner/trusted Store origin and initialized same-scope source geometry");
            // init_mesh_resources deliberately starts disabled. PainterIntegration
            // enables only after this exact restore/admission contract; history
            // install merely changes residency. This is caller configuration,
            // never a grant of Page authority or a fabricated GPU-ready flag.
            mesh.enabled_for_mesh=true;
            const auto view=mesh.paged_store_residency->view();target.clear();shader->start_using();
            // Normal painter drawing inherits caller-owned guide uniforms.
            // A freshly linked shader starts z_range at(0,0), which clips this
            // front-facing cube entirely. Set the same unclipped/no-guide
            // contract used by the real entry caller, independently per program.
            const std::array<float,2> z_range{{-std::numeric_limits<float>::max(),std::numeric_limits<float>::max()}};
            shader->set_uniform("z_range",z_range);
            shader->set_uniform("slope.actived",false);
            shader->set_uniform("slope.normal_z",0.f);
            const Matrix3d world_normal=Matrix3d::Identity();
            shader->set_uniform("slope.volume_world_normal_matrix",world_normal);
            shader->set_uniform("gpu_height_preview_enabled",false);
            shader->set_uniform("gpu_height_preview_z",std::array<float,2>{{0.f,0.f}});
            shader->set_uniform("uniform_color",palette.front());
            const GLint z_location=shader->get_uniform_location("z_range");
            std::array<float,2> actual_z{};require(z_location>=0,"actual normal shader must expose painter z-range guide");
            glGetUniformfv(shader->get_id(),z_location,actual_z.data());
            require(actual_z==z_range,"normal draw must bind a genuinely unclipped world Z range, not rely on previous program state");
            const bool drawn=renderer.render_mesh(mesh,palette,Transform3d::Identity(),render_camera,Transform3d::Identity(),
                {{0.f,0.f,0.f,1.f}},false,RenderBackend::SparsePreview,false,false,0u,&view,true);
            std::cout<<"ImportedOriginRenderAdmission enabled_for_mesh="<<mesh.enabled_for_mesh<<" trusted_store_origin="<<trusted_origin
                <<" owner_page_authority="<<draw_owner->page_authority_active()<<" source_facets="<<mesh.source_facet_count
                <<" view_roots="<<view.root_count<<" view_resident="<<view.resident<<" view_verified="<<view.publication_verified
                <<" drawn="<<drawn<<" path="<<unsigned(mesh.last_render_path_state)<<" used_gpu="<<mesh.last_render_used_gpu
                <<" provisional="<<mesh.last_render_provisional<<" caller_z_range_initialized=1 caller_slope_active=0 caller_height_hover=0"
                <<" caller_base_color_opaque=1\n";
            require(drawn&&mesh.last_render_used_gpu&&!mesh.last_render_provisional,
                "original Store and terminal Page values must render through the actual committed sparse GPU view");
            const auto pixels=target.pixels();size_t nonblank=0u;
            for(size_t i=0;i<pixels.size();i+=4u)nonblank+=pixels[i]>30u||pixels[i+1u]>30u||pixels[i+2u]>30u;
            require(nonblank>20u,"origin actual display must not disappear");return pixels;
        };
        const auto actual=draw(render);auto reference=height_triangle_reference_source(expected_value?*expected_value:values.at(index),request.facet_count,
            gpu.work,gpu.publish,gpu.options);
        GpuPaintMeshResources oracle;renderer.init_mesh_resources(oracle,0,gpu.mesh,1u,nullptr);oracle.lightweight_overlay=true;
        oracle.canonical_frame_cache_scope_isolated=true;oracle.paged_store_residency=reference;
        std::vector<uint8_t> expected;
        try{expected=draw(oracle);}catch(...){renderer.release_mesh_resources(oracle);throw;}
        renderer.release_mesh_resources(oracle);size_t differences=0u;
        for(size_t i=0;i<actual.size();++i)differences+=std::abs(int(actual[i])-int(expected[i]))>2;
        require(differences==0u&&gpu.owner->current()==current&&gpu.owner->history_cursor()==cursor&&gpu.source==source&&glGetError()==GL_NO_ERROR,
            "independent canonical Page FBO reference must equal current installed origin/terminal pixels without changing authority");
        std::cout<<"ImportedOriginGlPixels index="<<index<<" nonblank=1 different_channels="<<differences<<" absolute_channel_tolerance=2 authority_unchanged=1 elapsed_ms="
            <<std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count()<<'\n';
        sample(metrics,"origin_gl_current_pixels_match_independent_canonical_page");
    }
    void reenter(FillMetrics& metrics){
        const auto owner=gpu.owner;const auto history=owner->history_size(),cursor=owner->history_cursor();
        const auto annotation=volume->mmu_segmentation_facets.get_data();const auto epoch=volume->mmu_segmentation_facets.timestamp();
        release_resources();gpu_paint_persistent_hierarchy_working_release(gpu.fixture.runtime);gpu.source.reset();
        GpuPaintAuthorityRuntimeRestoreCandidate restored;GpuPaintAuthorityRuntimeRestoreReport report;
        require(gpu_paint_prepare_authority_runtime_restore(registry,volume->mesh(),volume->mmu_segmentation_facets,request,restored,report)==
            GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable&&restored.page_owner==owner&&!restored.entry_import&&!report.imported_new_epoch,
            "origin GL real durable reentry must not replace the retained history with a new import");
        gpu.source=stage_current_page(owner,gpu.work,gpu.publish,gpu.options);initialize_resources();
        require(owner->history_size()==history&&owner->history_cursor()==cursor&&volume->mmu_segmentation_facets.timestamp()==epoch&&
            volume->mmu_segmentation_facets.get_data()==annotation,"origin GL reentry must preserve Model epoch/payload and full history");
        std::cout<<"ImportedOriginGlReentry same_owner=1 new_import=0 preserved_history="<<history<<" preserved_cursor="<<cursor<<" real_resource_release_reinit=1\n";
        sample(metrics,"origin_gl_durable_restore_and_real_renderer_reentry");
    }
};
void imported_origin_history_gl_case(GLuint work,GLuint publish,FillMetrics& metrics){
    ImportedOriginGlFixture fixture(work,publish,metrics);
    fixture.fill(Vec3f(8.f,0.f,25.f),3u,metrics);fixture.fill(Vec3f(0.f,8.f,25.f),4u,metrics);
    fixture.navigate(1u,metrics);fixture.navigate(0u,metrics);fixture.compare_render(0u,metrics);
    require(!fixture.gpu.owner->page_authority_active()&&fixture.gpu.owner->history_cursor()==0u&&
        fixture.gpu.owner->history_size()==2u&&!gpu_paint_legacy_edit_preserves_page_history(fixture.gpu.owner.get()),
        "CPU origin retains its own authority class while native redo prevents unsafe editing demotion");
    fixture.reenter(metrics);fixture.compare_render(0u,metrics);
    fixture.navigate(1u,metrics);fixture.navigate(2u,metrics);fixture.compare_render(2u,metrics);
    require(fixture.gpu.queue.pending.empty()&&!fixture.gpu.queue.failed&&fixture.gpu.owner->history_cursor()==2u,
        "origin application Undo/close/reentry/Redo leaves native input usable");
    std::cout<<"ImportedOriginGlResult actual_edge30_fills=2 real_runtime_import=1 origin_initial_topology_receipt=0"
        <<" real_pipeline_prepare_and_install=1 private_annotation_registry_handoff=1 model_assign_snapshots=1"
        <<" origin_undo_close_reentry=1 undo2_redo2=1 exact_canonical=1 current_fbo=1 history=2"
        <<" cpu_fallback=0 infinite_retry=0 actual_plater_wx=0\n";
}
void empty_origin_native_history_reseed_denied(ImportedOriginGlFixture& fixture,const char* phase){
    std::vector<UndoRedo::Snapshot> metadata;
    for(size_t time=0u;time<4u;++time){UndoRedo::SnapshotData data;data.snapshot_type=time==0u?
        UndoRedo::SnapshotType::EnteringGizmo:UndoRedo::SnapshotType::GizmoAction;
        metadata.emplace_back("Native paint snapshot",time,fixture.model.id().id,data);}
    const auto navigation=gpu_paint_capture_application_history_navigation(metadata,3u,1u);
    require(navigation.valid&&!navigation.crosses_boundary,"native-history denial uses genuine available snapshot metadata");
    const auto owner=fixture.gpu.owner;const auto current=owner->current();const auto cursor=owner->history_cursor();
    const auto history=owner->history_size();const auto source=fixture.gpu.source;
    std::shared_ptr<const GpuPaintAuthorityImportedSnapshotNavigation> context;GpuPaintAuthorityProjectReport project;
    require(fixture.registry.capture_imported_snapshot_navigation(fixture.request.key,fixture.request.facet_count,1u,1u,
        owner,navigation,1u,fixture.tokens.at(1u),fixture.snapshots.at(1u)->objects.front()->volumes.front()->mmu_segmentation_facets.timestamp(),
        context,project)!=GpuPaintAuthorityProjectStatus::Ready&&!context&&owner->current()==current&&owner->history_cursor()==cursor&&
        owner->history_size()==history&&source==fixture.gpu.source&&fixture.gpu.queue.pending.empty()&&!fixture.gpu.queue.failed&&
        gpu_paint_page_close_publication_current(fixture.registry,fixture.request.key,owner,owner->current_page_baseline(),
            fixture.tokens.at(cursor)),
        "actual native Page history, including cursor0 with retained Redo, must never qualify for imported CPU snapshot epoch retirement");
    std::cout<<"EmptyOriginNativeReseedDenied phase="<<phase<<" page_authority="<<owner->page_authority_active()
        <<" history="<<history<<" cursor="<<cursor<<" registry_owner_queue_unchanged=1\n";
}
void empty_origin_native_edge_fill_history_gl_case(GLuint work,GLuint publish,FillMetrics& metrics){
    const TriangleSelector::TriangleSplittingData genuinely_empty;
    ImportedOriginGlFixture fixture(work,publish,metrics,make_cube(35.,35.,35.),&genuinely_empty,
        clipped_fill_reference_nodes,false,true);
    const auto original=fixture.volume->mmu_segmentation_facets.get_data();
    const auto original_epoch=fixture.volume->mmu_segmentation_facets.timestamp();
    require(original.triangles_to_split.empty()&&original.bitstream.empty()&&fixture.values.front().nodes.empty(),
        "empty native history must begin at the genuine all-default Model value");
    fixture.fill(Vec3f(8.f,0.f,25.f),3u,metrics);fixture.fill(Vec3f(0.f,8.f,25.f),4u,metrics);
    require(fixture.gpu.owner->history_size()==2u&&fixture.gpu.owner->history_cursor()==2u&&fixture.gpu.owner->page_authority_active(),
        "first and second Fill on a fresh empty annotation must both create native GPU history");
    empty_origin_native_history_reseed_denied(fixture,"native_page_current");
    fixture.navigate(1u,metrics);fixture.navigate(0u,metrics);
    empty_origin_native_history_reseed_denied(fixture,"empty_origin_with_native_redo");
    require(fixture.volume->mmu_segmentation_facets.get_data()==original&&fixture.volume->mmu_segmentation_facets.timestamp()==original_epoch&&
        fixture.gpu.owner->history_cursor()==0u&&fixture.gpu.owner->history_size()==2u&&!fixture.gpu.owner->page_authority_active(),
        "second native application Undo must restore the exact original empty annotation and epoch with both redo entries retained");
    fixture.compare_render(0u,metrics);fixture.reenter(metrics);fixture.compare_render(0u,metrics);
    fixture.navigate(1u,metrics);fixture.navigate(2u,metrics);fixture.compare_render(2u,metrics);
    require(fixture.gpu.queue.pending.empty()&&!fixture.gpu.queue.failed&&fixture.gpu.owner->history_cursor()==2u,
        "fresh-empty Undo2/reentry/Redo2 must leave native painting input usable");
    std::cout<<"EmptyOriginNativeHistoryResult empty_model_entry=1 actual_runtime_import=1 actual_pipeline_bootstrap=1"
        <<" manual_page_seed=0 topology_prepublication=0 real_sealed_edge30_fills=2 native_history=2 undo2_redo2=1"
        <<" origin_payload_epoch_preserved=1 exact_cpu_oracle=1 normal_renderer_nonblank=1 independent_fbo=1"
        <<" durable_reentry=1 cpu_fallback=0 actual_plater_wx=0\n";
}

// Production re-entry used to install this genuine Pending metadata facade,
// then treat its intentionally unavailable renderer view as a failed entry.
// The existing reenter() helper waits before initialize_resources(), so it
// cannot witness the first frame. This fixture exercises that frame directly.
GpuPaintPageEntryPendingDisplayState pending_entry_state(
    ImportedOriginGlFixture& f, const TriangleSelectorPatch& selector,
    const CpuFacetStateMirror::MeshState* mirror=nullptr)
{
    const auto residency=f.render.paged_store_residency;
    const auto owner=residency?residency->canonical_store_owner():nullptr;
    const auto staged=residency?residency->staged_page_baseline():GpuPaintCanonicalPageBaseline{};
    uint64_t token=0u;
    require(gpu_paint_authority_annotation_token(f.volume->mmu_segmentation_facets.get_data(),token),
        "pending entry observes the actual retained Model annotation token");
    GpuPaintPageEntryPendingDisplayState state;
    state.conversion_active=true;
    state.selector_deferred=selector.has_deferred_state()||selector.source_geometry_deferred();
    state.cpu_mirror_deferred=mirror&&mirror->selector_state_deferred;
    state.input_idle=f.gpu.queue.pending.empty()&&!f.gpu.queue.failed;
    state.residency_pending=residency&&residency->status()==GpuPaintPagedStoreResidencyStatus::Pending;
    state.residency_matches=residency&&residency->matches(staged.revision,staged.semantic_identity);
    state.publication_current=gpu_paint_page_close_publication_current(f.registry,f.request.key,owner,staged,token);
    state.render_resources_ready=f.render.initialized&&f.render.lightweight_overlay&&f.render.index_count>0&&
        f.render.source_position_buffer&&f.render.source_facet_index_buffer&&
        f.render.source_position_tbo_texture&&f.render.source_facet_index_tbo_texture&&
        f.render.source_facet_normal_tbo_texture&&!f.palette.empty()&&
        f.palette.size()<=size_t(kSurfacePaintMaterialCount)+1u&&
        std::all_of(f.palette.begin(),f.palette.end(),[](const ColorRGBA& color){return !color.is_transparent();});
    state.page_authority_active=owner&&owner->page_authority_active();
    state.lookup_fault=f.render.hierarchy_lookup_fault_latched;
    state.circuit_broken=owner&&owner->page_authority_circuit_broken();
    return state;
}

void pending_entry_strict_denials(ImportedOriginGlFixture& f,
    const GpuPaintPageEntryPendingDisplayState& observed,
    const GpuPaintCanonicalPageBaseline& staged,const GpuPaintCanonicalPageBaseline& current)
{
    const auto owner=f.gpu.owner;const auto value=owner->current();
    const auto cursor=owner->history_cursor(),history=owner->history_size();
    const auto annotation=f.volume->mmu_segmentation_facets.get_data();
    const auto epoch=f.volume->mmu_segmentation_facets.timestamp();
    uint64_t token=0u;require(gpu_paint_authority_annotation_token(annotation,token),"negative entry Model token");
    size_t denials=0u;
    const auto denied=[&](const GpuPaintPageEntryPendingDisplayState& state,
        const GpuPaintCanonicalPageBaseline& candidate,const GpuPaintCanonicalPageBaseline& target,
        uint64_t mesh,uint64_t domain,uint32_t roots,const char* reason){
        require(!gpu_paint_page_entry_pending_wait_valid(state,candidate,target,mesh,domain,roots),
            "entry Pending exemption must not admit missing scope, stale identity, rejected resources or faults");
        ++denials;std::cout<<"NativeEntryPendingDenied reason="<<reason<<" no_wait_permission=1\n";
    };
    const auto deny_state=[&](GpuPaintPageEntryPendingDisplayState state,const char* reason){
        denied(state,staged,current,f.render.mesh_revision,f.render.domain_revision,f.request.facet_count,reason);};
    // Boolean inputs are the production policy's externally observed facts.
    // Identity/publication/resource negatives below use real owners and APIs.
    for(auto member:{&GpuPaintPageEntryPendingDisplayState::conversion_active,
        &GpuPaintPageEntryPendingDisplayState::input_idle,
        &GpuPaintPageEntryPendingDisplayState::residency_pending,
        &GpuPaintPageEntryPendingDisplayState::residency_matches,
        &GpuPaintPageEntryPendingDisplayState::render_resources_ready,
        &GpuPaintPageEntryPendingDisplayState::page_authority_active}){
        auto state=observed;state.*member=false;deny_state(state,"missing_required_entry_fact");}
    {auto state=observed;state.selector_deferred=false;state.cpu_mirror_deferred=false;
        deny_state(state,"selector_and_cpu_mirror_both_ready");}
    {auto state=observed;state.lookup_fault=true;deny_state(state,"lookup_fault_latched");}
    {auto state=observed;state.circuit_broken=true;deny_state(state,"owner_circuit_broken");}
    for(unsigned field=0u;field<3u;++field){auto foreign=f.request.key;
        if(field==0u)++foreign.project_identity;else if(field==1u)++foreign.volume_id;else foreign.mesh_hash^=1u;
        auto state=observed;
        state.publication_current=gpu_paint_page_close_publication_current(f.registry,foreign,owner,staged,token);
        require(!state.publication_current,"foreign publication key must really fail the Registry's public proof");
        deny_state(state,field==0u?"foreign_project":field==1u?"foreign_volume":"foreign_mesh");}
    {auto state=observed;
        state.publication_current=gpu_paint_page_close_publication_current(f.registry,f.request.key,owner,staged,token^1u);
        require(!state.publication_current,"wrong annotation token must really fail the retained Published receipt");
        deny_state(state,"wrong_annotation_token");}
    {auto foreign=std::make_shared<GpuPaintCanonicalStoreOwner>();GpuPaintCanonicalStoreShadowReport report;
        const auto origin=f.baselines.front();
        require(origin.receipt&&origin.cpu_store_fallback_available&&origin.compatibility_identity_available&&
            foreign->seed_store_projection(origin.receipt,origin.revision,origin.compatibility_identity,
                f.imported_origin.store.hierarchy_shared(),8u,report)==GpuPaintCanonicalStoreShadowStatus::Seeded,
            "different owner starts at the genuinely imported shared StoreProjection origin");
        for(size_t index=1u;index<f.baselines.size();++index){const auto accepted=f.baselines[index];
            auto retention=foreign->preflight_page_publication(accepted.receipt,accepted.revision,accepted.semantic_identity);
            GpuPaintCanonicalStorePublicationToken transaction;
            require(foreign->publish_terminal_page_transaction(accepted.receipt,accepted.revision,accepted.semantic_identity,
                8u,retention,transaction,report)==GpuPaintCanonicalStoreShadowStatus::Published&&
                foreign->commit_page_publication(transaction),"different owner replays the actual two accepted terminal Page receipts");}
        require(foreign->current_page_baseline().receipt==staged.receipt&&foreign->current_page_baseline().revision==staged.revision,
            "same Page tuple different authority owner control");
        auto state=observed;
        state.publication_current=gpu_paint_page_close_publication_current(f.registry,f.request.key,foreign,staged,token);
        require(!state.publication_current,"equal Page bytes do not bind a foreign owner to this Registry publication");
        deny_state(state,"equal_page_different_owner");}
    for(unsigned field=0u;field<5u;++field){auto wrong=staged;
        if(field==0u)++wrong.revision.commit_revision;
        else if(field==1u)++wrong.root_count;
        else if(field==2u)wrong.archive=std::make_shared<const GpuPaintWorkingPageArchive>(*staged.archive);
        else if(field==3u)wrong.receipt.reset();
        else wrong.page_authority=false;
        denied(observed,wrong,current,f.render.mesh_revision,f.render.domain_revision,f.request.facet_count,
            field==0u?"wrong_commit_revision":field==1u?"wrong_root_count":field==2u?"equal_archive_different_owner":
            field==3u?"missing_page_receipt":"not_page_authority");}
    denied(observed,staged,current,f.render.mesh_revision+1u,f.render.domain_revision,f.request.facet_count,"wrong_mesh_revision");
    denied(observed,staged,current,f.render.mesh_revision,f.render.domain_revision+1u,f.request.facet_count,"wrong_domain_revision");
    denied(observed,staged,current,f.render.mesh_revision,f.render.domain_revision,f.request.facet_count+1u,"wrong_source_roots");
    {GpuPaintPagedStoreResidency empty;
        require(empty.status()==GpuPaintPagedStoreResidencyStatus::Empty,"real unused residency has no staged metadata");
        auto state=observed;state.residency_pending=empty.status()==GpuPaintPagedStoreResidencyStatus::Pending;
        state.residency_matches=empty.matches(staged.revision,staged.semantic_identity);
        deny_state(state,"actual_empty_residency");}
    // A real admission failure is Rejected, not a normal metadata wait. The
    // candidate cannot alter the healthy installed Pending owner or history.
    {auto rejected=std::make_shared<GpuPaintPagedStoreResidency>();rejected->inherit_canonical_store_shadow_owner(owner);
        GpuPaintPagedStoreResidencyRequest request;request.page_baseline=staged;request.revision=staged.revision;
        request.root_count=staged.root_count;request.default_state=staged.default_state;
        request.working_program=f.gpu.work;request.publish_program=f.gpu.publish;request.budget_bytes=1u;
        require(!rejected->stage(request)&&rejected->status()==GpuPaintPagedStoreResidencyStatus::Rejected,
            "actual one-byte GPU budget must refuse a complete Page residency");
        auto state=observed;state.residency_pending=rejected->status()==GpuPaintPagedStoreResidencyStatus::Pending;
        state.residency_matches=rejected->matches(staged.revision,staged.semantic_identity);
        deny_state(state,"actual_budget_rejected_residency");}
    require(owner->current()==value&&owner->history_size()==history&&owner->history_cursor()==cursor&&
        f.volume->mmu_segmentation_facets.get_data()==annotation&&f.volume->mmu_segmentation_facets.timestamp()==epoch&&
        f.render.paged_store_residency->status()==GpuPaintPagedStoreResidencyStatus::Pending&&
        gpu_paint_page_close_publication_current(f.registry,f.request.key,owner,current,token),
        "every rejected wait must preserve the healthy Page, Model, Registry, history and pending derivative");
    std::cout<<"NativeEntryPendingStrictDenials count="<<denials<<" actual_budget_refusal=1 actual_registry_proofs=1"
        <<" output_model_history_registry_unchanged=1 pure_fault_fact_boundaries=1\n";
}

void native_page_entry_producer_stroke(ImportedOriginGlFixture& f,bool height,unsigned ordinal,FillMetrics& metrics)
{
    const uint32_t target=3u+ordinal;const float lower_z=10.f+12.f*float(ordinal);
    std::vector<GpuPaintStrokeBrushSample> samples;
    if(height){auto sample=clipped_fill_source_hit(f.gpu.mesh,Vec3f(15.f,0.f,lower_z),target);
        sample.cursor_type=TriangleSelector::HEIGHT_RANGE;sample.radius=8.f;
        sample.p0=sample.p1=Vec3f(0.f,0.f,lower_z);sample.dir=Vec3f::UnitZ();samples.push_back(sample);
    }else samples=cone_fill_drag_samples(f.gpu.mesh,lower_z,target);
    f.gpu.options=gpu_paint_persistent_hierarchy_working_options_for_source(f.request.facet_count,height,
        kGpuPaintMemoryFallbackBudgetBytes,!height,true);
    GpuPaintQueuedStroke input;input.object_id=f.request.key.object_id;input.volume_id=f.request.key.volume_id;
    input.mesh_idx=0;input.mesh_revision=1u;input.operation=GpuPaintOperationKind::Brush;
    input.cursor=samples.front().cursor_type;input.target=target;input.radius=samples.front().radius;
    input.precision=surface_paint_default_precision_contract();
    require(f.gpu.queue.begin(std::move(input),samples.front()),"real Height/Capsule predecessor queue admission");
    for(size_t index=1u;index<samples.size();++index)require(f.gpu.queue.append(samples[index]),"real Capsule drag sealed samples");
    f.gpu.queue.seal();const auto sealed=f.gpu.queue.pending.front();
    require(sealed->samples.size()==samples.size()&&sealed->precision.max_lod==surface_paint_default_precision_contract().max_lod&&
        sealed->precision.epsilon_abs==surface_paint_default_precision_contract().epsilon_abs,
        "reported Height/drag predecessors retain the genuine default precision, including both Capsule continuations");
    GpuPaintPersistentHierarchyWorkingWire wire;GpuPaintPersistentHierarchyWorkingWireAppendState append;
    GpuPaintPersistentHierarchyWorkingReport wire_report;MeshChunkTree tree;
    if(height)tree.build_from_mesh(f.gpu.mesh,PaintChunkBuildParams{});
    PaintFacetReachabilityScratch reachability;
    for(const auto& sample:sealed->samples){
        GpuPaintPersistentHierarchyWorkingSegment segment;GpuPaintPersistentHierarchySegmentBuildReport build;
        std::vector<GpuPaintPersistentHierarchyWorkingSegment> batches;
        if(height){
            require(gpu_paint_build_height_range_segment(f.gpu.mesh,tree,
                make_surface_paint_transform_metric(Transform3d::Identity()),sample,sealed->precision,segment,build)==
                    GpuPaintPersistentHierarchySegmentBuildStatus::Success,"real default-precision Height source producer");
            GpuPaintHeightRangeBatchReport report;
            require(gpu_paint_partition_height_range_segment(std::move(segment),batches,
                kGpuPaintHeightRangeRootsPerBatch,kGpuPaintHeightRangeWorkPerBatch,&report),"real production Height partition");
        }else{
            require(gpu_paint_build_persistent_hierarchy_working_segment(f.gpu.mesh,f.gpu.topology,f.gpu.geometry,
                sample,sealed->precision,segment,build,&reachability)==GpuPaintPersistentHierarchySegmentBuildStatus::Success,
                "real default-precision Capsule source producer");
            require(gpu_paint_partition_paged_brush_segment(std::move(segment),nullptr,batches),"real production Capsule partition");}
        for(const auto& batch:batches)require(gpu_paint_append_persistent_hierarchy_working_wire(batch,target,f.request.facet_count,
            wire,append,wire_report)==GpuPaintPersistentHierarchyWorkingStatus::Success,"real Height/Capsule typed wire");
    }
    const auto model_before=f.volume->mmu_segmentation_facets.get_data();const auto epoch=f.volume->mmu_segmentation_facets.timestamp();
    const auto cursor=f.gpu.owner->history_cursor();f.gpu.queue.executing=sealed->id;
    f.gpu.commit_wire(wire,height?GpuPaintCanonicalPageAuthorityOperation::HeightRange:GpuPaintCanonicalPageAuthorityOperation::Brush);
    require(f.gpu.queue.mark_authority_committed(sealed->id)&&f.gpu.queue.complete(sealed->id)&&
        f.gpu.owner->history_cursor()==cursor+1u&&f.gpu.owner->history_size()==cursor+1u&&f.gpu.owner->page_authority_active()&&
        f.volume->mmu_segmentation_facets.get_data()==model_before&&f.volume->mmu_segmentation_facets.timestamp()==epoch,
        "native predecessor commits one real Page/history stroke without fabricating a per-stroke legacy Model publication");
    std::cout<<"NativeEntryPredecessor tool="<<(height?"height":"capsule_drag")<<" ordinal="<<ordinal
        <<" source_samples="<<sealed->samples.size()<<" target="<<target<<" default_precision=1 model_publication=deferred_to_close"
        <<" native_history="<<f.gpu.owner->history_size()<<" segments="<<wire.segments.size()<<'\n';
    f.sample(metrics,height?"real_height_predecessor_page_committed":"real_capsule_drag_predecessor_page_committed");
}

void native_page_pending_reentry_case(GLuint work,GLuint publish,bool recolor,FillMetrics& metrics,unsigned predecessor=0u)
{
    const TriangleSelector::TriangleSplittingData empty;
    ImportedOriginGlFixture f(work,publish,metrics,make_cube(35.,35.,35.),&empty,
        clipped_fill_reference_nodes,false,true);
    if(predecessor==0u){f.fill(Vec3f(8.f,0.f,25.f),3u,metrics);f.fill(Vec3f(0.f,8.f,25.f),4u,metrics);}
    else{
        require(!recolor&&predecessor<=2u,"Height/drag matrix changes only predecessor operation, without RGB edits");
        native_page_entry_producer_stroke(f,predecessor==1u,0u,metrics);
        native_page_entry_producer_stroke(f,predecessor==1u,1u,metrics);
        f.gpu.options=gpu_paint_persistent_hierarchy_working_options_for_source(f.request.facet_count,false,
            kGpuPaintMemoryFallbackBudgetBytes,false,true);
        f.render.paged_store_residency=f.gpu.source;const auto token=f.publish_model();f.capture(token);
        f.application_snapshot=f.gpu.owner->history_cursor()+1u;
        std::cout<<"NativeEntryClosePublication predecessor="<<predecessor<<" native_strokes=2 actual_model_publications=1"
            <<" final_published_registry_proof=1\n";
    }
    const size_t closed_index=f.values.size()-1u;
    f.compare_render(closed_index,metrics);const auto before_pixels=f.target.pixels();
    const auto owner=f.gpu.owner;const auto value=owner->current();const auto baseline=owner->current_page_baseline();
    const auto exact=f.snapshot();const auto annotation=f.volume->mmu_segmentation_facets.get_data();
    const auto epoch=f.volume->mmu_segmentation_facets.timestamp();const auto history=owner->history_size(),cursor=owner->history_cursor();
    const auto palette_before=f.palette;
    require(baseline.page_authority&&history==2u&&cursor==2u,"reentry begins at two genuine native accepted Page edits");
    f.release_resources();gpu_paint_persistent_hierarchy_working_release(f.gpu.fixture.runtime);f.gpu.source.reset();
    if(recolor){f.palette[3]=ColorRGBA(.7f,.1f,.85f,1.f);f.palette[4]=ColorRGBA(.1f,.85f,.75f,1.f);}
    require(f.palette.size()==palette_before.size(),"RGB edits retain every material index and physical slot");
    GpuPaintAuthorityRuntimeRestoreCandidate restored;GpuPaintAuthorityRuntimeRestoreReport report;
    require(gpu_paint_prepare_authority_runtime_restore(f.registry,f.volume->mesh(),f.volume->mmu_segmentation_facets,
        f.request,restored,report)==GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable&&restored.ready&&
        restored.page_owner==owner&&restored.page_baseline.receipt==baseline.receipt&&!restored.entry_import&&!report.imported_new_epoch,
        "normal close and optional RGB update must restore the exact durable native Page without a new CPU import");
    f.initialize_resources();
    TriangleSelectorPatch selector(f.gpu.mesh,f.palette);
    require(selector.defer_deserialize(annotation,EnforcerBlockerType(f.palette.size()-1u))&&selector.has_deferred_state(),
        "reentry constructs a genuine deferred selector from retained painted Model payload");
    const auto selector_before=selector.serialize();
    auto seed=std::make_shared<GpuPaintPagedStoreResidency>();seed->inherit_canonical_store_shadow_owner(owner);
    f.render.paged_store_residency=std::move(seed);
    auto status=f.pipeline.stage_or_poll_page_authority_residency(f.render,f.stroke,baseline,baseline.revision,
        f.render.page_authority_residency_pending,false);
    require(status==GpuPaintPageResidencyTransitionStatus::Pending&&f.render.page_authority_residency_pending&&
        f.render.page_authority_residency_pending->status()==GpuPaintPagedStoreResidencyStatus::Pending,
        "first genuine production Page stage returns a private Pending metadata fence without waiting");
    f.render.paged_store_residency=std::move(f.render.page_authority_residency_pending);
    const auto staged=f.render.paged_store_residency->staged_page_baseline();
    GpuPaintIndexedBodyGuides guides;guides.z_range={{-1000.f,1000.f}};f.target.clear();
    auto* shader=wxGetApp().get_shader("gpu_paint_gouraud");require(shader,"pending entry real shader registry");shader->start_using();
    const bool drawn=f.renderer.render_page_recovery(f.render,f.palette,Transform3d::Identity(),f.render_camera,
        Transform3d::Identity(),{{0.f,0.f,0.f,1.f}},false,&guides);
    require(!drawn&&!f.render.last_page_recovery_pending&&
        std::string(f.render.last_page_recovery_status)=="resources_unavailable"&&f.render.last_render_provisional,
        "a genuine Pending derivative exposes no qualified renderer view, matching the original failure logs");
    const auto state=pending_entry_state(f,selector);
    require(gpu_paint_page_entry_pending_wait_valid(state,staged,owner->current_page_baseline(),
        f.render.mesh_revision,f.render.domain_revision,f.request.facet_count),
        "exact Published native entry must remain preparing during its own metadata fence rather than abort or expand a CPU selector");
    require(f.renderer.render_source_body_while_preparing(f.render,f.palette,Transform3d::Identity(),f.render_camera,
        Transform3d::Identity(),{{0.f,0.f,0.f,1.f}},guides)&&f.render.last_render_provisional,
        "the production wait branch still requires a real provisional source-body draw without a complete-frame acknowledgement");
    require(selector.has_deferred_state()&&selector.serialize()==selector_before&&owner->current()==value&&
        owner->history_size()==history&&owner->history_cursor()==cursor&&f.snapshot()==exact&&
        f.volume->mmu_segmentation_facets.get_data()==annotation&&f.volume->mmu_segmentation_facets.timestamp()==epoch,
        "first pending entry frame preserves the exact hierarchy, deferred selector, history and Model");
    std::cout<<"NativePageEntryMetadataWindow rgb_changed="<<recolor<<" actual_pipeline_pending=1 real_recovery_rejected=1"
        <<" old_failure_reason=resources_unavailable shared_production_wait=1 provisional_body_drawn=1 complete_frame_ack=0"
        <<" current_owner_retained=1 cpu_fallback=0 manual_ready=0 polls_before_witness=0\n";
    if(!recolor&&predecessor==0u)pending_entry_strict_denials(f,state,staged,owner->current_page_baseline());
    f.sample(metrics,"actual_native_entry_metadata_pending_window_preserved");
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(30);size_t polls=0u;
    do{require(++polls<=10000u&&std::chrono::steady_clock::now()<deadline,"native entry metadata wait must finish finitely");
        status=f.pipeline.stage_or_poll_page_authority_residency(f.render,f.stroke,baseline,baseline.revision,
            f.render.page_authority_residency_pending,false);
        require(status!=GpuPaintPageResidencyTransitionStatus::Rejected,"healthy entry metadata must not become rejected");
        if(status==GpuPaintPageResidencyTransitionStatus::Pending)std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }while(status==GpuPaintPageResidencyTransitionStatus::Pending);
    require(status==GpuPaintPageResidencyTransitionStatus::Ready&&f.render.paged_store_residency->status()==
        GpuPaintPagedStoreResidencyStatus::Ready&&!f.render.page_authority_residency_pending,
        "normal zero-timeout polling verifies the same candidate's real GPU header and fence");
    f.gpu.source=f.render.paged_store_residency;
    const auto ready_state=pending_entry_state(f,selector);
    require(!gpu_paint_page_entry_pending_wait_valid(ready_state,staged,owner->current_page_baseline(),
        f.render.mesh_revision,f.render.domain_revision,f.request.facet_count),
        "once Ready the temporary entry exception ends and the ordinary exact draw must qualify");
    f.compare_render(closed_index,metrics);const auto after_pixels=f.target.pixels();
    require(recolor?after_pixels!=before_pixels:after_pixels==before_pixels,
        "reentry shades the current RGB palette while preserving unchanged-slot paint and original pixels when RGB is unchanged");
    require(owner->current()==value&&owner->history_size()==history&&owner->history_cursor()==cursor&&f.snapshot()==exact&&
        f.volume->mmu_segmentation_facets.get_data()==annotation&&f.volume->mmu_segmentation_facets.timestamp()==epoch&&
        selector.has_deferred_state()&&selector.serialize()==selector_before,
        "Ready display changes no paint authority, annotation epoch, history or deferred selector");
    if(predecessor==0u){f.navigate(1u,metrics);f.navigate(2u,metrics);f.compare_render(closed_index,metrics);}
    require(f.snapshot()==exact&&f.palette.size()==palette_before.size()&&owner->history_size()==history&&owner->history_cursor()==cursor,
        "reentry retains both accepted paint history units and live palette slots, including any exercised Undo/Redo");
    f.fill(Vec3f(8.f,0.f,25.f),2u,metrics);f.compare_render(f.values.size()-1u,metrics);
    require(owner->history_size()==3u&&owner->history_cursor()==3u&&f.gpu.queue.pending.empty()&&!f.gpu.queue.failed&&
        gpu_paint_page_close_publication_current(f.registry,f.request.key,owner,owner->current_page_baseline(),f.tokens.back()),
        "native painting remains usable after pending reentry, RGB redraw and Undo/Redo");
    std::cout<<"NativePageEntryPendingResult rgb_changed="<<recolor<<" predecessor="<<predecessor
        <<" real_close_publication=1 actual_runtime_restore=ready_durable"
        <<" pipeline_pending_then_ready=1 first_frame_shared_wait=1 no_wait_before_witness=1"
        <<" independent_current_fbo=1 annotation_epoch_retained=1 undo_redo="<<(predecessor==0u)<<" subsequent_native_fill=1"
        <<" physical_slot_count_unchanged=1 forced_resource_rebuild_without_handoff=1 cpu_fallback=0 manual_ready=0"
        <<" actual_plater_wx=0 polls="<<polls<<'\n';
    f.sample(metrics,"native_pending_reentry_render_history_and_next_paint_complete");
}

// ClearAll publishes an empty annotation, so the small-cube selector is eager
// even while its exact restored Page has no CPU upload mirror. Exercise the
// actual Pending metadata window; waiting for Ready before resource init misses it.
void clear_reentry_circle_application_history(ImportedOriginGlFixture&,uint64_t,FillMetrics&);
void clear_all_eager_selector_pending_reentry_case(GLuint work,GLuint publish,FillMetrics& metrics,bool application_history=false)
{
    const TriangleSelector::TriangleSplittingData empty;
    ImportedOriginGlFixture f(work,publish,metrics,make_cube(35.,35.,35.),&empty,
        clipped_fill_reference_nodes,false,true);
    f.fill(Vec3f(8.f,0.f,25.f),3u,metrics);
    require(!f.values.back().nodes.empty(),"ClearAll predecessor is a real GPU fill with an independent CPU bucket oracle");
    // Warm the predecessor through the same production read-only projection used
    // by ordinary native editing. This API deliberately installs a CPU hierarchy
    // and Store in the retained replacement; ClearAll itself must stay Page-only.
    const auto painted_receipt=f.gpu.owner->current_page_baseline().receipt;
    require(!f.gpu.owner->current()->cpu_backed(),"real GPU fill begins without a CPU projection before explicit warming");
    require(!f.current_selector_data().bitstream.empty()&&f.gpu.owner->current()->cpu_backed()&&
        f.gpu.owner->current()->cpu_hierarchy_owner()&&f.gpu.owner->current_page_baseline().receipt==painted_receipt&&
        f.snapshot()==f.values.at(1u),"explicit predecessor warming installs only its exact derived CPU projection and retains the painted Page");
    f.compare_render(1u,metrics);const auto painted_pixels=f.target.pixels();
    const auto owner=f.gpu.owner;const auto painted=owner->current();
    auto revision=owner->current_page_baseline().revision;++revision.commit_revision;++revision.stroke_id;
    auto clear=std::make_shared<GpuPaintCanonicalPageReceipt>();
    require(GpuPaintCanonicalPageReceipt::prepare_clear_all(revision,owner->current_page_baseline().semantic_identity,*clear)==
        GpuPaintTerminalPageCandidateStatus::Prepared,"ClearAll uses the real typed terminal reset receipt");
    const auto retention=owner->preflight_page_publication(clear,revision,clear->page_semantic_identity());
    GpuPaintCanonicalStorePublicationToken transaction;GpuPaintCanonicalStoreShadowReport shadow;
    require(retention.valid&&retention.predecessor_available&&retention.predecessor_fits_budget&&
        owner->publish_terminal_page_transaction(clear,revision,clear->page_semantic_identity(),8u,retention,transaction,shadow)==
            GpuPaintCanonicalStoreShadowStatus::Published&&owner->commit_page_publication(transaction),
        "ClearAll atomically preserves its exact native Undo predecessor");
    f.gpu.source=stage_current_page(owner,work,publish,f.gpu.options);f.render.paged_store_residency=f.gpu.source;
    const auto clear_before_close=f.snapshot();
    require(clear_before_close.nodes.empty()&&clear_before_close.default_state==SurfacePaintState::Unpainted,
        "ClearAll current Page is already empty before compatibility close publication");
    f.compare_render(2u,metrics,&clear_before_close);
    require(f.target.pixels()!=painted_pixels&&f.render.last_render_used_gpu&&!f.render.last_render_provisional,
        "ClearAll must immediately draw the strict empty-cube oracle before close, rather than stale paint or a provisional preview");
    const auto token=f.publish_model();f.capture(token);f.application_snapshot=3u;
    const auto baseline=owner->current_page_baseline();const auto cleared=owner->current();
    const auto annotation=f.volume->mmu_segmentation_facets.get_data();const auto epoch=f.volume->mmu_segmentation_facets.timestamp();
    const auto history=owner->history_size(),cursor=owner->history_cursor();const auto exact=f.snapshot();
    std::cout<<"ClearAllGlClosePreconditions page_authority="<<baseline.page_authority<<" clear_receipt="<<(baseline.receipt==clear)
        <<" history="<<history<<" cursor="<<cursor<<" canonical_nodes="<<exact.nodes.size()<<" canonical_default="<<unsigned(exact.default_state)
        <<" annotation_roots="<<annotation.triangles_to_split.size()<<" annotation_bits="<<annotation.bitstream.size()
        <<" used_state_count="<<std::count(annotation.used_states.begin(),annotation.used_states.end(),true)
        <<" cleared_cpu_backed="<<cleared->cpu_backed()<<" painted_cpu_backed="<<painted->cpu_backed()<<" painted_projection_requested=1"
        <<" publication_current="<<gpu_paint_page_close_publication_current(f.registry,f.request.key,owner,baseline,token)<<std::endl;
    require(baseline.page_authority&&baseline.receipt==clear&&history==2u&&cursor==2u&&
        exact.nodes.empty()&&exact.default_state==SurfacePaintState::Unpainted&&
        annotation.triangles_to_split.empty()&&annotation.bitstream.empty()&&
        std::none_of(annotation.used_states.begin(),annotation.used_states.end(),[](bool used){return used;})&&
        !cleared->cpu_backed()&&painted->cpu_backed()&&
        gpu_paint_page_close_publication_current(f.registry,f.request.key,owner,baseline,token),
        "ClearAll closes as an exactly Published empty Page while retaining its explicitly warmed predecessor and creating no clear-value CPU projection");
    f.compare_render(2u,metrics);const auto before_pixels=f.target.pixels();
    f.release_resources();gpu_paint_persistent_hierarchy_working_release(f.gpu.fixture.runtime);f.gpu.source.reset();
    GpuPaintAuthorityRuntimeRestoreCandidate restored;GpuPaintAuthorityRuntimeRestoreReport report;
    require(gpu_paint_prepare_authority_runtime_restore(f.registry,f.volume->mesh(),f.volume->mmu_segmentation_facets,
        f.request,restored,report)==GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable&&restored.ready&&
        restored.page_owner==owner&&restored.page_baseline.receipt==clear&&!restored.entry_import&&
        !restored.store.initialized&&!report.imported_new_epoch&&!restored.page_history_preflight.armed()&&
        owner->current()==cleared&&!owner->current()->cpu_backed(),
        "empty ClearAll annotation must restore its retained Page and complete history without an empty reimport or new clear-value CPU projection");
    if(application_history){
        f.compatibility=std::move(restored.compatibility);
        require(!f.compatibility.has_published_compatibility()&&!f.compatibility.requires_compatibility_publication(),
            "application Undo regression installs the real ReadyDurable cache-only empty local compatibility owner");
    }
    f.initialize_resources();
    TriangleSelectorPatch selector(f.gpu.mesh,f.palette);selector.deserialize(annotation,false);
    require(!selector.has_deferred_state()&&!selector.source_geometry_deferred()&&selector.serialize()==annotation,
        "small ClearAll cube genuinely has an eager empty selector with no deferred paint or source geometry");
    CpuFacetStateMirror mirrors;mirrors.resize(1u);auto* mirror=mirrors.mesh(0);
    require(mirror,"restored Page has a real CPU mirror slot");
    // This is the real runtime_page restore contract: no source/domain upload
    // projection is installed merely because the legacy empty selector is eager.
    mirror->commit_revision=baseline.revision.commit_revision;mirror->selector_state_deferred=true;mirror->has_mixed_state=true;
    require(mirror->source_facet_states.empty()&&mirror->domain_cell_states.empty(),
        "restored Page CPU mirror contains no fabricated categorical projection");
    auto seed=std::make_shared<GpuPaintPagedStoreResidency>();seed->inherit_canonical_store_shadow_owner(owner);
    f.render.paged_store_residency=std::move(seed);
    auto status=f.pipeline.stage_or_poll_page_authority_residency(f.render,f.stroke,baseline,baseline.revision,
        f.render.page_authority_residency_pending,false);
    require(status==GpuPaintPageResidencyTransitionStatus::Pending&&f.render.page_authority_residency_pending,
        "first ClearAll reentry stage must expose a genuine private metadata Pending derivative before any wait");
    f.render.paged_store_residency=std::move(f.render.page_authority_residency_pending);
    const auto staged=f.render.paged_store_residency->staged_page_baseline();
    GpuPaintIndexedBodyGuides guides;guides.z_range={{-1000.f,1000.f}};f.target.clear();
    auto* shader=wxGetApp().get_shader("gpu_paint_gouraud");require(shader,"ClearAll pending entry real shader");shader->start_using();
    require(!f.renderer.render_page_recovery(f.render,f.palette,Transform3d::Identity(),f.render_camera,
        Transform3d::Identity(),{{0.f,0.f,0.f,1.f}},false,&guides)&&
        std::string(f.render.last_page_recovery_status)=="resources_unavailable"&&f.render.last_render_provisional,
        "real ClearAll Pending metadata cannot yet render a qualified exact Page");
    const auto state=pending_entry_state(f,selector,mirror);
    require(!state.selector_deferred&&state.cpu_mirror_deferred,
        "regression must witness eager selector plus deferred Page mirror, rather than the already covered lazy-selector route");
    require(gpu_paint_page_entry_pending_wait_valid(state,staged,owner->current_page_baseline(),
        f.render.mesh_revision,f.render.domain_revision,f.request.facet_count),
        "CLEAR_ALL_EAGER_SELECTOR_REENTRY_RED: exact Published empty Page mirror must permit its genuine metadata wait");
    require(f.renderer.render_source_body_while_preparing(f.render,f.palette,Transform3d::Identity(),f.render_camera,
        Transform3d::Identity(),{{0.f,0.f,0.f,1.f}},guides)&&f.render.last_render_provisional,
        "ClearAll wait must draw a real provisional source body without qualifying a complete frame");
    GpuPaintInputActivity activity;activity.conversion_pending=state.conversion_active;
    GpuPaintSingleStrokeInputGate input_gate;
    require(activity.busy()&&!activity.can_begin()&&input_gate.consume(activity,GpuPaintInputEvent::LeftDown,GpuPaintSingleStrokeInputGate::left)&&
        input_gate.consume(activity,GpuPaintInputEvent::LeftUp)&&f.gpu.queue.pending.empty(),
        "provisional ClearAll entry keeps the production conversion input barrier closed and allocates no new stroke");
    pending_entry_strict_denials(f,state,staged,owner->current_page_baseline());
    require(owner->current()==cleared&&owner->history_size()==history&&owner->history_cursor()==cursor&&
        selector.serialize()==annotation&&!selector.has_deferred_state()&&!selector.source_geometry_deferred()&&
        f.volume->mmu_segmentation_facets.timestamp()==epoch&&f.snapshot()==exact,
        "the first eager-selector waiting frame preserves the exact empty Page, Model epoch and both history units");
    f.sample(metrics,"clear_all_eager_selector_real_pending_frame_input_blocked");
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(30);size_t polls=0u;
    do{require(++polls<=10000u&&std::chrono::steady_clock::now()<deadline,"ClearAll metadata wait finishes finitely");
        status=f.pipeline.stage_or_poll_page_authority_residency(f.render,f.stroke,baseline,baseline.revision,
            f.render.page_authority_residency_pending,false);
        require(status!=GpuPaintPageResidencyTransitionStatus::Rejected,"healthy ClearAll Pending derivative cannot be rejected");
        if(status==GpuPaintPageResidencyTransitionStatus::Pending)std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }while(status==GpuPaintPageResidencyTransitionStatus::Pending);
    f.gpu.source=f.render.paged_store_residency;
    const auto ready_state=pending_entry_state(f,selector,mirror);
    require(status==GpuPaintPageResidencyTransitionStatus::Ready&&f.gpu.source->status()==GpuPaintPagedStoreResidencyStatus::Ready&&
        !f.render.page_authority_residency_pending&&!gpu_paint_page_entry_pending_wait_valid(ready_state,staged,
            owner->current_page_baseline(),f.render.mesh_revision,f.render.domain_revision,f.request.facet_count)&&
        activity.conversion_pending&&activity.busy(),
        "verified GPU Ready ends the wait exemption while conversion still awaits a strict complete draw");
    f.compare_render(2u,metrics);
    require(f.render.last_render_used_gpu&&!f.render.last_render_provisional&&f.target.pixels()==before_pixels&&
        owner->current()==cleared&&!cleared->cpu_backed()&&owner->history_size()==history&&owner->history_cursor()==cursor&&
        f.volume->mmu_segmentation_facets.get_data()==annotation&&f.volume->mmu_segmentation_facets.timestamp()==epoch,
        "Ready ClearAll draws a strict nonprovisional independent-oracle frame with identical empty-cube pixels, no new CPU projection and retained history");
    if(application_history){clear_reentry_circle_application_history(f,token,metrics);return;}
    // Exercise the next real edit directly from the restored ClearAll value.
    // This case checks retained native history without recreating the separate
    // application annotation/checkpoint navigation contract covered above.
    f.fill(Vec3f(0.f,8.f,25.f),4u,metrics);f.compare_render(3u,metrics);
    require(f.snapshot()!=exact&&owner->history_size()==3u&&owner->history_cursor()==3u,
        "painting after eager-empty reentry commits one real GPU edit with the independent CPU bucket oracle");
    GpuPaintCanonicalPageHistorySnapshot retained;
    require(owner->capture_page_history_snapshot(owner->current(),retained)==GpuPaintCanonicalStoreShadowStatus::HistoryPrepared&&
        retained.cursor()==3u&&retained.values().size()==4u&&retained.values().at(1u)==painted&&
        retained.values().at(2u)->page_baseline().receipt==clear&&
        retained.values().back()->page_baseline().receipt==f.baselines.back().receipt,
        "repainting after ClearAll entry retains the exact painted predecessor, clear receipt and new current Page in native history");
    require(f.gpu.owner==owner&&owner->history_size()==3u&&owner->history_cursor()==3u&&
        f.snapshot()==f.values.back()&&f.gpu.queue.pending.empty()&&!f.gpu.queue.failed&&
        gpu_paint_page_close_publication_current(f.registry,f.request.key,owner,owner->current_page_baseline(),f.tokens.back()),
        "ClearAll reentry and repaint retain one owner, all three native history units, exact current publication and usable input");
    std::cout<<"ClearAllEagerEntryResult fresh_empty_origin=1 real_gpu_fill_clear_fill=1 actual_clear_all_receipt=1"
        <<" empty_model_registry_publication=1 actual_resource_release_reinit=1 ready_durable=1 eager_selector=1 cpu_mirror_deferred=1"
        <<" real_pending_then_ready=1 provisional_not_complete=1 production_input_gate_blocks=1 strict_nonprovisional_frame=1"
        <<" independent_cpu_and_fbo_oracles=1 owner_history_undo_redo=0 application_undo_redo=0 native_history=3 same_owner=1 cpu_fallback=0 manual_ready=0 actual_plater_wx=0 polls="<<polls<<'\n';
    f.sample(metrics,"clear_all_eager_reentry_repaint_and_retained_history_complete");
}

// Toolbar/menu Undo reaches the same application target/admission policies.
// Model snapshots remain the Published ClearAll value while native Circle Pages
// advance. The production annotation helper, not a copied branch or historical
// publish_model(), prepares the true Model predecessor before the owner switch.
void clear_reentry_circle_application_history(ImportedOriginGlFixture& f,uint64_t model_token,FillMetrics& metrics)
{
    const auto owner=f.gpu.owner;const auto clear=f.baselines.at(2u);
    const auto annotation=f.volume->mmu_segmentation_facets.get_data();const auto epoch=f.volume->mmu_segmentation_facets.timestamp();
    f.gpu.next_stroke=std::max(f.gpu.next_stroke,clear.revision.stroke_id+1u);
    require(!f.compatibility.has_published_compatibility()&&f.tokens.front()==model_token&&f.tokens.at(2u)==model_token&&
        f.baselines.front().revision!=clear.revision&&owner->history_size()==2u&&owner->history_cursor()==2u,
        "reopened Circle session retains two legitimate empty-token checkpoints and a genuinely empty local compatibility owner");
    const auto circle=[&](unsigned ordinal){
        const uint32_t material=2u+ordinal;const auto previous=f.snapshot();
        auto sample=clipped_fill_source_hit(f.gpu.mesh,Vec3f(6.f+10.f*float(ordinal),0.f,12.f+5.f*float(ordinal)),material);
        sample.cursor_type=TriangleSelector::CIRCLE;sample.radius=3.f;sample.mode=GpuPaintStrokeBrushMode::Sphere;
        GpuPaintQueuedStroke input;input.object_id=f.request.key.object_id;input.volume_id=f.request.key.volume_id;
        input.mesh_idx=0;input.mesh_revision=1u;input.operation=GpuPaintOperationKind::Brush;input.cursor=TriangleSelector::CIRCLE;
        input.target=material;input.radius=sample.radius;input.camera=sample.p0-100.f*sample.dir;
        input.precision=surface_paint_default_precision_contract();
        require(f.gpu.queue.begin(std::move(input),sample),"reopened session accepts a real Circle queue input");
        f.gpu.queue.seal();const auto sealed=f.gpu.queue.pending.front();
        GpuPaintPersistentHierarchyWorkingSegment segment;GpuPaintPersistentHierarchySegmentBuildReport build;
        PaintFacetReachabilityScratch reachability;
        require(gpu_paint_build_persistent_hierarchy_working_segment(f.gpu.mesh,f.gpu.topology,f.gpu.geometry,
            sealed->samples.front(),sealed->precision,segment,build,&reachability)==GpuPaintPersistentHierarchySegmentBuildStatus::Success&&
            segment.fixed_point.relation_dimensions==2u,"reopened Circle runs the production two-dimensional source producer");
        std::vector<GpuPaintPersistentHierarchyWorkingSegment> batches;
        require(gpu_paint_partition_paged_brush_segment(std::move(segment),nullptr,batches),"reopened Circle uses the real Brush partition");
        GpuPaintPersistentHierarchyWorkingWire wire;GpuPaintPersistentHierarchyWorkingWireAppendState append;
        GpuPaintPersistentHierarchyWorkingReport report;
        for(const auto& batch:batches)require(gpu_paint_append_persistent_hierarchy_working_wire(batch,material,f.request.facet_count,
            wire,append,report)==GpuPaintPersistentHierarchyWorkingStatus::Success,"reopened Circle uses the typed production wire");
        require(!wire.segments.empty()&&!wire.roots.empty(),"reopened Circle footprint intersects the actual source mesh");
        f.gpu.options=gpu_paint_persistent_hierarchy_working_options_for_source(f.request.facet_count,false,
            kGpuPaintMemoryFallbackBudgetBytes,true,true);f.gpu.queue.executing=sealed->id;
        f.gpu.commit_wire(wire,GpuPaintCanonicalPageAuthorityOperation::Brush);
        require(f.gpu.queue.mark_authority_committed(sealed->id)&&f.gpu.queue.complete(sealed->id)&&f.snapshot()!=previous&&
            f.volume->mmu_segmentation_facets.get_data()==annotation&&f.volume->mmu_segmentation_facets.timestamp()==epoch&&
            !f.compatibility.has_published_compatibility(),
            "each reopened Circle changes native paint while leaving the actual empty Model and local compatibility unmaterialized");
        f.render.paged_store_residency=f.gpu.source;f.capture(model_token);f.compare_render(f.values.size()-1u,metrics);
        f.sample(metrics,"reopened_circle_native_page_without_model_publication");
    };
    for(unsigned ordinal=0u;ordinal<3u;++ordinal)circle(ordinal);
    require(owner->history_size()==5u&&owner->history_cursor()==5u&&f.values.size()==6u&&
        !gpu_paint_page_close_publication_current(f.registry,f.request.key,owner,owner->current_page_baseline(),model_token),
        "three reopened Circle strokes preserve native history while their current value still owes Model publication");
    // The general token-only history selector deliberately stays ambiguous.
    std::shared_ptr<GpuPaintCanonicalStoreOwner> ambiguous_owner;std::shared_ptr<const GpuPaintCanonicalStoreValue> ambiguous_target;
    GpuPaintAuthorityCompatibilityReceipt ambiguous_receipt;GpuPaintAuthorityProjectReport ambiguous_report;
    require(f.registry.lease_published_page_checkpoint_for_painter(f.request.key,f.request.facet_count,1u,1u,model_token,
        ambiguous_owner,ambiguous_target,ambiguous_receipt,ambiguous_report)!=GpuPaintAuthorityProjectStatus::Ready&&
        ambiguous_report.core_status==SurfacePaintAuthorityObligationStatus::InvalidInput&&!ambiguous_owner&&!ambiguous_target,
        "same empty token must not turn the generic historical selector into a guessed application target");
    std::vector<UndoRedo::Snapshot> application;
    for(size_t time=99u;time<=103u;++time){UndoRedo::SnapshotData data;
        data.snapshot_type=time==99u?UndoRedo::SnapshotType::EnteringGizmo:UndoRedo::SnapshotType::GizmoAction;
        application.emplace_back("Reopened Circle snapshot",time,time==103u?0u:f.model.id().id,data);}
    const std::map<size_t,uint64_t> transitions{{101u,f.request.key.volume_id},{102u,f.request.key.volume_id},{103u,f.request.key.volume_id}};
    GpuPaintApplicationHistoryProofs proofs;size_t active=103u;bool first=true;
    const auto navigate=[&](size_t index){
        const bool undo=index<owner->history_cursor();const auto selected=undo?
            UndoRedo::previous_undo_snapshot(application,active):UndoRedo::next_redo_snapshot(application,active);
        const size_t destination=100u+index-2u;
        require(selected!=application.end()&&selected->timestamp==destination,
            "toolbar-shared application snapshot selection chooses the actual adjacent reopened Circle target");
        const std::vector<GpuPaintApplicationHistoryPosition> positions{{f.request.key.volume_id,owner->history_cursor(),owner->history_size(),owner->history_horizon()}};
        auto plan=gpu_paint_plan_application_history_retention(application,active,active,true,transitions,positions,proofs);
        require(plan.aligned&&gpu_paint_history_target_available(application,active,destination)&&
            gpu_paint_history_target_is_exact(plan.proofs,transitions,positions,active,destination)&&
            !gpu_paint_history_crosses_application_boundary(application,active,destination),
            "reopened Circle application transition is proved by the production retention and direction policies");
        proofs=std::move(plan.proofs);
        GpuPaintPageHistoryNavigationAdmission admission;admission.painter_on=true;admission.same_project=true;
        admission.local_unpublished_page=!gpu_paint_page_close_publication_current(f.registry,f.request.key,owner,owner->current_page_baseline(),model_token);
        admission.coordinator_not_required=true;admission.accepted_input_idle=f.gpu.queue.pending.empty()&&!f.gpu.queue.failed;
        admission.finalization_idle=true;admission.history_idle=true;admission.no_close_request=true;
        admission.no_conversion=f.render.last_render_used_gpu&&!f.render.last_render_provisional;admission.no_scene_handoff=true;
        admission.exact_page_context=owner->current_page_baseline().valid()&&!owner->page_authority_circuit_broken();
        admission.exact_page_transition=gpu_paint_history_target_is_exact(proofs,transitions,positions,active,destination);
        admission.within_application_boundary=!gpu_paint_history_crosses_application_boundary(application,active,destination);
        if(admission.local_unpublished_page)require(gpu_paint_unpublished_page_history_navigation_allowed(admission),
            "idle exact application Undo/Redo may cross only its local unpublished-Page barrier");
        if(first){auto blocked=admission;blocked.no_conversion=false;
            require(!gpu_paint_unpublished_page_history_navigation_allowed(blocked)&&
                gpu_paint_history_crosses_application_boundary(application,active,99u),
                "busy entry conversion and the reopened Entering boundary cannot be reinterpreted as local native navigation");}
        // Stack::undo captures its synthetic source before restoring the Model.
        if(undo&&application.back().model_id==0u)application.back().model_id=f.model.id().id;
        f.volume->mmu_segmentation_facets.assign(f.snapshots.at(index)->objects.front()->volumes.front()->mmu_segmentation_facets);
        require(f.volume->mmu_segmentation_facets.get_data()==annotation&&f.volume->mmu_segmentation_facets.timestamp()==epoch,
            "real Model snapshot assignment restores the actual empty predecessor rather than fabricating a Page serialization");
        const auto previous=owner->current();const auto previous_cursor=owner->history_cursor();const auto installed=f.render.paged_store_residency;
        GpuPaintCanonicalStoreHistoryPreflight preflight;GpuPaintCanonicalPageBaseline target;GpuPaintCanonicalStoreShadowReport history;
        require(owner->prepare_page_history_transition(undo?GpuPaintCanonicalStoreHistoryDirection::Undo:GpuPaintCanonicalStoreHistoryDirection::Redo,
            preflight,target,history)==GpuPaintCanonicalStoreShadowStatus::HistoryPrepared&&target.receipt==f.baselines.at(index).receipt,
            "application Circle navigation prepares the exact frozen Page target");
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(30);size_t polls=0u;
        GpuPaintPageResidencyTransitionStatus status;
        do{require(++polls<=10000u&&std::chrono::steady_clock::now()<deadline,"application Circle residency preparation finishes finitely");
            status=f.pipeline.stage_or_poll_page_authority_residency(f.render,f.stroke,target,target.revision,
                f.render.page_authority_residency_pending,true);
            require(status!=GpuPaintPageResidencyTransitionStatus::Rejected,"application Circle GPU target remains admissible");
            if(status==GpuPaintPageResidencyTransitionStatus::Pending)std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }while(status==GpuPaintPageResidencyTransitionStatus::Pending);
        require(status==GpuPaintPageResidencyTransitionStatus::Prepared&&owner->current()==previous&&owner->history_cursor()==previous_cursor&&
            f.render.paged_store_residency==installed,"real Prepared target leaves old authority and renderer visible until annotation proof exists");
        GpuPaintHierarchyCompatibilityOwner prepared;std::unique_ptr<GpuPaintAuthorityProjectRegistry> private_registry;
        GpuPaintPageHistoryAnnotationPreparationReport annotation_report;GpuPaintAuthorityProjectReport project;
        GpuPaintHierarchyCompatibilityReport compatibility;
        const auto prepared_status=gpu_paint_prepare_page_history_annotation_baseline(f.registry,f.request.key,owner,target,*f.volume,
            f.volume->mesh_ptr(),epoch,f.compatibility,prepared,private_registry,annotation_report,project,compatibility);
        std::cout<<"ClearReentryCircleAnnotation direction="<<(undo?"undo":"redo")<<" source="<<active<<" target="<<destination
            <<" admission="<<unsigned(prepared_status)<<" reason="<<annotation_report.reason
            <<" source_revision="<<annotation_report.source_revision.commit_revision<<" target_revision="<<target.revision.commit_revision
            <<" current_published_predecessor="<<annotation_report.current_published_predecessor
            <<" baseline_rebound="<<annotation_report.baseline_rebound<<" registry_rebound="<<annotation_report.registry_rebound<<std::endl;
        require(prepared_status==GpuPaintHierarchyCompatibilityAdmission::Ready&&owner->current()==previous&&
            owner->history_cursor()==previous_cursor&&f.render.paged_store_residency==installed&&
            f.volume->mmu_segmentation_facets.get_data()==annotation&&f.volume->mmu_segmentation_facets.timestamp()==epoch,
            "CLEAR_REENTRY_CIRCLE_APPLICATION_UNDO_RED: production shared annotation baseline must admit the real Published empty predecessor before owner commit");
        if(first)require(annotation_report.current_published_predecessor&&annotation_report.baseline_rebound&&
            !annotation_report.registry_rebound&&!private_registry&&annotation_report.source_revision==clear.revision&&
            annotation_report.target_revision==target.revision&&target.receipt!=clear.receipt,
            "first Undo prepares Published ClearAll only, without publishing its never-Published Circle target");
        require(owner->commit_history_transition(preflight,history)==GpuPaintCanonicalStoreShadowStatus::HistorySwitched,
            "application Circle history commits only its still-current epoch guard after annotation proof is Ready");
        require(f.pipeline.stage_or_poll_page_authority_residency(f.render,f.stroke,target,target.revision,
            f.render.page_authority_residency_pending,false)==GpuPaintPageResidencyTransitionStatus::Ready&&!f.render.page_authority_residency_pending,
            "application Circle history installs its real verified residency after the exact owner commit");
        if(annotation_report.baseline_rebound){f.compatibility=std::move(prepared);if(private_registry)f.registry.swap(*private_registry);}
        f.gpu.source=f.render.paged_store_residency;active=destination;first=false;
        require(owner->history_size()==5u&&owner->history_cursor()==index&&f.snapshot()==f.values.at(index)&&f.gpu.owner==owner&&
            f.volume->mmu_segmentation_facets.get_data()==annotation&&f.volume->mmu_segmentation_facets.timestamp()==epoch&&
            gpu_paint_page_close_publication_current(f.registry,f.request.key,owner,target,model_token)==(index==2u),
            "completed application Undo/Redo matches the frozen canonical oracle and retains the separate publication obligation of each Circle Page");
        f.compare_render(index,metrics);
        require(f.render.last_render_used_gpu&&!f.render.last_render_provisional,
            "each completed application Circle target has a real strict nonprovisional frame matching its independent canonical FBO");
        f.sample(metrics,undo?"clear_reentry_circle_application_undo_complete":"clear_reentry_circle_application_redo_complete");
    };
    for(size_t index:{4u,3u,2u,3u,4u,5u})navigate(index);
    require(owner->history_size()==5u&&owner->history_cursor()==5u&&f.snapshot()==f.values.back()&&f.gpu.queue.pending.empty()&&!f.gpu.queue.failed,
        "Undo3/Redo3 after reentry retains all native history and exactly restores the last Circle stroke");
    // A single actual final close publication is monotonic; no navigation above
    // creates a synthetic historical claim or rewrites Model per stroke.
    const auto final_token=f.publish_model();
    require(gpu_paint_page_close_publication_current(f.registry,f.request.key,owner,owner->current_page_baseline(),final_token),
        "the restored Circle result can still complete its real final Model/Registry close publication");
    std::cout<<"ClearReentryCircleApplicationHistoryResult real_circle_strokes=3 per_stroke_model_publications=0"
        <<" real_ready_durable_empty_compatibility_installed=1 duplicated_empty_token_checkpoints=1 generic_ambiguity_rejected=1"
        <<" shared_application_admission=1 real_model_assignment=1 shared_annotation_helper=1 real_prepared_commit_install=1"
        <<" component_application_undo3_redo3=1 canonical_and_strict_fbo_each_target=1 native_history=5 final_close_publication=1 actual_plater_wx_event=0\n";
}

// Source-vector capacity is the invariant under test. The ordinary six cases
// above retain their original constructors and assertions unchanged.
struct LazyEntrySelectorProbe : ClippedFillProbe {
    using ClippedFillProbe::ClippedFillProbe;
    bool no_mutable_source_storage() const {
        return m_triangles.empty() && m_vertices.empty() &&
            m_triangles.capacity()==0u && m_vertices.capacity()==0u;
    }
    uint64_t mutable_source_storage_bytes() const {
        return uint64_t(m_triangles.capacity())*sizeof(Triangle)+
            uint64_t(m_vertices.capacity())*sizeof(Vertex);
    }
    size_t source_triangle_count() const { return m_triangles.size(); }
    size_t source_vertex_count() const { return m_vertices.size(); }
    static uint64_t source_geometry_bytes(uint64_t triangles,uint64_t vertices) {
        return triangles*sizeof(Triangle)+vertices*sizeof(Vertex);
    }
};

GpuPaintFillStepStatus lazy_entry_poll_real_exact_prepare(LazyEntrySelectorProbe& selector,
    const TriangleSelector::TriangleSplittingData& data,
    std::unique_ptr<TriangleSelector>& prepared,TriangleSelector::StateOnlySyncPlan& plan,
    uint32_t& polls)
{
    require(selector.source_geometry_deferred()&&
        selector.has_deferred_state()==!data.triangles_to_split.empty()&&selector.no_mutable_source_storage(),
        "exact prepare starts from genuine zero-storage lazy paint or a cleared lazy source without a payload pointer");
    const auto revision=selector.fill_region_revision(),topology=selector.fill_region_topology_revision();
    auto status=selector.prepare_gpu_fill_exact_snapshot(data,prepared,plan);
    require(status==GpuPaintFillStepStatus::Pending&&!prepared&&!plan.ready()&&
        selector.gpu_fill_exact_snapshot_pending(),
        "public exact prepare must launch its actual detached producer and expose Pending before consuming a result");
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(60);polls=0u;
    while(status==GpuPaintFillStepStatus::Pending){
        require(++polls<=60000u&&std::chrono::steady_clock::now()<deadline,
            "admitted detached lazy preparation must retire within its finite test deadline");
        require(selector.source_geometry_deferred()&&selector.no_mutable_source_storage()&&
            selector.fill_region_revision()==revision&&selector.fill_region_topology_revision()==topology,
            "pending detached preparation must never modify live source storage or generations");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        status=selector.prepare_gpu_fill_exact_snapshot(data,prepared,plan);
    }
    require(!selector.gpu_fill_exact_snapshot_pending()&&selector.source_geometry_deferred()&&
        selector.no_mutable_source_storage()&&selector.serialize()==data&&
        selector.fill_region_revision()==revision&&selector.fill_region_topology_revision()==topology,
        "terminal detached preparation must retain the original lazy owner until explicit no-throw adoption");
    return status;
}

void lazy_entry_budgeted_tool_handoff(ImportedOriginGlFixture& f,LazyEntrySelectorProbe& selector,
    const TriangleSelector::TriangleSplittingData& annotation,FillMetrics& metrics)
{
    selector.set_gpu_fill_mesh_owner(f.volume->mesh_ptr());selector.set_gpu_fill_enabled(true);
    const auto value=f.gpu.owner->current();const auto baseline=f.gpu.owner->current_page_baseline();
    const auto history=f.gpu.owner->history_size(),cursor=f.gpu.owner->history_cursor();
    const auto epoch=f.volume->mmu_segmentation_facets.timestamp();
    // add_volume() centers the owned mesh and records the inverse placement
    // in ModelVolume. Native fixture source samples use gpu.mesh coordinates;
    // this selector owns volume->mesh(), so map the same genuine surface hit.
    const Vec3f source_hit(8.f,0.f,25.f);
    const Vec3f selector_hit=(f.volume->get_matrix().inverse()*source_hit.cast<double>()).cast<float>();
    const auto source_seed=clipped_fill_source_hit(f.gpu.mesh,source_hit,2u);
    auto seed=clipped_fill_source_hit(f.volume->mesh(),selector_hit,2u);
    require((f.volume->get_matrix()*selector_hit.cast<double>()-source_hit.cast<double>()).norm()<1.e-8&&
        seed.facet_hint==source_seed.facet_hint&&(seed.hit_barycentric-source_seed.hit_barycentric).norm()<1.e-6f,
        "the budgeted selector and native GPU source must use the same genuine facet/barycentric surface hit");
    std::cout<<"LazyEntrySelectorSeed source_facet="<<seed.facet_hint<<" world_hit="<<source_hit.x()<<','<<source_hit.y()<<','<<source_hit.z()
        <<" selector_hit="<<selector_hit.x()<<','<<selector_hit.y()<<','<<selector_hit.z()
        <<" point_roundtrip_equal=1 same_source_facet=1 barycentric_equal=1\n";
    GpuPaintRegionEdit unavailable;unavailable.cells.push_back({surface_paint_root_cell_key(7u),1u});
    require(!selector.build_gpu_region_edit(GpuPaintOperationKind::Triangle,seed.p0,seed.facet_hint,
        2u,-1.f,0.f,unavailable)&&unavailable.cells.size()==1u&&
        unavailable.cells.front().key==surface_paint_root_cell_key(7u)&&selector.no_mutable_source_storage(),
        "native Triangle must preserve previous output and reject an unadmitted zero-storage entry");
    std::unique_ptr<TriangleSelector> prepared;TriangleSelector::StateOnlySyncPlan plan;uint32_t polls=0u;
    require(lazy_entry_poll_real_exact_prepare(selector,annotation,prepared,plan,polls)==GpuPaintFillStepStatus::Complete&&
        prepared&&!plan.ready()&&!prepared->source_geometry_deferred()&&!prepared->has_deferred_state()&&
        prepared->serialize()==annotation&&selector.can_replace_mutable_state_from(*prepared),
        "the public budgeted detached producer must return a complete exact eager candidate, not a state-only shortcut");
    require(selector.replace_mutable_state_from(*prepared)&&!selector.source_geometry_deferred()&&
        !selector.has_deferred_state()&&selector.mutable_source_storage_bytes()>0u&&selector.serialize()==annotation&&
        prepared->source_geometry_deferred()&&prepared->has_deferred_state()&&prepared->serialize()==annotation,
        "explicit adoption transfers the old lazy representation only after exact candidate success");
    selector.simulate_failed_hover_attempt();
    ClippedFillProbe eager(f.volume->mesh(),f.palette);eager.deserialize(annotation,true);eager.simulate_failed_hover_attempt();
    const auto state=selector.state_at(seed);const uint32_t target=state==1u?2u:1u;
    const std::vector<GpuPaintStrokeBrushSample> seeds{seed};
    for(unsigned operation=0u;operation<3u;++operation){
        const auto kind=operation==0u?GpuPaintOperationKind::Triangle:GpuPaintOperationKind::Fill;
        const float angle=operation==1u?30.f:-1.f;
        GpuPaintRegionEdit actual,expected;
        require(selector.build_gpu_region_edit(kind,seed.p0,seed.facet_hint,target,angle,0.f,actual,&seeds)&&
            eager.build_gpu_region_edit(kind,seed.p0,seed.facet_hint,target,angle,0.f,expected,&seeds)&&
            !actual.cells.empty()&&actual.cells.size()==expected.cells.size(),
            "admitted lazy entry must support native Triangle, Edge30 and SameColor selection like the eager source");
        for(size_t i=0u;i<actual.cells.size();++i)require(actual.cells[i].key==expected.cells[i].key&&
            actual.cells[i].target==expected.cells[i].target,"cross-tool exact source cells differ from eager source");
    }
    require(selector.serialize()==annotation&&f.gpu.owner->current()==value&&
        f.gpu.owner->current_page_baseline().receipt==baseline.receipt&&f.gpu.owner->history_size()==history&&
        f.gpu.owner->history_cursor()==cursor&&f.volume->mmu_segmentation_facets.timestamp()==epoch&&
        f.volume->mmu_segmentation_facets.get_data()==annotation,
        "derived cross-tool preparation/selection must retain native authority, Model and history");
    require(selector.replace_mutable_state_from(*prepared)&&selector.source_geometry_deferred()&&
        selector.no_mutable_source_storage()&&selector.serialize()==annotation,
        "Undo-style swap restores the original lazy source storage representation");
    require(selector.replace_mutable_state_from(*prepared)&&!selector.source_geometry_deferred()&&
        selector.serialize()==annotation,"Redo-style swap restores the admitted exact materialized representation");
    require(selector.replace_mutable_state_from(*prepared)&&selector.source_geometry_deferred()&&
        selector.no_mutable_source_storage()&&selector.serialize()==annotation,
        "probe retirement restores the exact zero-storage entry for subsequent native painting");
    std::cout<<"LazyEntryBudgetedHandoff actual_public_detached_prepare=1 pending_observed=1 prepared_exact=1"
        <<" eager_source_cells_equal=1 triangle_edge30_same_color=1 authority_model_history_unchanged=1"
        <<" representation_undo_redo=1 source_capacity_restored_zero=1 actual_wx_tool_click=0 polls="<<polls<<'\n';
    f.sample(metrics,"lazy_entry_real_detached_candidate_and_cross_tool_handoff_verified");
}

TriangleSelector::TriangleSplittingData lazy_entry_budget_wire(unsigned depth,uint64_t& source_nodes)
{
    source_nodes=1u;for(unsigned i=0u;i<depth;++i)source_nodes=source_nodes*4u+1u;
    TriangleSelector::TriangleSplittingData data;data.triangles_to_split.emplace_back(0,0);
    data.used_states.resize(size_t(EnforcerBlockerType::ExtruderMax)+1u,false);data.used_states[1u]=true;
    data.bitstream.resize(size_t(source_nodes*4u),false);size_t cursor=0u;
    const auto encode=[&](auto&& self,unsigned remaining)->void{
        const unsigned code=remaining?3u:4u;
        for(unsigned bit=0u;bit<4u;++bit)data.bitstream[cursor++]=((code>>bit)&1u)!=0u;
        if(remaining)for(unsigned child=0u;child<4u;++child)self(self,remaining-1u);
    };
    encode(encode,depth);require(cursor==data.bitstream.size(),"finite source wire generator must consume its exact work bound");
    return data;
}

void lazy_entry_true_detached_budget_rejection(FillMetrics& metrics)
{
    auto mesh=std::make_shared<TriangleMesh>(make_cube(35.,35.,35.));
    const std::vector<ColorRGBA> palette{{0.f,1.f,0.f,1.f},{0.f,1.f,0.f,1.f}};
    LazyEntrySelectorProbe selector(*mesh,palette,0.6f,TriangleSelector::SourceGeometryMode::DeferredGpuEntry);
    selector.set_gpu_fill_mesh_owner(mesh);selector.set_gpu_fill_enabled(true);
    uint64_t source_nodes=0u;const auto data=lazy_entry_budget_wire(12u,source_nodes);
    const uint64_t internals=(source_nodes-1u)/4u;
    const uint64_t geometry_lower=LazyEntrySelectorProbe::source_geometry_bytes(
        uint64_t(mesh->facets_count())+internals*4u,uint64_t(mesh->its.vertices.size())+internals*3u);
    require(source_nodes==22369621u&&geometry_lower>(1ull<<30u)&&
        data.bitstream.size()/8u<12u*(1ull<<20u)&&selector.defer_deserialize(data,EnforcerBlockerType(1))&&
        selector.source_geometry_deferred()&&selector.no_mutable_source_storage()&&selector.serialize()==data,
        "a completely validated ~11MiB wire must require more geometry than the real one-GiB preparation hard cap");
    const auto revision=selector.fill_region_revision(),topology=selector.fill_region_topology_revision();
    const auto ledger=surface_paint_host_memory().stats().used_bytes;
    std::unique_ptr<TriangleSelector> prepared;TriangleSelector::StateOnlySyncPlan plan;uint32_t polls=0u;
    require(lazy_entry_poll_real_exact_prepare(selector,data,prepared,plan,polls)==GpuPaintFillStepStatus::Failed&&
        !prepared&&!plan.ready()&&selector.source_geometry_deferred()&&selector.no_mutable_source_storage()&&
        selector.serialize()==data&&selector.fill_region_revision()==revision&&selector.fill_region_topology_revision()==topology,
        "real detached geometry budget refusal must preserve exact lazy paint and allocate no large source geometry");
    for(unsigned repeat=0u;repeat<3u;++repeat)require(selector.prepare_gpu_fill_exact_snapshot(data,prepared,plan)==
        GpuPaintFillStepStatus::Failed&&!selector.gpu_fill_exact_snapshot_pending()&&!prepared&&!plan.ready()&&
        selector.source_geometry_deferred()&&selector.no_mutable_source_storage()&&selector.serialize()==data,
        "same-value terminal budget failure must remain bounded and must not relaunch a producer");
    selector.discard_gpu_fill_exact_snapshot();selector.release_gpu_fill_resources();
    require(surface_paint_host_memory().stats().used_bytes==ledger,
        "failed exact worker must release its tracked private controls without changing existing paint ledger owners");
    std::cout<<"LazyEntryBudgetRefusal validated_wire=1 source_nodes="<<source_nodes<<" input_bytes="<<data.bitstream.size()/8u
        <<" geometry_lower_bytes="<<geometry_lower<<" hard_cap_bytes="<<(1ull<<30u)
        <<" expected_production_reason=full_prepare_host_budget actual_detached_worker=1 source_capacity_zero=1"
        <<" original_paint_retained=1 same_value_auto_retry=0 fake_os=0 physical_small_ram_test=0 polls="<<polls<<'\n';
    metrics.sample_host("actual_lazy_detached_geometry_budget_rejected_without_large_allocation",surface_paint_host_memory().stats().used_bytes);

    // Reset deliberately removes the deferred payload pointer while retaining
    // the opt-in absent-source representation. The real producer must still
    // choose full preparation from source_geometry_deferred(), not state-only.
    selector.reset();TriangleSelector eager_empty(*mesh);const auto empty=eager_empty.serialize();
    require(selector.source_geometry_deferred()&&!selector.has_deferred_state()&&
        selector.no_mutable_source_storage()&&selector.serialize()==empty,
        "lazy clear leaves zero source capacity and the exact canonical empty value without a deferred pointer");
    selector.set_gpu_fill_enabled(true);prepared.reset();plan={};polls=0u;
    require(lazy_entry_poll_real_exact_prepare(selector,empty,prepared,plan,polls)==GpuPaintFillStepStatus::Complete&&
        prepared&&!plan.ready()&&!prepared->source_geometry_deferred()&&!prepared->has_deferred_state()&&
        prepared->serialize()==empty&&selector.can_replace_mutable_state_from(*prepared)&&
        selector.replace_mutable_state_from(*prepared)&&!selector.source_geometry_deferred()&&
        !selector.has_deferred_state()&&selector.source_triangle_count()==mesh->its.indices.size()&&
        selector.source_vertex_count()==mesh->its.vertices.size()&&selector.mutable_source_storage_bytes()>0u&&selector.serialize()==empty&&
        prepared->source_geometry_deferred()&&!prepared->has_deferred_state()&&prepared->serialize()==empty,
        "cleared lazy entry requires a real admitted detached full-source candidate before explicit empty-state adoption");
    std::cout<<"LazyEntryClearPreparation pending_observed=1 no_deferred_payload=1 source_capacity_zero_until_adoption=1"
        <<" real_budgeted_detached=1 eager_full_source_after_swap=1 canonical_empty_exact=1 fake_os=0 polls="<<polls<<'\n';
    metrics.sample_host("cleared_lazy_without_payload_real_full_source_preparation_adopted",surface_paint_host_memory().stats().used_bytes);
}

void lazy_native_page_pending_reentry_case(GLuint work,GLuint publish,FillMetrics& metrics)
{
    constexpr bool recolor=false;constexpr unsigned predecessor=1u;
    const TriangleSelector::TriangleSplittingData empty;
    ImportedOriginGlFixture f(work,publish,metrics,make_cube(35.,35.,35.),&empty,
        clipped_fill_reference_nodes,false,true);
    if(predecessor==0u){f.fill(Vec3f(8.f,0.f,25.f),3u,metrics);f.fill(Vec3f(0.f,8.f,25.f),4u,metrics);}
    else{
        require(!recolor&&predecessor<=2u,"Height/drag matrix changes only predecessor operation, without RGB edits");
        native_page_entry_producer_stroke(f,predecessor==1u,0u,metrics);
        native_page_entry_producer_stroke(f,predecessor==1u,1u,metrics);
        f.gpu.options=gpu_paint_persistent_hierarchy_working_options_for_source(f.request.facet_count,false,
            kGpuPaintMemoryFallbackBudgetBytes,false,true);
        f.render.paged_store_residency=f.gpu.source;const auto token=f.publish_model();f.capture(token);
        f.application_snapshot=f.gpu.owner->history_cursor()+1u;
        std::cout<<"NativeEntryClosePublication predecessor="<<predecessor<<" native_strokes=2 actual_model_publications=1"
            <<" final_published_registry_proof=1\n";
    }
    const size_t closed_index=f.values.size()-1u;
    f.compare_render(closed_index,metrics);const auto before_pixels=f.target.pixels();
    const auto owner=f.gpu.owner;const auto value=owner->current();const auto baseline=owner->current_page_baseline();
    const auto exact=f.snapshot();const auto annotation=f.volume->mmu_segmentation_facets.get_data();
    const auto epoch=f.volume->mmu_segmentation_facets.timestamp();const auto history=owner->history_size(),cursor=owner->history_cursor();
    const auto palette_before=f.palette;
    require(baseline.page_authority&&history==2u&&cursor==2u,"reentry begins at two genuine native accepted Page edits");
    f.release_resources();gpu_paint_persistent_hierarchy_working_release(f.gpu.fixture.runtime);f.gpu.source.reset();
    if(recolor){f.palette[3]=ColorRGBA(.7f,.1f,.85f,1.f);f.palette[4]=ColorRGBA(.1f,.85f,.75f,1.f);}
    require(f.palette.size()==palette_before.size(),"RGB edits retain every material index and physical slot");
    GpuPaintAuthorityRuntimeRestoreCandidate restored;GpuPaintAuthorityRuntimeRestoreReport report;
    require(gpu_paint_prepare_authority_runtime_restore(f.registry,f.volume->mesh(),f.volume->mmu_segmentation_facets,
        f.request,restored,report)==GpuPaintAuthorityRuntimeRestoreStatus::ReadyDurable&&restored.ready&&
        restored.page_owner==owner&&restored.page_baseline.receipt==baseline.receipt&&!restored.entry_import&&!report.imported_new_epoch,
        "normal close and optional RGB update must restore the exact durable native Page without a new CPU import");
    f.initialize_resources();
    LazyEntrySelectorProbe selector(f.volume->mesh(),f.palette,0.6f,
        TriangleSelector::SourceGeometryMode::DeferredGpuEntry);
    require(selector.source_geometry_deferred()&&selector.no_mutable_source_storage(),
        "real native two-Height reentry constructs opt-in source arrays with zero size AND capacity");
    require(selector.defer_deserialize(annotation,EnforcerBlockerType(f.palette.size()-1u))&&selector.has_deferred_state()&&
        selector.source_geometry_deferred()&&selector.no_mutable_source_storage(),
        "reentry constructs a genuine deferred selector from retained painted Model payload");
    const auto selector_before=selector.serialize();
    auto seed=std::make_shared<GpuPaintPagedStoreResidency>();seed->inherit_canonical_store_shadow_owner(owner);
    f.render.paged_store_residency=std::move(seed);
    auto status=f.pipeline.stage_or_poll_page_authority_residency(f.render,f.stroke,baseline,baseline.revision,
        f.render.page_authority_residency_pending,false);
    require(status==GpuPaintPageResidencyTransitionStatus::Pending&&f.render.page_authority_residency_pending&&
        f.render.page_authority_residency_pending->status()==GpuPaintPagedStoreResidencyStatus::Pending,
        "first genuine production Page stage returns a private Pending metadata fence without waiting");
    f.render.paged_store_residency=std::move(f.render.page_authority_residency_pending);
    const auto staged=f.render.paged_store_residency->staged_page_baseline();
    GpuPaintIndexedBodyGuides guides;guides.z_range={{-1000.f,1000.f}};f.target.clear();
    auto* shader=wxGetApp().get_shader("gpu_paint_gouraud");require(shader,"pending entry real shader registry");shader->start_using();
    const bool drawn=f.renderer.render_page_recovery(f.render,f.palette,Transform3d::Identity(),f.render_camera,
        Transform3d::Identity(),{{0.f,0.f,0.f,1.f}},false,&guides);
    require(!drawn&&!f.render.last_page_recovery_pending&&
        std::string(f.render.last_page_recovery_status)=="resources_unavailable"&&f.render.last_render_provisional,
        "a genuine Pending derivative exposes no qualified renderer view, matching the original failure logs");
    const auto state=pending_entry_state(f,selector);
    require(gpu_paint_page_entry_pending_wait_valid(state,staged,owner->current_page_baseline(),
        f.render.mesh_revision,f.render.domain_revision,f.request.facet_count),
        "exact Published native entry must remain preparing during its own metadata fence rather than abort or expand a CPU selector");
    require(f.renderer.render_source_body_while_preparing(f.render,f.palette,Transform3d::Identity(),f.render_camera,
        Transform3d::Identity(),{{0.f,0.f,0.f,1.f}},guides)&&f.render.last_render_provisional,
        "the production wait branch still requires a real provisional source-body draw without a complete-frame acknowledgement");
    require(selector.has_deferred_state()&&selector.serialize()==selector_before&&owner->current()==value&&
        owner->history_size()==history&&owner->history_cursor()==cursor&&f.snapshot()==exact&&
        f.volume->mmu_segmentation_facets.get_data()==annotation&&f.volume->mmu_segmentation_facets.timestamp()==epoch,
        "first pending entry frame preserves the exact hierarchy, deferred selector, history and Model");
    std::cout<<"NativePageEntryMetadataWindow rgb_changed="<<recolor<<" actual_pipeline_pending=1 real_recovery_rejected=1"
        <<" old_failure_reason=resources_unavailable shared_production_wait=1 provisional_body_drawn=1 complete_frame_ack=0"
        <<" current_owner_retained=1 cpu_fallback=0 manual_ready=0 polls_before_witness=0\n";
    if(!recolor&&predecessor==0u)pending_entry_strict_denials(f,state,staged,owner->current_page_baseline());
    f.sample(metrics,"actual_native_entry_metadata_pending_window_preserved");
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(30);size_t polls=0u;
    do{require(++polls<=10000u&&std::chrono::steady_clock::now()<deadline,"native entry metadata wait must finish finitely");
        status=f.pipeline.stage_or_poll_page_authority_residency(f.render,f.stroke,baseline,baseline.revision,
            f.render.page_authority_residency_pending,false);
        require(status!=GpuPaintPageResidencyTransitionStatus::Rejected,"healthy entry metadata must not become rejected");
        if(status==GpuPaintPageResidencyTransitionStatus::Pending)std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }while(status==GpuPaintPageResidencyTransitionStatus::Pending);
    require(status==GpuPaintPageResidencyTransitionStatus::Ready&&f.render.paged_store_residency->status()==
        GpuPaintPagedStoreResidencyStatus::Ready&&!f.render.page_authority_residency_pending,
        "normal zero-timeout polling verifies the same candidate's real GPU header and fence");
    f.gpu.source=f.render.paged_store_residency;
    const auto ready_state=pending_entry_state(f,selector);
    require(!gpu_paint_page_entry_pending_wait_valid(ready_state,staged,owner->current_page_baseline(),
        f.render.mesh_revision,f.render.domain_revision,f.request.facet_count),
        "once Ready the temporary entry exception ends and the ordinary exact draw must qualify");
    f.compare_render(closed_index,metrics);const auto after_pixels=f.target.pixels();
    require(selector.source_geometry_deferred()&&selector.no_mutable_source_storage(),
        "real Pending-to-Ready exact FBO display must allocate no mutable selector source geometry");
    require(recolor?after_pixels!=before_pixels:after_pixels==before_pixels,
        "reentry shades the current RGB palette while preserving unchanged-slot paint and original pixels when RGB is unchanged");
    require(owner->current()==value&&owner->history_size()==history&&owner->history_cursor()==cursor&&f.snapshot()==exact&&
        f.volume->mmu_segmentation_facets.get_data()==annotation&&f.volume->mmu_segmentation_facets.timestamp()==epoch&&
        selector.has_deferred_state()&&selector.serialize()==selector_before,
        "Ready display changes no paint authority, annotation epoch, history or deferred selector");
    if(predecessor==0u){f.navigate(1u,metrics);f.navigate(2u,metrics);f.compare_render(closed_index,metrics);}
    require(f.snapshot()==exact&&f.palette.size()==palette_before.size()&&owner->history_size()==history&&owner->history_cursor()==cursor,
        "reentry retains both accepted paint history units and live palette slots, including any exercised Undo/Redo");
    lazy_entry_budgeted_tool_handoff(f,selector,annotation,metrics);
    f.fill(Vec3f(8.f,0.f,25.f),2u,metrics);f.compare_render(f.values.size()-1u,metrics);
    require(selector.source_geometry_deferred()&&selector.no_mutable_source_storage()&&selector.serialize()==annotation,
        "subsequent genuine native GPU painting must leave the unrelated exact lazy source representation untouched");
    std::cout<<"LazyEntryNativeReentry source_vector_capacity_bytes="<<selector.mutable_source_storage_bytes()
        <<" native_height_strokes=2 actual_runtime_restore=ready_durable real_metadata_pending_then_ready=1"
        <<" exact_fbo=1 next_native_fill=1 actual_wx_entry=0 fake_os=0\n";
    require(owner->history_size()==3u&&owner->history_cursor()==3u&&f.gpu.queue.pending.empty()&&!f.gpu.queue.failed&&
        gpu_paint_page_close_publication_current(f.registry,f.request.key,owner,owner->current_page_baseline(),f.tokens.back()),
        "native painting remains usable after pending reentry, RGB redraw and Undo/Redo");
    std::cout<<"NativePageEntryPendingResult rgb_changed="<<recolor<<" predecessor="<<predecessor
        <<" real_close_publication=1 actual_runtime_restore=ready_durable"
        <<" pipeline_pending_then_ready=1 first_frame_shared_wait=1 no_wait_before_witness=1"
        <<" independent_current_fbo=1 annotation_epoch_retained=1 undo_redo="<<(predecessor==0u)<<" subsequent_native_fill=1"
        <<" physical_slot_count_unchanged=1 forced_resource_rebuild_without_handoff=1 cpu_fallback=0 manual_ready=0"
        <<" actual_plater_wx=0 polls="<<polls<<'\n';
    f.sample(metrics,"native_pending_reentry_render_history_and_next_paint_complete");
}

} // namespace
void test_imported_origin_history_runtime(GLuint work,GLuint publish,const char* output,const char* resources){
    if(const char* asset=std::getenv("CREALITY_GPU_PAINT_TEST_IMPORTED_ORIGIN_ASSET_PATH"))if(*asset){
        test_actual_imported_origin_history_runtime(work,publish,output,resources,asset);return;}
    const std::filesystem::path path=output?output:"gpu_paint_imported_origin_history_gl_metrics.json";
    HeightTriangleHiddenApp app(resources,path.parent_path()/"imported_origin_history_isolated_app_data");
    GpuPaintTest::RegressionMetrics metrics("gpu_paint_imported_origin_history_gl",
        "Real exact-import Published StoreProjection origin -> two sealed EdgeFill30 inputs and GPU Page/Model publications -> production application direction policy and actual Model annotation assignment -> actual pipeline Prepared -> annotation baseline/Registry -> owner commit -> pipeline install. Exact canonical/FBO, durable close/reentry and Undo2Redo2. Hidden wx shader registry withoutOnInit; no real Plater undo event or full application serializer. Default precision/budgets; OS/host/requestedGL measurements are not VRAM or wx click latency.");
    metrics.run("exact_import_edge_fill_application_undo_close_reentry",[&](auto& sample){imported_origin_history_gl_case(work,publish,sample);});
    metrics.run("empty_annotation_native_edge_fill_undo2_reentry",[&](auto& sample){empty_origin_native_edge_fill_history_gl_case(work,publish,sample);});
    metrics.run("clear_all_empty_eager_selector_reentry_then_repaint_history",[&](auto& sample){clear_all_eager_selector_pending_reentry_case(work,publish,sample);});
    metrics.run("clear_reentry_circle_application_undo3_redo3",[&](auto& sample){clear_all_eager_selector_pending_reentry_case(work,publish,sample,true);});
    metrics.run("native_page_reentry_waits_for_metadata_without_palette_change",[&](auto& sample){native_page_pending_reentry_case(work,publish,false,sample);});
    metrics.run("native_page_rgb_edit_reentry_waits_then_keeps_history",[&](auto& sample){native_page_pending_reentry_case(work,publish,true,sample);});
    metrics.run("two_default_precision_height_strokes_close_reentry_metadata_pending",[&](auto& sample){native_page_pending_reentry_case(work,publish,false,sample,1u);});
    metrics.run("two_default_precision_capsule_drags_close_reentry_metadata_pending",[&](auto& sample){native_page_pending_reentry_case(work,publish,false,sample,2u);});
    metrics.run("lazy_source_geometry_two_height_close_reentry_and_budgeted_tool_handoff",[&](auto& sample){lazy_native_page_pending_reentry_case(work,publish,sample);});
    metrics.run("lazy_source_geometry_detached_budget_refusal_preserves_exact_paint",[&](auto& sample){lazy_entry_true_detached_budget_rejection(sample);});
    metrics.write(path);require(metrics.passed(),"imported origin history GL regression failed; see metrics");
}
#endif
