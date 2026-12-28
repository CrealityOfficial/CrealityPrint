#pragma once
#include "CpuPageRegionGraph.hpp"
#include "CpuPageSeed.hpp"
#include "CpuPagePipelineCosts.hpp"
#include "CpuPageContour.hpp"
#include "CpuPageCapacityMemo.hpp"
#include "CpuPageSmartFill.hpp"
#include "CpuPageDirectQuery.hpp"
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>

namespace Slic3r::GUI::PageFill::cpu_sparse {
// One immutable source cohort, one worker and one joint allocation scope.
// The caller retains the source Input until shutdown has joined this worker.
// Only leases cross threads: Selection payloads are never moved or freed there.
class RegionSession:public std::enable_shared_from_this<RegionSession> {
public:
    // Covers both GUI-captured history vectors (<=64 KiB + allocator overhead
    // each), the bounded factory Source object and fixed slots/control objects.
    // This reservation is included in the joint Host cap.
    static constexpr uint64_t control_reserve_bytes=256u*1024u;
    static constexpr uint64_t host_limit_bytes=ContourLimits::hover_host_bytes;
    using Clock=std::chrono::steady_clock;
    using Progress=void(*)(void*);
    struct SourceStats {uint64_t page_reads=0,groups=0,content_peak=0,configured_content=0;};
    struct Request;
    struct Input {
        RegionGraph::Binding binding;
        std::unique_ptr<Source>(*make_source)(const void*,Progress,void*)=nullptr;
        SourceStats(*source_stats)(const Source&)=nullptr;
        void(*publication_probe)(const void*)=nullptr; // Optional CPU fault-injection seam.
        // Immutable input owns callback context; report before flattening the exception.
        void(*invalid_normal_reporter)(const void*,const Request&,const InvalidSourceNormal&)noexcept=nullptr;
        uint64_t graph_cache_limit_bytes=RegionGraph::cache_limit_bytes; // May only lower the hard cap.
        uint64_t boundary_candidate_budget=detail::boundary_candidate_limit_bytes; // Lower-only optional scratch policy.
        // Enabled routes never build a RegionGraph during an interactive request.
        // Existing ready graphs remain usable. Unsupported direct inputs use the
        // same-color exact query, after rechecking cancellation and authority.
        bool(*direct_query)(const void*,Source&,const Request&,const Key&,uint32_t,Selection&,direct::Stats&,direct::WholeFaceIndex&)=nullptr;
        uint64_t reserved_host_bytes=0; // Completed cold-rebound members retained outside this worker.
        std::weak_ptr<const void> reserved_host_owner;
    };
    struct Request {
        uint64_t id=0;Key root{};std::array<float,3> bary{};
        float angle=-1.f;std::array<float,4> plane{};bool clipped=false,predicates=true;
        Clock::time_point submitted{};
        std::shared_ptr<std::atomic<bool>> cancelled;
        uint64_t gui_request=0,parameter_generation=0;
        DiagnosticClock::Now diagnostic_now=nullptr;
        WorkerTimeline timeline;
        SelectionMode mode=SelectionMode::Connected;
        SmartFillParameters smart_fill;
        bool compact_render_contours=false;
    };
    struct Result {
        Selection selected;Key seed{},physical_seed{};SplitTrail seed_trail{};uint32_t material=0;
        SourceStats source;double selection_ms=0,source_ms=0;
        uint64_t host_peak=0;bool complete=false,component_reusable=false;std::array<char,512> error{};
        WorkerTimeline timeline;DiagnosticClock::Now diagnostic_now=nullptr;
        uint64_t raw_contour_count=0;double contour_compaction_ms=0;
        double graph_build_ms=0,fallback_ms=0;bool fallback_workspace_reused=false;uint64_t reused_summaries=0;
        bool direct_used=false;direct::Stats direct_stats;
        std::array<char,512> direct_fallback{};
    };
    struct Metrics {
        bool cache_ready=false,session_pending=false,session_closed=false,session_valid=true;
        uint64_t cache_builds=0,cache_queries=0,cache_bytes=0,session_peak_bytes=0,session_live_bytes=0;
        uint64_t session_live_leases=0,session_cancelled=0,session_fallbacks=0;
        uint64_t cache_nodes=0,cache_contacts=0,session_limit_bytes=0;
        uint64_t whole_index_bytes=0; // Separate from the optional RegionGraph and its counters.
        uint64_t capacity_memo_hits=0,capacity_memo_bytes=0,capacity_memo_ranges=0,fallback_workspace_reuses=0;
        std::array<char,512> fallback_reason{};
    };
    class Lease {
    public:
        Lease()=default;~Lease(){release();}
        Lease(const Lease&)=delete;Lease& operator=(const Lease&)=delete;
        Lease(Lease&& other)noexcept:m_owner(std::move(other.m_owner)),m_slot(other.m_slot),m_generation(other.m_generation){}
        Lease& operator=(Lease&& other)noexcept {
            if(this!=&other){release();m_owner=std::move(other.m_owner);m_slot=other.m_slot;m_generation=other.m_generation;}return *this;
        }
        const Result& result()const {
            detail::require(bool(m_owner),"empty region session lease");return m_owner->m_slots[m_slot].result;
        }
    private:
        friend class RegionSession;
        Lease(std::shared_ptr<RegionSession> owner,size_t slot,uint64_t generation)
            :m_owner(std::move(owner)),m_slot(slot),m_generation(generation){}
        void release()noexcept {
            if(m_owner){m_owner->release(m_slot,m_generation);m_owner.reset();}
        }
        std::shared_ptr<RegionSession> m_owner;size_t m_slot=0;uint64_t m_generation=0;
    };
    static std::shared_ptr<RegionSession> create(Input input) {
        auto session=std::shared_ptr<RegionSession>(new RegionSession(std::move(input)));
        session->m_worker=std::thread([pointer=session.get()]{pointer->loop();});
        std::unique_lock<std::mutex> lock(session->m_mutex);
        session->m_cv.wait(lock,[&]{return session->m_started||session->m_metrics.session_closed;});
        if(session->m_startup_error[0])throw std::runtime_error(session->m_startup_error.data());
        return session;
    }
    ~RegionSession(){shutdown();}
    uint64_t submit(Request request) {
        std::lock_guard<std::mutex> lock(m_mutex);
        detail::require(!m_closing&&!m_metrics.session_closed,"region session is closed");
        cancel_token(m_active);if(m_pending){cancel_token(m_pending->cancelled);record_pending_cancel(*m_pending);}
        request.id=++m_next;request.cancelled=std::make_shared<std::atomic<bool>>(false);
        if(request.submitted==Clock::time_point{})request.submitted=Clock::now();
        if(request.diagnostic_now) {
            request.timeline.enabled=true;request.timeline.request=request.gui_request;
            request.timeline.parameter_generation=request.parameter_generation;request.timeline.session_id=request.id;
            request.timeline.submit_us=request.diagnostic_now()/1000u;request.timeline.outcome=PipelineOutcome::Queued;
        }
        m_selection_seed.reset();
        m_latest=request.id;m_pending=std::move(request);
        for(auto& slot:m_slots)if(slot.state==State::Ready){record_ready_cancel(slot.result);slot.state=State::Release;}
        m_cv.notify_all();return m_latest;
    }
    void cancel(uint64_t id)noexcept {
        std::lock_guard<std::mutex> lock(m_mutex);
        if(id==m_latest)m_selection_seed.reset();
        if(m_active_id==id)cancel_token(m_active);
        if(m_pending&&m_pending->id==id){cancel_token(m_pending->cancelled);record_pending_cancel(*m_pending);m_pending.reset();}
        for(auto& slot:m_slots)if(slot.id==id&&slot.state==State::Ready){record_ready_cancel(slot.result);slot.state=State::Release;}
        m_cv.notify_all();
    }
    // A connected request can identify its leaf before component selection finishes.
    std::optional<Lease> poll(uint64_t id, std::optional<Key>* selection_seed=nullptr,SplitTrail* trail=nullptr) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if(selection_seed)selection_seed->reset();
        if(m_startup_error[0])throw std::runtime_error(m_startup_error.data());
        if(m_closing||id!=m_latest)return std::nullopt;
        if(selection_seed)*selection_seed=m_selection_seed;
        if(trail)*trail=m_seed_trail;
        for(size_t i=0;i<m_slots.size();++i)if(m_slots[i].state==State::Ready&&m_slots[i].id==id) {
            auto& result=m_slots[i].result;
            if(result.diagnostic_now){result.timeline.gui_poll_us=result.diagnostic_now()/1000u;result.timeline.outcome=PipelineOutcome::Consumed;}
            m_slots[i].state=State::Leased;++m_live_leases;
            return Lease(shared_from_this(),i,m_slots[i].generation);
        }
        return std::nullopt;
    }
    Metrics metrics()const {
        std::lock_guard<std::mutex> lock(m_mutex);auto result=m_metrics;
        result.session_pending=m_busy||bool(m_pending);result.session_live_leases=m_live_leases;return result;
    }
    TimelineRing<WorkerTimeline,16> timelines()const {
        std::lock_guard<std::mutex> lock(m_mutex);return m_timelines;
    }
    bool accepting()const {
        std::lock_guard<std::mutex> lock(m_mutex);return !m_closing&&!m_metrics.session_closed;
    }
    void shutdown() {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            detail::require(m_live_leases==0,"release region session leases before shutdown");
            m_closing=true;cancel_token(m_active);if(m_pending){cancel_token(m_pending->cancelled);record_pending_cancel(*m_pending);m_pending.reset();}
        }
        m_cv.notify_all();
        if(m_worker.joinable()) {
            detail::require(m_worker.get_id()!=std::this_thread::get_id(),"region session cannot join itself");m_worker.join();
        }
    }
