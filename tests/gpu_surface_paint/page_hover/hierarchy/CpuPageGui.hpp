#pragma once
#include "CpuPagePipelineJson.hpp"
// Included in Native.hpp's private namespace after CpuSparseExperiment.hpp.
struct CpuPageGui {
    using PageSource=cpu_sparse::PageSource;
    static_assert(sizeof(PageSource)<=65536u,"GUI PageSource object exceeds the session control reservation");
    using ReuseSession=cpu_sparse::RegionSession;
    struct SessionInput {
        std::shared_ptr<GpuPaintCanonicalStoreOwner> owner;
        std::shared_ptr<const SurfacePaintFacetTopology> topology;
        std::shared_ptr<const TriangleMesh> geometry;
        GpuPaintCanonicalPageBaseline baseline;GpuPaintCanonicalPageHistorySnapshot history;
        uint64_t mesh_revision=0;
        static void check(const void* pointer) {
            const auto& input=*static_cast<const SessionInput*>(pointer);
            const auto current=input.owner->current_page_baseline();
            if(!input.owner->page_history_snapshot_is_current(input.history)||current.receipt!=input.baseline.receipt||
               current.archive!=input.baseline.archive||current.revision!=input.baseline.revision)
                throw std::runtime_error("CPU Page session source/history changed");
        }
        bool matches(const GpuPaintMeshResources& resource,const std::shared_ptr<const TriangleMesh>& mesh,
                     const std::shared_ptr<const SurfacePaintFacetTopology>& links)const {
            if(!resource.paged_store_residency||geometry!=mesh||topology!=links||mesh_revision!=resource.mesh_revision||
               resource.paged_store_residency->canonical_store_owner()!=owner)return false;
            const auto current=owner->current_page_baseline();
            return current.receipt==baseline.receipt&&current.archive==baseline.archive&&current.revision==baseline.revision&&
                owner->page_history_snapshot_is_current(history);
        }
        static std::unique_ptr<cpu_sparse::Source> make_source(const void* pointer,ReuseSession::Progress progress,void* context) {
            const auto& input=*static_cast<const SessionInput*>(pointer);
            return std::make_unique<PageSource>(*input.owner,*input.topology,progress,context,nullptr,32u,256u,true,1u);
        }
        static ReuseSession::SourceStats source_stats(const cpu_sparse::Source& source) {
            const auto& page=static_cast<const PageSource&>(source);
            return {page.page_reads(),page.group_count(),page.source_content_peak_bytes(),page.configured_source_content_bytes()};
        }
        ReuseSession::Input input(const std::shared_ptr<SessionInput>& strong)const {
            return {{geometry,strong,check},make_source,source_stats};
        }
    };
    struct Work {
        std::atomic<bool> cancelled{false};
        std::shared_ptr<GpuPaintCanonicalStoreOwner> owner;
        std::shared_ptr<const SurfacePaintFacetTopology> topology;
        std::shared_ptr<const TriangleMesh> geometry;
        GpuPaintCanonicalPageBaseline baseline;
        GpuPaintCanonicalPageHistorySnapshot history;
        cpu_sparse::Selection selected;
        std::optional<ReuseSession::Lease> lease;
        cpu_sparse::WorkerTimeline timeline;
        cpu_sparse::UploadCosts upload_costs;
        bool diagnostics=false,pipeline_recorded=false;
        uint64_t session_id=0;
        const cpu_sparse::Selection& selection()const {return lease?lease->result().selected:selected;}
        cpu_sparse::Key seed{};
        std::array<float,3> bary{};
        std::array<float,3> hit_point{};
        cpu_sparse::Key physical_seed{};
        uint32_t material=0;
        float angle_degrees=-1.f;
        double clip_ratio=0.;
        std::array<float,4> clip_plane{};
        bool clip_active=false,predicates=false;
        uint64_t parameter_generation=0;
        uint64_t host_peak=0,content_peak=0,configured_content=0,page_reads=0,groups=0;
        bool complete=false;
        double selection_ms=0,source_ms=0;
        std::string error;
        std::shared_ptr<const GpuPaintQueuedStroke> fill_input;
        std::shared_ptr<GpuPaintRegionEdit> fill_region;
        cpu_sparse::FillBatchStats fill_stats;
        Clock::time_point fill_deadline{};
        static void progress(void* pointer) {
            const auto& work=*static_cast<Work*>(pointer);
            if(work.cancelled.load(std::memory_order_relaxed))throw std::runtime_error("CPU Page request cancelled");
            if(work.fill_deadline!=Clock::time_point{}&&Clock::now()>=work.fill_deadline)
                throw std::runtime_error("Page fill gesture deadline");
        }
        void run() noexcept {
            if(diagnostics){timeline.worker_start_us=cpu_sparse::pipeline_clock_ns()/1000u;timeline.outcome=cpu_sparse::PipelineOutcome::Running;}
            const auto began=Clock::now();
            SurfacePaintHostMemoryScope scope(PageSource::host_limit_bytes);
            CpuControlCharge controls;
            try {
                progress(this);controls.acquire();
                if(!owner->page_history_snapshot_is_current(history))throw std::runtime_error("CPU Page start epoch changed");
                const auto source_began=Clock::now();
                {
                    PageSource source(*owner,*topology,progress,this,nullptr,32u,256u,true,1u);
                    source_ms=std::chrono::duration<double,std::milli>(Clock::now()-source_began).count();
                    if(!owner->page_history_snapshot_is_current(history))throw std::runtime_error("CPU Page source capture epoch changed");
                    if(fill_input) {
                        if(!geometry||!fill_input->sealed||fill_input->samples.empty())
                            throw std::runtime_error("Page fill worker input unavailable");
                        std::optional<cpu_sparse::GeometryPredicate> predicate;
                        if(predicates&&(clip_active||angle_degrees>=0.f))
                            predicate.emplace(*geometry,angle_degrees,clip_plane,clip_active);
                        const auto get_seed=[&](size_t index) {
                            progress(this);
                            const auto& sample=fill_input->samples[index];
                            if(sample.facet_hint<0||size_t(sample.facet_hint)>=geometry->its.indices.size())
                                throw std::runtime_error("Page fill frozen seed facet unavailable");
                            const auto& face=geometry->its.indices[size_t(sample.facet_hint)];
                            const auto& a=geometry->its.vertices[face[0]];
                            const auto& b=geometry->its.vertices[face[1]];
                            const auto& c=geometry->its.vertices[face[2]];
                            std::array<float,2> weights{};
                            if(!seed_barycentrics({a.x(),a.y(),a.z()},{b.x(),b.y(),b.z()},
                                {c.x(),c.y(),c.z()},{sample.p0.x(),sample.p0.y(),sample.p0.z()},weights))
                                throw std::runtime_error("Page fill degenerate/nonfinite frozen seed");
                            return cpu_sparse::FillBatchSeed{uint32_t(sample.facet_hint),
                                {1.f-weights[0]-weights[1],weights[0],weights[1]}};
                        };
                        fill_region=cpu_sparse::build_fill_batch(source,fill_input->samples.size(),get_seed,
                            fill_input->target,baseline.revision,predicate?&*predicate:nullptr,
                            fill_stats,[&]{progress(this);});
                    } else {
                    const auto physical=cpu_sparse::page_hit(source,seed[0],bary);physical_seed=physical.key;
                    seed=cpu_sparse::fill_batch_detail::canonical_seed(source,physical);
                    material=physical.material;
                    if(predicates&&(clip_active||angle_degrees>=0.f)) {
                        if(!geometry)throw std::runtime_error("CPU Page immutable predicate geometry missing");
                        const cpu_sparse::GeometryPredicate predicate(*geometry,angle_degrees,clip_plane,clip_active);
                        selected=cpu_sparse::select(source,seed,material,&predicate);
                    } else selected=cpu_sparse::select(source,seed,material);
                    if(selected.adaptive_geometry)cpu_sparse::freeze_membership(source,selected);
                    }
                    source.check();progress(this);
                    if(!owner->page_history_snapshot_is_current(history))throw std::runtime_error("CPU Page final epoch changed");
                    page_reads=source.page_reads();groups=source.group_count();
                    content_peak=source.source_content_peak_bytes();configured_content=source.configured_source_content_bytes();
                    if(content_peak>configured_content||configured_content>PageSource::source_cache_limit_bytes)
                        throw std::runtime_error("CPU Page source-content cap");
                    if(!fill_input&&selected.members.empty())throw std::runtime_error("CPU Page empty complete selection");
                }
                selection_ms=std::chrono::duration<double,std::milli>(Clock::now()-began).count();
                complete=true;
            }catch(const std::exception& failure){error=failure.what();}
            catch(...){error="CPU Page unknown worker failure";}
            host_peak=scope.peak_bytes;
            if(!scope.valid||host_peak>PageSource::host_limit_bytes){complete=false;error="CPU Page Host ownership/cap";}
            // Exported selection allocations intentionally transfer to the GUI.
            // Source/history borrowed owners remain strongly retained in Work.
            scope.close();
            if(diagnostics) {
                timeline.worker_finish_us=cpu_sparse::pipeline_clock_ns()/1000u;
                timeline.publish_us=cpu_sparse::pipeline_clock_ns()/1000u;
                timeline.outcome=cancelled.load(std::memory_order_relaxed)?cpu_sparse::PipelineOutcome::Cancelled:
                    complete?cpu_sparse::PipelineOutcome::Published:cpu_sparse::PipelineOutcome::Failed;
            }
        }
    };
    struct DrawReceipt {
        uint64_t frame=0,request=0,ordinal=0,mesh_revision=0,commit_revision=0;
        GLuint contour=0,position=0,index=0;
        cpu_sparse::Key seed{};
        uint64_t selected=0,edges=0,contours=0;
        uint64_t parameter_generation=0,drawn_us=0;
        float angle_degrees=-1.f;
        double clip_ratio=0.;
        std::array<float,4> clip_plane{};
        bool clip_active=false;
    };
    std::array<DrawReceipt,8> draw_receipts{}; // Bounded witnesses survive intervening autonomous frames.
    std::string directory,state="idle",error;
    std::shared_ptr<Work> work;
    std::future<void> future;
    std::shared_ptr<ReuseSession> session;
    std::shared_ptr<SessionInput> session_input; // Released on GUI only, after worker join.
    std::shared_ptr<const GpuPaintQueuedStroke> fill_input;
    Clock::time_point fill_deadline{};
    bool reuse_graph=false,diagnostics=false,capture_vertices=false;
    cpu_sparse::TimelineRing<cpu_sparse::PipelineRecord,16> pipeline_records;
    cpu_sparse::TimelineRing<cpu_sparse::WorkerTimeline,16> last_worker_timelines;
    static_assert(sizeof(pipeline_records)+sizeof(last_worker_timelines)+2u*sizeof(cpu_sparse::PipelineRecord)<
        cpu_sparse::pipeline_gui_control_bytes,"pipeline records exceed reserved GUI control storage");
    uint64_t session_close_count=0;
    nlohmann::json last_session_close=nlohmann::json::object();
    std::unique_ptr<CpuContourUpload> contour;
    std::unique_ptr<large_oracle::CpuPageReferenceRaster> reference_raster;
    uint64_t reference_release_count=0,reference_release_bytes=0,reference_skip_count=0;
    bool reference_buffers_deleted=true,reference_programs_deleted=true,reference_vaos_deleted=true;
    std::array<std::array<uint64_t,4>,4> reference_skip_receipts{};
    GLuint vao=0,position=0,index=0,page=0;
    uint64_t request=0,cancelled=0,draws=0,drawn_edges=0,mesh_revision=0,retained_bytes=0;
    uint64_t projection_revision=0;GLuint projection_position=0,projection_index=0;
    const void* painter=nullptr;
    int mesh=-1;
    uint32_t facet=UINT32_MAX;
    Vec3f hit=Vec3f::Zero();
    Vec4f clipping=Vec4f::Zero();
    std::shared_ptr<GpuPaintPagedStoreResidency> residency;
    SurfacePaintRevision residency_revision{};
    std::shared_ptr<const SurfacePaintFacetTopology> topology;
    std::shared_ptr<const TriangleMesh> geometry_owner;
    const TriangleMesh* geometry=nullptr;
    const GpuPaintMeshResources* last_resource=nullptr;
    Transform3d transform=Transform3d::Identity();
    bool ready=false,dirty=false,bootstrapped=false,unsupported_clip=false;
    bool predicates=false,clip_active=false,parameters_valid=false;
    float angle_degrees=-1.f;
    double clip_ratio=0.;
    uint64_t parameter_generation=0;
    Transform3d parameter_transform=Transform3d::Identity();
    Eigen::Matrix4d parameter_view=Eigen::Matrix4d::Identity(),parameter_projection=Eigen::Matrix4d::Identity();
    std::array<int,4> parameter_viewport{};
    double seed_ms=0,bootstrap_ms=0,upload_ms=0,ready_ms=0,first_draw_ms=0,source_wait_ms=0;
    Clock::time_point requested{};
    explicit CpuPageGui(std::string shaders,bool extended=false,bool reuse=false,bool diagnostic=false,bool capture=false)
        :directory(std::move(shaders)),reuse_graph(reuse),diagnostics(diagnostic),capture_vertices(capture),predicates(extended) {
        if(directory.size()>4096u)throw std::runtime_error("CPU Page shader directory limit");
    }
    ~CpuPageGui(){stop();try{close_session();}catch(...){}if(vao)glDeleteVertexArrays(1,&vao);}
    void record_pipeline(cpu_sparse::PipelineOutcome outcome)noexcept {
        if(diagnostics&&work&&!future.valid()&&work->timeline.enabled&&!work->pipeline_recorded) {
            if(!work->timeline.upload_end_us&&work->upload_costs.end_us)work->timeline.upload_end_us=work->upload_costs.end_us;
            work->timeline.outcome=outcome;pipeline_records.push({work->timeline,work->upload_costs});work->pipeline_recorded=true;
        }
    }
    static nlohmann::json timeline_observation(const cpu_sparse::WorkerTimeline& row) {return CpuPagePipelineJson::timeline_observation(row);}
    static nlohmann::json upload_observation(const cpu_sparse::UploadCosts& row) {return CpuPagePipelineJson::upload_observation(row);}
    nlohmann::json worker_history_observation()const {
        return CpuPagePipelineJson::worker_history(session?session->timelines():last_worker_timelines);
    }
    nlohmann::json pipeline_history_observation()const {
        auto rows=nlohmann::json::array();
        for(size_t i=0;i<pipeline_records.size();++i) {
            const auto& row=pipeline_records.at(i);
            rows.push_back({{"timeline",timeline_observation(row.timeline)},{"upload_costs",upload_observation(row.upload)}});
        }
        return {{"records",std::move(rows)},{"total",pipeline_records.total},{"overwritten",pipeline_records.overwritten()},{"capacity",16u}};
    }
    void release_reference() noexcept {
        if(!reference_raster)return;
        const auto names=reference_raster->handles();reference_raster.reset();
        ++reference_release_count;reference_release_bytes+=names.gpu_bytes;
        if(names.buffer)reference_buffers_deleted&=glIsBuffer(names.buffer)==GL_FALSE;
        if(names.program)reference_programs_deleted&=glIsProgram(names.program)==GL_FALSE;
        if(names.vao)reference_vaos_deleted&=glIsVertexArray(names.vao)==GL_FALSE;
    }
    nlohmann::json reference_release_observation() const {
        return {{"count",reference_release_count},{"bytes",reference_release_bytes},
            {"bytes_scope","cumulative deleted payload; not peak VRAM"},
            {"buffers_deleted",reference_buffers_deleted},{"programs_deleted",reference_programs_deleted},{"vaos_deleted",reference_vaos_deleted}};
    }
    void stop() noexcept {
        release_reference();
        if(work)work->cancelled.store(true,std::memory_order_relaxed);
        if(session&&work&&work->session_id)session->cancel(work->session_id);
        if(future.valid())try{future.get();}catch(...){}
        record_pipeline(cpu_sparse::PipelineOutcome::Cancelled);
        contour.reset();work.reset();ready=false;drawn_edges=0;
    }
    nlohmann::json close_session() {
        if(session) {
            if(work){session->cancel(work->session_id);work->lease.reset();work->complete=false;}
            session->shutdown();const auto stats=session->metrics();
            if(diagnostics)last_worker_timelines=session->timelines();
            last_session_close={{"reuse_graph",reuse_graph},{"session_closed",stats.session_closed},
                {"session_valid",stats.session_valid},{"session_live_bytes",stats.session_live_bytes},
                {"session_peak_bytes",stats.session_peak_bytes},{"session_live_leases",stats.session_live_leases},
                {"cache_bytes",stats.cache_bytes},{"cache_ready",stats.cache_ready}};
            session.reset();session_input.reset();++session_close_count;
        }
        return last_session_close;
    }
    void invalidate(const char* reason) {
        if(work||ready||state=="pending")++cancelled;
        stop();dirty=true;state=reason;error.clear();ready_ms=first_draw_ms=upload_ms=0;
    }
    void move(const void* owner,int target,uint32_t root,const Vec3f& point) {
        if(painter==owner&&mesh==target&&facet==root&&hit==point)return;
        invalidate("pending");painter=owner;mesh=target;facet=root;hit=point;++request;requested=Clock::now();
        if(target<0||root==UINT32_MAX){state="inactive";dirty=false;}
    }
    bool current(const GpuPaintMeshResources& resource) const {
        return work&&!work->cancelled.load(std::memory_order_relaxed)&&work->parameter_generation==parameter_generation&&
            work->geometry==geometry_owner&&resource.paged_store_residency==residency&&
            resource.mesh_revision==mesh_revision&&resource.source_position_buffer==position&&
            resource.source_facet_index_buffer==index&&residency->revision()==residency_revision&&
            residency->canonical_store_owner()==work->owner&&work->owner->page_history_snapshot_is_current(work->history)&&
            work->owner->current_page_baseline().receipt==work->baseline.receipt;
    }
    void prepare(const GpuPaintMeshResources& resource,const TriangleMesh& model,
                 const std::shared_ptr<const SurfacePaintFacetTopology>& links) {
        const auto began=Clock::now();
        if(!links||links->facet_count()!=resource.source_facet_count||facet>=model.its.indices.size())
            throw std::runtime_error("CPU Page production topology/seed unavailable");
        if(!collect_retired_blocks())throw std::runtime_error("CPU Page prior contour still retiring");
        residency=resource.paged_store_residency;
        if(!residency||residency->status()!=GpuPaintPagedStoreResidencyStatus::Ready)
            throw std::runtime_error("CPU Page residency unavailable");
        const auto bootstrap_began=Clock::now();
        bootstrapped=!residency->staged_page_baseline().valid();
        // The legacy origin's lazy publication is measured setup, never hidden
        // in the claimed read-only asynchronous query endpoint.
        const auto owner=residency->canonical_store_owner();residency_revision=residency->revision();
        const auto baseline=owner?owner->current_page_baseline():GpuPaintCanonicalPageBaseline{};
        if(!owner||!baseline.valid()||!baseline.archive||!baseline.receipt)
            throw std::runtime_error("CPU Page canonical authority unavailable");
        bootstrap_ms=std::chrono::duration<double,std::milli>(Clock::now()-bootstrap_began).count();
        auto candidate=std::make_shared<Work>();candidate->owner=owner;candidate->baseline=baseline;candidate->topology=links;
        if(fill_input&&reuse_graph)throw std::runtime_error("Page fill batch requires one frozen worker");
        candidate->fill_input=fill_input;candidate->fill_deadline=fill_deadline;
        candidate->diagnostics=diagnostics;candidate->upload_costs.enabled=diagnostics;candidate->upload_costs.capture_vertices=capture_vertices;
        if(diagnostics) {
            candidate->timeline.enabled=true;candidate->timeline.request=request;
            candidate->timeline.parameter_generation=parameter_generation;
            candidate->timeline.request_us=uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(requested.time_since_epoch()).count());
        }
        candidate->geometry=geometry_owner;candidate->angle_degrees=angle_degrees;candidate->predicates=predicates;
        candidate->clip_ratio=clip_ratio;
        candidate->clip_plane={clipping.x(),clipping.y(),clipping.z(),clipping.w()};
        candidate->clip_active=clip_active;candidate->parameter_generation=parameter_generation;
        if(owner->capture_page_history_snapshot(owner->current(),candidate->history)!=GpuPaintCanonicalStoreShadowStatus::HistoryPrepared)
            throw std::runtime_error("CPU Page history snapshot unavailable");
        if(candidate->history.values().capacity()*sizeof(std::shared_ptr<const GpuPaintCanonicalStoreValue>)>65536u)
            throw std::runtime_error("CPU Page history control reserve");
        const auto& f=model.its.indices[facet];const auto& a=model.its.vertices[f[0]];
        const auto& b=model.its.vertices[f[1]];const auto& c=model.its.vertices[f[2]];
        std::array<float,2> bary{};
        if(!seed_barycentrics({a[0],a[1],a[2]},{b[0],b[1],b[2]},{c[0],c[1],c[2]},
            {hit[0],hit[1],hit[2]},bary))throw std::runtime_error("CPU Page degenerate/nonfinite seed");
        candidate->bary={1.f-bary[0]-bary[1],bary[0],bary[1]};candidate->seed={facet,0u,0u,0u};
        candidate->hit_point={hit.x(),hit.y(),hit.z()};
        topology=links;position=resource.source_position_buffer;index=resource.source_facet_index_buffer;
        if(!position||!index)throw std::runtime_error("CPU Page borrowed mesh unavailable");
        const auto cache=residency->page_cache_owner();page=cache?cache->buffer:0u;
        mesh_revision=resource.mesh_revision;retained_bytes=retained_gpu_bytes(resource);
        if(reuse_graph) {
            if(session&&(!session->accepting()||!session_input||!session_input->matches(resource,geometry_owner,links)))close_session();
            if(!session) {
                auto input=std::make_shared<SessionInput>();input->owner=owner;input->baseline=baseline;
                input->topology=links;input->geometry=geometry_owner;input->history=candidate->history;
                input->mesh_revision=resource.mesh_revision;session_input=std::move(input);
                try{session=ReuseSession::create(session_input->input(session_input));}
                catch(...){session_input.reset();throw;}
            }
            ReuseSession::Request query;query.root=candidate->seed;query.bary=candidate->bary;
            query.angle=candidate->angle_degrees;query.plane=candidate->clip_plane;
            query.clipped=candidate->clip_active;query.predicates=candidate->predicates;query.submitted=requested;
            query.gui_request=request;query.parameter_generation=parameter_generation;
            if(diagnostics){query.diagnostic_now=cpu_sparse::pipeline_clock_ns;query.timeline.request_us=candidate->timeline.request_us;}
            candidate->session_id=session->submit(std::move(query));
            candidate->timeline.session_id=candidate->session_id;
        }
        work=std::move(candidate);seed_ms=std::chrono::duration<double,std::milli>(Clock::now()-began).count();
        state="pending";dirty=false;error.clear();
        if(!reuse_graph) {
            if(diagnostics){work->timeline.submit_us=cpu_sparse::pipeline_clock_ns()/1000u;work->timeline.outcome=cpu_sparse::PipelineOutcome::Queued;}
            future=std::async(std::launch::async,[job=work]{job->run();});
        }
    }
    void render(const void* owner,int target,const GpuPaintMeshResources* resource,const TriangleMesh& model,
                const Transform3d& matrix,const Vec4f& clip,bool eligible,
                const std::shared_ptr<const SurfacePaintFacetTopology>& links,
                const std::shared_ptr<const TriangleMesh>& immutable_geometry,float angle,double ratio) {
        geometry=&model;last_resource=resource;transform=matrix;
        projection_revision=resource?resource->mesh_revision:0u;
        projection_position=resource?resource->source_position_buffer:0u;projection_index=resource?resource->source_facet_index_buffer:0u;
        if(session&&(!resource||!session_input||!session_input->matches(*resource,immutable_geometry,links))) {
            invalidate("pending");++request;requested=Clock::now();close_session();
        }
        const bool was_unsupported=unsupported_clip;
        const auto bounds=model.bounding_box(); // Cached mesh statistics, no source scan.
        const bool effective_clip=cpu_sparse::clip_may_remove_geometry({clip.x(),clip.y(),clip.z(),clip.w()},
            {bounds.min.x(),bounds.min.y(),bounds.min.z()},{bounds.max.x(),bounds.max.y(),bounds.max.z()});
        unsupported_clip=!predicates&&effective_clip;
        if(was_unsupported&&!unsupported_clip&&state=="rejected") {
            invalidate("pending");++request;requested=Clock::now();
        }
        if(!eligible||!resource||painter!=owner||mesh!=target||facet>=model.its.indices.size()) {
            if(painter==owner&&mesh==target){invalidate("inactive");dirty=false;}
            return;
        }
        if(!immutable_geometry||immutable_geometry.get()!=&model||!std::isfinite(angle)||angle< -1.f||angle>90.f||
           !std::isfinite(ratio)||ratio<0.||ratio>1.) {
            invalidate("rejected");dirty=false;error="CPU Page geometry/angle input unavailable";return;
        }
        const auto& current_camera=wxGetApp().plater()->get_camera();
        const Eigen::Matrix4d view=current_camera.get_view_matrix().matrix();
        const Eigen::Matrix4d projection=current_camera.get_projection_matrix().matrix();
        const auto& viewport=current_camera.get_viewport();
        const std::array<int,4> dimensions{viewport[0],viewport[1],viewport[2],viewport[3]};
        const bool changed=!parameters_valid||angle_degrees!=angle||clip_ratio!=ratio||clipping!=clip||geometry_owner!=immutable_geometry||
            parameter_transform.matrix()!=matrix.matrix()||parameter_view!=view||parameter_projection!=projection||parameter_viewport!=dimensions;
        if(changed) {
            invalidate("pending");++request;++parameter_generation;requested=Clock::now();parameters_valid=true;
            angle_degrees=angle;clip_ratio=ratio;clipping=clip;geometry_owner=immutable_geometry;clip_active=predicates&&effective_clip;
            parameter_transform=matrix;parameter_view=view;parameter_projection=projection;parameter_viewport=dimensions;
        }
        if(unsupported_clip){invalidate("rejected");dirty=false;error="CPU Page active clipping unsupported";return;}
        if(work&&(!current(*resource)||topology!=links||clipping!=clip)) {
            invalidate("pending");++request;requested=Clock::now();
        }
        clipping=clip;
        try {
            if(state=="inactive"){dirty=true;state="pending";++request;requested=Clock::now();}
            if(state=="rejected")return;
            if(!ready&&requested!=Clock::time_point{}&&Clock::now()-requested>=std::chrono::seconds(30))
                throw std::runtime_error("CPU Page GUI request deadline");
            if(dirty) {
                if(!links||!resource->paged_store_residency||resource->paged_store_residency->status()!=GpuPaintPagedStoreResidencyStatus::Ready||!collect_retired_blocks()) {
                    state="waiting_source_setup";
                    source_wait_ms=std::chrono::duration<double,std::milli>(Clock::now()-requested).count();return;
                }
                prepare(*resource,model,links);
            }
            if(!work)return;
            bool arrived=false;
            if(reuse_graph&&!work->lease) {
                auto lease=session->poll(work->session_id);
                if(!lease)return;
                const auto& result=lease->result();
                work->seed=result.seed;work->physical_seed=result.physical_seed;work->material=result.material;
                work->selection_ms=result.selection_ms;work->source_ms=result.source_ms;work->host_peak=result.host_peak;
                work->page_reads=result.source.page_reads;work->groups=result.source.groups;
                work->content_peak=result.source.content_peak;work->configured_content=result.source.configured_content;
                work->complete=result.complete;work->error=result.error.data();work->lease.emplace(std::move(*lease));arrived=true;
                if(diagnostics)work->timeline=result.timeline;
            } else if(future.valid()) {
                if(future.wait_for(std::chrono::seconds(0))!=std::future_status::ready)return;
                future.get();arrived=true;
                if(diagnostics){work->timeline.gui_poll_us=cpu_sparse::pipeline_clock_ns()/1000u;work->timeline.outcome=cpu_sparse::PipelineOutcome::Consumed;}
            }
            if(arrived) {
                if(!work->complete)throw std::runtime_error(work->error.empty()?"CPU Page incomplete worker":work->error);
                if(!current(*resource))throw std::runtime_error("CPU Page stale before upload");
                const auto began=Clock::now();
                if(diagnostics)work->timeline.upload_begin_us=cpu_sparse::pipeline_clock_ns()/1000u;
                auto candidate=std::make_unique<CpuContourUpload>();
                const auto progress=[&]{
                    if(!current(*resource))throw std::runtime_error("CPU Page changed during contour upload");
                    if(requested!=Clock::time_point{}&&Clock::now()-requested>=std::chrono::seconds(30))
                        throw std::runtime_error("CPU Page GUI request deadline");
                    const auto stats=surface_paint_host_memory().stats();
                    const auto budget=surface_paint_select_host_memory_budget(surface_paint_query_host_memory(),stats.used_bytes);
                    if(budget.headroom_bytes<65536u||stats.used_bytes>=std::min(stats.limit_bytes,budget.limit_bytes))
                        throw std::runtime_error("CPU Page low Host memory during upload");
                };
                candidate->upload(work->selection(),directory,position,index,progress,[&](uint64_t bytes){
                    uint64_t peak=0;
                    if(!admit_current_contour(*resource,bytes,residency->staged_budget_bytes(),retained_bytes,peak))
                        throw std::runtime_error("CPU Page contour residency admission");
                },false,(diagnostics||capture_vertices)?&work->upload_costs:nullptr);
                if(diagnostics)work->timeline.upload_end_us=cpu_sparse::pipeline_clock_ns()/1000u;
                if(!vao)glGenVertexArrays(1,&vao);
                if(!vao||glGetError()!=GL_NO_ERROR)throw std::runtime_error("CPU Page contour VAO");
                if(!current(*resource))throw std::runtime_error("CPU Page stale completed contour");
                upload_ms=std::chrono::duration<double,std::milli>(Clock::now()-began).count();
                contour=std::move(candidate);ready=true;state="ready";
                ready_ms=std::chrono::duration<double,std::milli>(Clock::now()-requested).count();
            }
            if(!ready||!contour||!current(*resource))return;
            const auto& camera=wxGetApp().plater()->get_camera();
            const Matrix4f view=(camera.get_view_matrix()*matrix).matrix().cast<float>();
            const Matrix4f projection=camera.get_projection_matrix().matrix().cast<float>();
            glUseProgram(contour->draw_program);glBindBufferBase(GL_SHADER_STORAGE_BUFFER,2,contour->buffer);
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER,5,position);glBindBufferBase(GL_SHADER_STORAGE_BUFFER,6,index);
            glUniformMatrix4fv(glGetUniformLocation(contour->draw_program,"view_model_matrix"),1,GL_FALSE,view.data());
            glUniformMatrix4fv(glGetUniformLocation(contour->draw_program,"projection_matrix"),1,GL_FALSE,projection.data());
            ui(contour->draw_program,"clip_active",work->clip_active?1u:0u);glUniform4fv(glGetUniformLocation(contour->draw_program,"clip_plane"),1,clip.data());
            glBindVertexArray(vao);glEnable(GL_DEPTH_TEST);glDepthFunc(GL_LEQUAL);glDepthMask(GL_FALSE);
            if(work->selection().contours.size()>uint64_t(std::numeric_limits<GLsizei>::max())/2u)
                throw std::runtime_error("CPU Page contour draw range");
            const auto* canvas=wxGetApp().plater()->get_view3D_canvas3D();
            if(!canvas||!canvas->gpu_paint_test_painter_frame_active())
                throw std::runtime_error("CPU Page contour requires an actual Painter frame");
            const auto draw_frame=canvas->gpu_paint_scene_frame_serial();
            if(!draw_frame)throw std::runtime_error("CPU Page contour frame unavailable");
            nlohmann::json raster_identity;
            if(reference_raster) {
                std::array<float,16> vm{},pm{};std::copy_n(view.data(),16u,vm.data());std::copy_n(projection.data(),16u,pm.data());
                const auto& vp=camera.get_viewport();
                raster_identity=predicate_identity();raster_identity.update({{"request",request},{"material",work->material},
                    {"seed_key",work->seed},{"frame_serial",draw_frame},{"view_model",vm},{"projection",pm},
                    {"viewport",std::array<int,4>{vp[0],vp[1],vp[2],vp[3]}}});
                if(reference_raster->before_draw(raster_identity)) {
                    const auto prior_draws=draws;
                    reference_raster->after_draw(raster_identity);
                    reference_skip_receipts[reference_skip_count++%reference_skip_receipts.size()]={draw_frame,request,prior_draws,draws};
                    return; // Independent reference frame creates no candidate draw/fence/latency receipt.
                }
            }
            glDrawArrays(GL_LINES,0,GLsizei(work->selection().contours.size()*2u));
            if(glGetError()!=GL_NO_ERROR)throw std::runtime_error("CPU Page contour draw");
            if(reference_raster)reference_raster->after_draw(raster_identity);
            // The last DRAW, rather than the upload, owns the retirement fence.
            if(contour->fence)glDeleteSync(contour->fence);
            contour->fence=glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE,0);glFlush();contour->ready=false;
            if(!contour->fence)throw std::runtime_error("CPU Page draw retirement fence");
            ++draws;drawn_edges=work->selection().contours.size();
            draw_receipts[(draws-1u)%draw_receipts.size()]={draw_frame,request,draws,mesh_revision,
                work->baseline.revision.commit_revision,contour->buffer,position,index,work->seed,
                work->selection().members.size(),work->selection().boundaries.size(),drawn_edges,
                parameter_generation,PaintProfiling::timestamp_us(),angle_degrees,clip_ratio,work->clip_plane,work->clip_active};
            if(first_draw_ms==0)first_draw_ms=std::chrono::duration<double,std::milli>(Clock::now()-requested).count();
            if(diagnostics&&!work->timeline.first_draw_us) {
                work->timeline.first_draw_us=draw_receipts[(draws-1u)%draw_receipts.size()].drawn_us;
                record_pipeline(cpu_sparse::PipelineOutcome::Drawn);
            }
        }catch(const std::exception& failure){const std::string reason=failure.what();
            record_pipeline(cpu_sparse::PipelineOutcome::Failed);invalidate("rejected");dirty=false;error=reason;}
    }
    nlohmann::json observation(const GpuPaintMeshResources* observed_source=nullptr) const {
        const bool completed=work&&!future.valid()&&work->complete;
        const bool pipeline_readable=work&&(reuse_graph||!future.valid()); // Uncached worker owns its timeline until future.get().
        const auto session_stats=session?session->metrics():ReuseSession::Metrics{};
        auto reference_skips=nlohmann::json::array();for(const auto& row:reference_skip_receipts)if(row[0])reference_skips.push_back(row);
        auto receipts=nlohmann::json::array();
        for(const auto& receipt:draw_receipts)if(receipt.frame)receipts.push_back({
            {"frame_serial",receipt.frame},{"request",receipt.request},{"draws",receipt.ordinal},
            {"contour_buffer",receipt.contour},{"source_mesh_revision",receipt.mesh_revision},
            {"source_commit_revision",receipt.commit_revision},{"borrowed_position_buffer",receipt.position},
            {"borrowed_index_buffer",receipt.index},{"seed_key",receipt.seed},{"selected",receipt.selected},
            {"edges",receipt.edges},{"drawn_edges",receipt.contours},
            {"parameter_generation",receipt.parameter_generation},{"drawn_us",receipt.drawn_us},
            {"mode",receipt.angle_degrees<0.f?"same_color":"edge_detection"},
            {"angle_degrees",receipt.angle_degrees},{"clip_ratio",receipt.clip_ratio},{"clip_plane",receipt.clip_plane},{"clip_active",receipt.clip_active}});
        return {{"armed",true},{"engine","cpu_page"},{"state",state},{"request",request},{"cancelled",cancelled},
            {"pipeline_diagnostics",diagnostics},{"capture_vertices",capture_vertices},
            {"upload_costs",diagnostics&&pipeline_readable?upload_observation(work->upload_costs):nlohmann::json(nullptr)},
            {"pipeline_timeline",diagnostics&&pipeline_readable?timeline_observation(work->timeline):nlohmann::json(nullptr)},
            {"worker_history",diagnostics?worker_history_observation():nlohmann::json(nullptr)},
            {"pipeline_history",diagnostics?nlohmann::json{{"total",pipeline_records.total},{"overwritten",pipeline_records.overwritten()},
                {"capacity",16u},{"details_in_default_observation",false}}:nlohmann::json(nullptr)},
            {"ready",ready},{"dirty",dirty},{"error",error},{"selected",completed?work->selection().members.size():0u},
            {"processed",ready&&completed?work->selection().members.size():0u},{"edges",completed?work->selection().boundaries.size():0u},
            {"reuse_graph",reuse_graph},{"cache_builds",session_stats.cache_builds},{"cache_queries",session_stats.cache_queries},
            {"cache_bytes",session_stats.cache_bytes},{"cache_ready",session_stats.cache_ready},
            {"session_peak_bytes",session_stats.session_peak_bytes},{"session_live_bytes",session_stats.session_live_bytes},
            {"session_pending",session_stats.session_pending},{"session_live_leases",session_stats.session_live_leases},
            {"session_cancelled",session_stats.session_cancelled},{"session_fallbacks",session_stats.session_fallbacks},
            {"session_fallback_reason",session_stats.fallback_reason.data()},
            {"session_close_count",session_close_count},{"last_session_close",last_session_close},
            {"seed_state",completed?work->material:0u},{"seed_depth",completed?work->seed[3]:0u},
            {"seed_key",completed?nlohmann::json(work->seed):nlohmann::json(nullptr)},
            {"physical_seed",completed?nlohmann::json(work->physical_seed):nlohmann::json(nullptr)},
            {"current_request",request},{"draws",draws},{"drawn_edges",drawn_edges},
            {"predicates",predicates},{"parameter_generation",parameter_generation},{"angle_degrees",angle_degrees},{"clip_ratio",clip_ratio},
            {"mode",angle_degrees<0.f?"same_color":"edge_detection"},
            {"clip_plane",std::array<float,4>{clipping.x(),clipping.y(),clipping.z(),clipping.w()}},
            {"clip_active",clip_active},{"shared_geometry",bool(geometry_owner)},
            {"cpu_selection_ms",completed?work->selection_ms:0.},{"source_prepare_ms",completed?work->source_ms:0.},
            {"seed_ms",seed_ms},{"source_wait_ms",source_wait_ms},{"bootstrap_setup_ms",bootstrap_ms},{"bootstrap_performed",bootstrapped},
            {"contour_upload_ms",upload_ms},{"request_to_ready_ms",ready_ms},{"request_to_first_draw_ms",first_draw_ms},
            {"host_peak_bytes",completed?work->host_peak:0u},{"source_content_peak_bytes",completed?work->content_peak:0u},
            {"configured_source_content_bytes",completed?work->configured_content:0u},
            {"page_reads",completed?work->page_reads:0u},{"registered_groups",completed?work->groups:0u},
            {"borrowed_position_buffer",position},{"borrowed_index_buffer",index},{"borrowed_page_buffer",page},
            {"source_provenance",work&&work->baseline.receipt?uint32_t(work->baseline.receipt->provenance()):0u},
            {"source_current",observed_source&&observed_source==last_resource&&completed?current(*observed_source):false},
            {"page_archive_borrowed",work&&bool(work->baseline.archive)},
            {"source_commit_revision",work?work->baseline.revision.commit_revision:0u},
            {"source_mesh_revision",mesh_revision},{"shared_topology",bool(topology)},
            {"unsupported_clip",unsupported_clip},
            {"gpu_errors",0u},{"gpu_outline_bytes",contour?contour->bytes:0u},
            {"gpu_outline_buffer",contour?contour->buffer:0u},{"draw_receipts",std::move(receipts)},
            {"reference_raster",reference_raster?reference_raster->observation():nlohmann::json(nullptr)},
            {"reference_skip_receipts",std::move(reference_skips)},{"reference_release",reference_release_observation()},
            {"acceptance_complete",false},{"timing_scope","request-to-draw excludes actual presentation; bootstrap/seed are explicit setup"}};
    }
    nlohmann::json export_selection(const nlohmann::json& command,const GpuPaintMeshResources* resource) const {
        if(!ready||!work||future.valid()||!work->complete||!resource||!current(*resource)||
           command.at("request").get<uint64_t>()!=request)throw std::runtime_error("CPU Page export requires current complete drawn request");
        const auto audit_deadline=Clock::now()+std::chrono::seconds(30);
        while(!contour->ready) {
            if(!current(*resource)||Clock::now()>=audit_deadline)throw std::runtime_error("CPU Page GPU audit stale/deadline");
            const auto status=glClientWaitSync(contour->fence,GL_SYNC_FLUSH_COMMANDS_BIT,1000000);
            if(status==GL_WAIT_FAILED)throw std::runtime_error("CPU Page GPU audit fence");
            contour->ready=status==GL_ALREADY_SIGNALED||status==GL_CONDITION_SATISFIED;
        }
        contour->audit(work->selection());
        if(!current(*resource))throw std::runtime_error("CPU Page export changed after GPU audit");
        const auto output=std::filesystem::u8path(command.at("directory").get<std::string>());
        if(!output.is_absolute()||std::filesystem::exists(output)||!std::filesystem::create_directory(output))
            throw std::runtime_error("CPU Page export directory must be fresh and absolute");
        cpu_export_rows(work->selection().members,output/"members.bin");cpu_export_rows(work->selection().boundaries,output/"boundary.bin");

        nlohmann::json result={{"complete",true},{"request",request},{"members_path",(output/"members.bin").u8string()},
            {"boundary_path",(output/"boundary.bin").u8string()},{"member_count",work->selection().members.size()},
            {"boundary_count",work->selection().boundaries.size()},{"seed_key",work->seed},{"material",work->material},
            {"gpu_payload_audited",true},{"contour_gpu_bytes",contour->bytes}};
        result.update(predicate_identity());
        if(predicates&&work->selection().boundaries.size()<=90000u&&work->selection().members.size()<=30000u) {
            const auto path=output/"boundary-local.jsonl";std::ofstream stream(path,std::ios::binary);
            for(const auto& edge:work->selection().boundaries) {
                const auto t=cpu_sparse::frozen_member_triangle(work->selection(),{edge[0],edge[1],edge[2],edge[3]});
                const auto a=t[edge[4]],b=t[(edge[4]+1u)%3u];
                const auto point=[&](uint32_t parameter) {
                    cpu_sparse::detail::Point p{};
                    for(size_t k=0;k<2u;++k) {
                        const auto numerator=(b[k]-a[k])*int64_t(parameter);
                        if(numerator%cpu_sparse::detail::D)throw std::runtime_error("CPU Page nonintegral export endpoint");
                        p[k]=a[k]+numerator/cpu_sparse::detail::D;
                    }
                    return local_point(edge[0],p);
                };
                stream<<nlohmann::json::array({point(edge[5]),point(edge[6])}).dump()<<'\n';
                if(!stream||!current(*resource))throw std::runtime_error("CPU Page stale/failed local contour export");
            }
            stream.flush();if(!stream)throw std::runtime_error("CPU Page local contour flush");
            result["world_boundary_path"]=path.u8string();
        }
        if(!current(*resource))throw std::runtime_error("CPU Page changed during complete export");
        return result;
    }
    nlohmann::json predicate_identity() const {
        if(!work)throw std::runtime_error("CPU Page predicate identity missing");
        return {{"coordinate_space","source_local"},{"angle_degrees",work->angle_degrees},
            {"clip_plane",work->clip_plane},{"clip_active",work->clip_active},{"clip_ratio",work->clip_ratio},
            {"parameter_generation",work->parameter_generation},{"source_commit_revision",work->baseline.revision.commit_revision},
            {"source_mesh_revision",mesh_revision},{"mode",work->angle_degrees<0.f?"same_color":"edge_detection"}};
    }
    nlohmann::json local_point(uint32_t root,const cpu_sparse::detail::Point& point) const {
        if(!work||!work->geometry)throw std::runtime_error("CPU Page local geometry unavailable");
        const auto& mesh=*work->geometry;const auto& face=mesh.its.indices.at(root);
        const double x=double(point[0])/double(cpu_sparse::detail::D),y=double(point[1])/double(cpu_sparse::detail::D);
        const Vec3d p=mesh.its.vertices.at(face[0]).cast<double>()*(1.-x-y)+
            mesh.its.vertices.at(face[1]).cast<double>()*x+mesh.its.vertices.at(face[2]).cast<double>()*y;
        if(!p.allFinite())throw std::runtime_error("CPU Page nonfinite export point");
        return nlohmann::json::array({p.x(),p.y(),p.z()});
    }
    nlohmann::json project_roots(const nlohmann::json& command,const GpuPaintMeshResources* resource) const {
        const auto& roots=command.at("roots");
        if(!geometry||!resource||resource!=last_resource||resource->mesh_revision!=projection_revision||
           resource->source_position_buffer!=projection_position||resource->source_facet_index_buffer!=projection_index||
           resource->source_facet_count!=geometry->its.indices.size()||!roots.is_array()||roots.size()>1024u)
            throw std::runtime_error("CPU Page bounded projection source unavailable");
        const auto& camera=wxGetApp().plater()->get_camera();const auto& viewport=camera.get_viewport();
        if(viewport[0]!=0||viewport[1]!=0||viewport[2]<=0||viewport[3]<=0)
            throw std::runtime_error("CPU Page projection requires whole canvas viewport");
        const Eigen::Matrix4d matrix=camera.get_projection_matrix().matrix()*camera.get_view_matrix().matrix()*transform.matrix();
        nlohmann::json points=nlohmann::json::array();
        for(const auto& value:roots) {
            const auto root=value.get<uint32_t>();
            if(root>=geometry->its.indices.size())throw std::runtime_error("CPU Page projection root range");
            const auto& f=geometry->its.indices[root];
            const Vec3d centroid=(geometry->its.vertices[f[0]].cast<double>()+geometry->its.vertices[f[1]].cast<double>()+
                geometry->its.vertices[f[2]].cast<double>())/3.;
            const Eigen::Vector4d p=matrix*Eigen::Vector4d(centroid.x(),centroid.y(),centroid.z(),1.);
            if(!p.allFinite()||p.w()<=1e-12)continue;
            points.push_back({{"root",root},{"x",(p.x()/p.w()+1.)*viewport[2]*.5},
                {"y",viewport[3]-(p.y()/p.w()+1.)*viewport[3]*.5},{"depth",(p.z()/p.w()+1.)*.5}});
        }
        return {{"points",points},{"viewport",viewport},{"request",request},{"source_current",true}};
    }
};