private:
    enum class State {Free,Filling,Ready,Leased,Release};
    struct Slot {State state=State::Free;uint64_t generation=0,id=0;Result result;};
    explicit RegionSession(Input input):m_input(std::move(input)) {
        detail::require(m_input.binding.geometry&&m_input.binding.authority&&m_input.binding.check_current&&
            m_input.make_source&&m_input.source_stats,"region session missing immutable source callbacks");
    }
    void cancel_token(const std::shared_ptr<std::atomic<bool>>& token)noexcept {
        if(token&&!token->exchange(true,std::memory_order_relaxed))++m_metrics.session_cancelled;
    }
    void record_pending_cancel(Request& request)noexcept {
        if(request.diagnostic_now) {
            request.timeline.worker_finish_us=request.diagnostic_now()/1000u;
            request.timeline.outcome=PipelineOutcome::Cancelled;m_timelines.push(request.timeline);
        }
    }
    void record_ready_cancel(const Result& result)noexcept {
        if(result.diagnostic_now){auto row=result.timeline;row.outcome=PipelineOutcome::Cancelled;m_timelines.push(row);}
    }
    void release(size_t index,uint64_t generation)noexcept {
        std::lock_guard<std::mutex> lock(m_mutex);auto& slot=m_slots[index];
        assert(slot.state==State::Leased&&slot.generation==generation&&m_live_leases>0);
        slot.state=State::Release;--m_live_leases;m_cv.notify_all();
    }
    static void progress(void* pointer) {
        const auto& request=*static_cast<const Request*>(pointer);
        if(request.cancelled->load(std::memory_order_relaxed))throw std::runtime_error("CPU Page session request cancelled");
    }
    static uint32_t summary(Source& source,uint32_t token,uint32_t depth) {
        source.step();detail::require(depth<=31u,"CPU Page session seed depth");
        if(token<=kSurfacePaintMaterialCount)return token;
        const auto children=source.children(token&0x7fffffffu);const auto state=summary(source,children[0],depth+1u);
        if(state==UINT32_MAX)return state;
        for(size_t i=1;i<surface_paint_subdivision_child_count(detail::row_split(children));++i)if(summary(source,children[i],depth+1u)!=state)return UINT32_MAX;
        return state;
    }
    static bool domain_miss(const std::string& reason) {
        return reason=="region graph seed outside its complete component"||
               reason=="region graph is not a ready matching material component";
    }
    static void copy_reason(std::array<char,512>& destination,const char* reason)noexcept {
        size_t i=0;for(;i+1u<destination.size()&&reason[i];++i)destination[i]=reason[i];destination[i]='\0';
    }
    static bool fallback_allowed(const std::string& reason) {
        return reason.find("region graph cache cap")!=std::string::npos||
               reason.find("region graph node capacity")!=std::string::npos||
               reason.find("region graph contact capacity")!=std::string::npos||
               reason.find("region graph predicate incompatible")!=std::string::npos;
    }
    static bool deterministic_capacity(const std::string& reason) {
        return reason=="region graph cache cap" || reason=="region graph node capacity" ||
            reason=="region graph contact capacity";
    }
    using CapacityMiss=CapacityMemo;
    void check_request(const Request& request) {
        progress(const_cast<Request*>(&request));
        detail::require(Clock::now()-request.submitted<std::chrono::seconds(30),"CPU Page session request deadline");
        m_input.binding.check_current(m_input.binding.authority.get());
    }
    void execute(Request& request,Result& result,SurfacePaintHostMemoryScope& scope) {
        result.timeline=request.timeline;result.diagnostic_now=request.diagnostic_now;
        if(request.diagnostic_now){result.timeline.worker_start_us=request.diagnostic_now()/1000u;result.timeline.outcome=PipelineOutcome::Running;}
        const auto began=Clock::now();
        try {
            check_request(request);const auto source_began=Clock::now();
            {
                auto source=m_input.make_source(m_input.binding.authority.get(),progress,&request);
                result.source_ms=std::chrono::duration<double,std::milli>(Clock::now()-source_began).count();
                check_request(request);
                const auto physical=page_hit(*source,request.root[0],request.bary);result.physical_seed=physical.key;result.seed_trail=physical.trail;
                if(m_input.direct_query && request.mode==SelectionMode::Connected && !(m_graph&&m_graph->ready())) {
                    // Expose the current physical leaf immediately for same-leaf
                    // in-flight reuse; it is narrower than any folded canonical leaf.
                    {std::lock_guard<std::mutex> lock(m_mutex);
                     if(request.id==m_latest&&!m_closing&&!request.cancelled->load()){m_selection_seed=physical.key;m_seed_trail=physical.trail;}}
                    try {
                        result.direct_used=m_input.direct_query(m_input.binding.authority.get(),*source,request,
                            physical.key,physical.material,result.selected,result.direct_stats,m_whole_faces);
                    }catch(const direct::Unsupported& error){copy_reason(result.direct_fallback,error.what());}
                    catch(const std::bad_alloc&){
                        m_whole_faces.clear();
                        copy_reason(result.direct_fallback,"direct Page allocation refused");
                    }
                    // A cancelled or stale request must not enter the slow path.
                    check_request(request);source->check();
                    if(result.direct_used){result.seed=physical.key;result.material=physical.material;}
                }
                if(result.direct_used) {
                    // Complete immutable membership and contour are already ready.
                } else if(request.mode==SelectionMode::SmartFill) {
                    result.seed={request.root[0],0u,0u,0u};result.material=physical.material;
                    result.selected=select_smart_fill(*source,*m_input.binding.geometry,request.smart_fill,
                        GeometryPredicate(*m_input.binding.geometry,request.angle,request.plane,request.clipped),
                        1u,[&](size_t){return request.root[0];});
                } else if(request.mode==SelectionMode::Triangle) {
                    result.seed=physical.key;result.material=physical.material;
                    result.selected=physical_leaf_selection(physical);
                } else {
                    detail::require(request.mode==SelectionMode::Connected,"CPU Page session invalid selection mode");
                    result.seed={request.root[0],0u,0u,0u};auto token=source->root_token(result.seed[0]);
                    for(uint32_t depth=0;;++depth) {
                        const auto state=summary(*source,token,depth);
                        if(state!=UINT32_MAX){result.material=state;break;}
                        detail::require(depth<physical.key[3],"CPU Page session seed normalization did not terminate");
                        const auto child=uint32_t((detail::path(physical.key)>>(2u*depth))&3u);
                        const auto path=detail::path(result.seed)|(uint64_t(child)<<(2u*depth));
                        result.seed={result.seed[0],uint32_t(path),uint32_t(path>>32u),depth+1u};
                        token=source->children(token&0x7fffffffu)[child];
                    }
                    detail::require(result.material==physical.material,"CPU Page session physical/canonical material differs");
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        if(request.id==m_latest && !m_closing && !request.cancelled->load(std::memory_order_relaxed))
                            {m_selection_seed=result.seed;m_seed_trail=physical.trail;}
                    }
                    const bool capacity_known=request.predicates&&m_capacity_miss&&
                        m_capacity_miss->matches(*source,result.seed,result.material);
                    if(capacity_known)++m_capacity_memo_hits;
                    bool fallback=!request.predicates||capacity_known,new_capacity_miss=false;
                    std::unique_ptr<detail::TraversalWorkspace> fallback_workspace;
                    if(request.predicates&&!fallback) {
                        if(!m_graph)m_graph=std::make_unique<RegionGraph>(m_input.binding,m_input.graph_cache_limit_bytes);
                        if(m_graph->ready()) {
                            try {
                                ++m_cache_queries;result.selected=m_graph->select(*source,result.seed,result.material,
                                    request.angle,request.plane,request.clipped);
                            }catch(const std::runtime_error& error) {
                                const std::string reason=error.what();
                                if(domain_miss(reason))m_graph->clear();
                                else if(fallback_allowed(reason)){m_graph->clear();fallback=true;copy_reason(m_fallback_reason,reason.c_str());}
                                else throw;
                            }
                        }
                        if(!fallback&&!m_graph->ready()) {
                            if(m_input.direct_query) {
                                fallback=true;copy_reason(m_fallback_reason,"interactive graph construction disabled");
                            } else {
                            const auto graph_began=Clock::now();
                            try {
                                fallback_workspace=std::make_unique<detail::TraversalWorkspace>(*source,true);
                                ++m_cache_builds;m_graph->build(*source,result.seed,result.material,nullptr,fallback_workspace.get());
                                result.graph_build_ms=std::chrono::duration<double,std::milli>(Clock::now()-graph_began).count();
                                fallback_workspace.reset();
                                ++m_cache_queries;result.selected=m_graph->select(*source,result.seed,result.material,
                                    request.angle,request.plane,request.clipped);
                            }catch(const std::bad_alloc&) {
                                fallback_workspace.reset();
                                m_graph->clear();fallback=true;copy_reason(m_fallback_reason,"region graph allocation refused");
                            }catch(const std::runtime_error& error) {
                                const std::string reason=error.what();if(!fallback_allowed(reason))throw;
                                if(deterministic_capacity(reason)) {
                                    m_capacity_miss.emplace(source->cache_identity(),result.seed,result.material);new_capacity_miss=true;
                                }
                                m_graph->clear();fallback=true;copy_reason(m_fallback_reason,reason.c_str());
                            }
                            if(result.graph_build_ms==0.)result.graph_build_ms=std::chrono::duration<double,std::milli>(Clock::now()-graph_began).count();
                            }
                        }
                    }
                    if(fallback) {
                        const auto fallback_began=Clock::now();
                        check_request(request);source->check();
                        if(fallback_workspace) {
                            result.fallback_workspace_reused=true;++m_fallback_workspace_reuses;
                            result.reused_summaries=fallback_workspace->summaries.size();
                        }else source->reset_tokens();
                        if(request.predicates) {
                            ++m_fallbacks;const GeometryPredicate predicate(*m_input.binding.geometry,request.angle,request.plane,request.clipped);
                            result.selected=cpu_sparse::select(*source,result.seed,result.material,&predicate,nullptr,nullptr,true,false,
                                detail::PageEdgeIndex::limit_bytes,fallback_workspace.get(),m_input.boundary_candidate_budget);
                        }else result.selected=cpu_sparse::select(*source,result.seed,result.material,nullptr,nullptr,nullptr,true);
                        fallback_workspace.reset();
                        result.fallback_ms=std::chrono::duration<double,std::milli>(Clock::now()-fallback_began).count();
                        if(new_capacity_miss) {
                            try {m_capacity_miss->remember(result.selected,[&]{check_request(request);source->geometry_step();});}
                            catch(const std::bad_alloc&){m_capacity_miss.emplace(source->cache_identity(),result.seed,result.material);}
                            check_request(request);source->check();
                        }
                    }
                }
                if(request.mode==SelectionMode::Connected) {
                    // Direct queries freeze adaptive ancestors alongside members, including
                    // the click-only route. Generic queries still freeze from their source.
                    if(result.selected.adaptive_geometry && !result.direct_used)freeze_membership(*source,result.selected);
                    // GeometryPredicate crossing is symmetric. Its only directed
                    // exception is admission of an initially clipped-out seed.
                    result.component_reusable=!request.predicates ||
                        GeometryPredicate(*m_input.binding.geometry,request.angle,request.plane,request.clipped).admissible(*source,result.seed);
                }
                source->check();check_request(request);result.source=m_input.source_stats(*source);
                detail::require(result.source.content_peak<=result.source.configured_content&&
                    result.source.configured_content<=16ull<<20,"CPU Page session source-content cap");
                detail::require(request.mode==SelectionMode::SmartFill || !result.selected.members.empty(),
                    "CPU Page session empty complete selection");
                result.raw_contour_count=result.selected.contours.size();
                if(request.compact_render_contours&&!result.direct_used) {
                    const auto compact_began=Clock::now();
                    auto pressure_checked=compact_began-std::chrono::milliseconds(10);
                    compact_contours(result.selected.contours,[&]{
                        check_request(request);
                        const auto now=Clock::now();
                        if(now-pressure_checked>=std::chrono::milliseconds(10)) {
                            source->check();pressure_checked=now;
                        }
                    });
                    source->check();
                    result.contour_compaction_ms=std::chrono::duration<double,std::milli>(Clock::now()-compact_began).count();
                }
            }
            check_request(request);result.selection_ms=std::chrono::duration<double,std::milli>(Clock::now()-began).count();
            result.complete=true;
        }catch(const InvalidSourceNormal& error) {
            copy_reason(result.error,error.what());
            if(m_input.invalid_normal_reporter)
                m_input.invalid_normal_reporter(m_input.binding.authority.get(),request,error);
        }catch(const std::exception& error){copy_reason(result.error,error.what());}
        catch(...){copy_reason(result.error,"CPU Page session unknown worker failure");}
        result.host_peak=scope.peak_bytes;
        if(!scope.valid||scope.peak_bytes>host_limit_bytes){result.complete=false;copy_reason(result.error,"CPU Page session joint Host ownership/cap");}
        if(request.diagnostic_now) {
            result.timeline.worker_finish_us=request.diagnostic_now()/1000u;
            result.timeline.outcome=result.complete?PipelineOutcome::Completed:PipelineOutcome::Failed;
        }
    }
    void snapshot(SurfacePaintHostMemoryScope& scope)noexcept {
        m_metrics.cache_builds=m_cache_builds;m_metrics.cache_queries=m_cache_queries;
        m_metrics.capacity_memo_hits=m_capacity_memo_hits;m_metrics.fallback_workspace_reuses=m_fallback_workspace_reuses;
        m_metrics.capacity_memo_bytes=m_capacity_miss?m_capacity_miss->bytes():0u;
        m_metrics.capacity_memo_ranges=m_capacity_miss?m_capacity_miss->ranges():0u;
        const auto graph=m_graph?m_graph->stats():RegionGraph::Stats{};
        m_metrics.cache_ready=m_graph&&m_graph->ready();m_metrics.cache_bytes=graph.cache_bytes;
        m_metrics.whole_index_bytes=m_whole_faces.bytes();
        m_metrics.cache_nodes=graph.nodes;m_metrics.cache_contacts=graph.contacts;
        m_metrics.session_limit_bytes=scope.limit_bytes;
        m_metrics.session_live_bytes=scope.used_bytes;m_metrics.session_peak_bytes=scope.peak_bytes;
        m_metrics.session_valid=scope.valid;m_metrics.session_fallbacks=m_fallbacks;m_metrics.fallback_reason=m_fallback_reason;
    }
    void loop()noexcept {
        SurfacePaintHostMemoryScope scope(host_limit_bytes);bool controls=false,fatal=false;
        uint64_t reservation=0;
        try {
            if(!m_input.reserved_host_owner.expired()) {
                scope.check(m_input.reserved_host_bytes);
                scope.acquired(m_input.reserved_host_bytes);reservation=m_input.reserved_host_bytes;
            }
            surface_paint_host_memory().acquire(control_reserve_bytes,SurfacePaintHostMemoryKind::Scratch);controls=true;
            {
                std::lock_guard<std::mutex> lock(m_mutex);m_started=true;snapshot(scope);m_cv.notify_all();
            }
            for(;;) {
                Request request;size_t chosen=m_slots.size();
                {
                    std::unique_lock<std::mutex> lock(m_mutex);
                    for(auto& slot:m_slots)if(slot.state==State::Release||(m_closing&&slot.state==State::Ready)) {
                        slot.result=Result{};slot.state=State::Free;
                    }
                    snapshot(scope);
                    if(m_closing)break;
                    if(m_pending) {
                        for(size_t i=0;i<m_slots.size();++i)if(m_slots[i].state==State::Free){chosen=i;break;}
                        if(chosen!=m_slots.size()) {
                            request=std::move(*m_pending);m_pending.reset();m_busy=true;
                            m_active=request.cancelled;m_active_id=request.id;
                            auto& slot=m_slots[chosen];slot.state=State::Filling;slot.id=request.id;++slot.generation;
                        }
                    }
                    if(chosen==m_slots.size()){m_cv.wait(lock);continue;}
                }
                // Only this worker updates its quota. Releasing the final foreign
                // owner restores capacity before the next query, without raising
                // any private limit tightened by the production pressure checks.
                if(reservation && m_input.reserved_host_owner.expired()) {
                    scope.released(reservation);reservation=0;
                }
                execute(request,m_slots[chosen].result,scope);
                try {if(m_input.publication_probe)m_input.publication_probe(m_input.binding.authority.get());}
                catch(...) {
                    std::lock_guard<std::mutex> lock(m_mutex);auto& result=m_slots[chosen].result;
                    if(request.diagnostic_now){result.timeline.outcome=PipelineOutcome::Failed;m_timelines.push(result.timeline);}
                    throw;
                }
                {
                    std::lock_guard<std::mutex> lock(m_mutex);auto& slot=m_slots[chosen];
                    m_busy=false;m_active.reset();m_active_id=0;
                    if(request.id!=m_latest||request.cancelled->load(std::memory_order_relaxed)||m_closing) {
                        if(request.diagnostic_now){slot.result.timeline.outcome=PipelineOutcome::Cancelled;m_timelines.push(slot.result.timeline);}
                        slot.result=Result{};slot.state=State::Free;
                    }else {
                        if(request.diagnostic_now){slot.result.timeline.publish_us=request.diagnostic_now()/1000u;
                            if(slot.result.complete)slot.result.timeline.outcome=PipelineOutcome::Published;
                            m_timelines.push(slot.result.timeline);}
                        slot.state=State::Ready;
                    }
                    snapshot(scope);m_cv.notify_all();
                }
            }
        }catch(const std::exception& error){std::lock_guard<std::mutex> lock(m_mutex);copy_reason(m_startup_error,error.what());fatal=true;}
        catch(...){std::lock_guard<std::mutex> lock(m_mutex);copy_reason(m_startup_error,"CPU Page session worker failure");fatal=true;}
        if(fatal) {
            std::unique_lock<std::mutex> lock(m_mutex);m_closing=true;m_busy=false;m_pending.reset();m_cv.notify_all();
            // A terminal worker must not invalidate a GUI reader's still-live lease.
            m_cv.wait(lock,[&]{return m_live_leases==0;});
        }
        // All paint-allocated payloads die on this worker in their original scope.
        m_whole_faces.clear();m_capacity_miss.reset();m_graph.reset();for(auto& slot:m_slots)slot.result=Result{};
        if(reservation)scope.released(reservation);
        if(controls)surface_paint_host_memory().release(control_reserve_bytes,SurfacePaintHostMemoryKind::Scratch);
        {
            std::lock_guard<std::mutex> lock(m_mutex);snapshot(scope);m_busy=false;m_pending.reset();
            m_metrics.session_closed=true;m_metrics.session_valid=!fatal&&scope.valid&&scope.used_bytes==0;m_cv.notify_all();
        }
    }
    Input m_input;std::thread m_worker;mutable std::mutex m_mutex;std::condition_variable m_cv;
    TimelineRing<WorkerTimeline,16> m_timelines;
    std::array<Slot,2> m_slots;std::optional<Request> m_pending;
    SplitTrail m_seed_trail{};std::optional<Key> m_selection_seed; // guarded by m_mutex, belongs only to m_latest
    std::shared_ptr<std::atomic<bool>> m_active;uint64_t m_active_id=0,m_next=0,m_latest=0,m_live_leases=0;
    bool m_started=false,m_closing=false,m_busy=false;Metrics m_metrics;std::array<char,512> m_startup_error{};
    std::optional<CapacityMiss> m_capacity_miss; // Bounded exact intervals of proven component members.
    uint64_t m_capacity_memo_hits=0,m_fallback_workspace_reuses=0;
    direct::WholeFaceIndex m_whole_faces;
    std::unique_ptr<RegionGraph> m_graph;uint64_t m_cache_builds=0,m_cache_queries=0,m_fallbacks=0;std::array<char,512> m_fallback_reason{};
};
static_assert(RegionSession::control_reserve_bytes>=2u*(65536u+32u)+65536u+sizeof(RegionSession)+4096u+pipeline_gui_control_bytes,
              "session control reserve must cover both foreign history captures and bounded source/control objects");
} // namespace Slic3r::GUI::PageFill::cpu_sparse
