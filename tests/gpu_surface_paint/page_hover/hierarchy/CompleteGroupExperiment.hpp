#pragma once
// Synchronous test-only complete-group cache; no publication or CPU selector.
struct CompleteGroupExperiment {
    using Key=ComponentExperiment::Key;
    static constexpr uint32_t member_cap=ComponentExperiment::member_cap,frontier_cap=ComponentExperiment::frontier_cap,boundary_cap=ComponentExperiment::boundary_cap;
    static constexpr uint32_t member_offset=ComponentExperiment::member_offset,frontier_offset=ComponentExperiment::frontier_offset,boundary_offset=ComponentExperiment::boundary_offset,visited_offset=ComponentExperiment::visited_offset,arena_words=ComponentExperiment::arena_words;
    struct Entry {std::optional<CacheArena::Allocation> storage;uint32_t nodes=0;};
    struct Task {uint32_t id;std::vector<Key> seeds;bool hit;};
    using StageTimer=ComponentExperiment::StageTimer;
    enum CostStage {ColdPrepare,Labels,Census,CachePack,ReplayPrepare,ReplayExecuteWait,
        ReplayReadback,Frontier,PendingGrouping,RequestChecks,FinalValidation,CostStageCount};
    ComponentExperiment work;
    BlockExperiment& core;
    std::unique_ptr<CacheArena> arena;
    std::vector<Entry> entries;
    std::vector<Key> pending;
    std::array<uint32_t,8> header{};
    GLuint census=0,pack=0,replay=0;
    uint64_t alignment=0,pool_bytes=0,cold_builds=0,cache_replays=0,new_group_reuses=0,batches=0,refinements=0;
    uint64_t seed_rows=0,max_batch=0;
    std::array<double,CostStageCount> cost_stage_ms{};
    uint64_t stat_read_calls=0,stat_read_bytes=0;
    bool prepared=false,complete=false,task_mask_statistics=false;
    std::string stop;
    double wall_ms=0,preparation_ms=0;
    explicit CompleteGroupExperiment(const std::string& shaders,uint32_t facets,uint32_t deadline,Clock::time_point start,uint32_t budget_mib=32)
        :work(shaders,facets,deadline,start,budget_mib),core(work.core),entries(CacheArena::max_entries) {
        try {
            work.cost_timing=true;
            census=program({{GL_COMPUTE_SHADER,read(shaders+"/complete_group_census.cs")}});
            pack=program({{GL_COMPUTE_SHADER,read(shaders+"/complete_group_pack.cs")}});
            replay=program({{GL_COMPUTE_SHADER,read(shaders+"/complete_group_replay.cs")}});
            pending.reserve(frontier_cap);pending.push_back({1141818,0,0,0});
        }catch(...){if(census)glDeleteProgram(census);if(pack)glDeleteProgram(pack);if(replay)glDeleteProgram(replay);throw;}
    }
    ~CompleteGroupExperiment(){if(census)glDeleteProgram(census);if(pack)glDeleteProgram(pack);if(replay)glDeleteProgram(replay);}
    void prepare(const GpuPaintMeshResources& r) {
        if(prepared)throw std::runtime_error("complete group already prepared");
        if(!collect_retired_blocks())throw std::runtime_error("complete group prior allocations still retiring");
        // This isolated diagnostic has no previous result owner; prior test buffers must retire above.
        work.prepare(r,false);
        alignment=std::lcm(uint64_t(4),work.cache_alignment());
        work.allocate(r,work.core.component_buffers[0],uint64_t(arena_words)*4u);
        work.clear(work.core.component_buffers[0]);
        work.allocate(r,work.core.component_buffers[2],uint64_t(CacheArena::max_entries)*32u);
        work.clear(work.core.component_buffers[2]);
        const auto live=work.core.budget.live_bytes(),limit=work.core.budget.limit_bytes();
        if(live>=limit)throw std::runtime_error("complete group no cache budget");
        pool_bytes=limit-live;
        arena=std::make_unique<CacheArena>(alignment,pool_bytes);
        work.allocate(r,work.core.component_buffers[1],pool_bytes);
        work.wait();prepared=true;
    }
    void source_uniforms(GLuint p,const GpuPaintMeshResources& r,const ComponentDirectory::Entry& range,uint32_t nodes) {
        work.source_uniforms(p,r,range);
        uu(p,"node_count",nodes);uu(p,"seed_count",0);uu(p,"material",4);uu(p,"clip_active",0);
        uu(p,"request_mode",0);uu(p,"work_capacity",200000);uu(p,"source_identity",1);uu(p,"request_source_identity",1);
        uu(p,"source_clip_tag",0);uu(p,"request_clip_tag",0);
    }
    bool build(const GpuPaintMeshResources& r,const TriangleMesh& mesh,const SurfacePaintFacetTopology& topology,uint32_t id) {
        if(!work.fine(r,mesh,topology,id)){++refinements;return false;}
        const auto range=work.directory.at(id);
        std::array<uint32_t,4> graph{};
        {
            StageTimer timing(cost_stage_ms[Labels]);
            work.read_words(work.core.buffers[5],0,4,graph.data());
            work.request_uniforms(work.programs[0],graph[0],0,range);uu(work.programs[0],"edge_count",graph[1]);
            work.dispatch(work.programs[0],1);work.wait();work.require_control(0);
        }
        std::array<uint32_t,32> count{};
        {
            StageTimer timing(cost_stage_ms[Census]);
            work.clear(work.core.buffers[8]);glBindBufferBase(GL_SHADER_STORAGE_BUFFER,1,work.core.buffers[8]);
            source_uniforms(census,r,range,graph[0]);uu(census,"frontier_capacity",1048576);uu(census,"boundary_capacity",1048576);
            work.dispatch(census,(graph[0]+63u)/64u);work.wait();
            work.read_words(work.core.buffers[8],0,uint32_t(count.size()),count.data());
            if(count[1])throw std::runtime_error("complete group census error "+std::to_string(count[1]));
        }
        StageTimer timing(cost_stage_ms[CachePack]);
        const auto layout=complete_group::complete_group_layout({graph[0],count[4],count[0],count[2],count[3]},alignment);
        const auto ticket=arena->try_allocate(layout.raw_bytes);
        if(!ticket)throw std::runtime_error("complete group cache capacity refused");
        entries.at(id).storage=*ticket;entries[id].nodes=graph[0];
        glBindBufferRange(GL_SHADER_STORAGE_BUFFER,2,work.core.component_buffers[1],GLintptr(ticket->offset),GLsizeiptr(ticket->bytes));
        source_uniforms(pack,r,range,graph[0]);
        for(uint32_t phase=0;phase<3;++phase){uu(pack,"phase",phase);work.dispatch(pack,phase==1?(graph[0]+63u)/64u:1u);}
        work.wait();
        std::array<uint32_t,24> packed{};work.read_words(work.core.component_buffers[1],uint32_t(ticket->offset/4),24,packed.data());
        if(packed[0]!=3||packed[1]!=range.begin||packed[2]!=range.count||packed[3]!=graph[0]||packed[4]!=count[4]||packed[5]!=count[0]||packed[6]!=count[2]||packed[7]!=count[3]||packed[16]!=layout.total_words||packed[17]!=1||packed[18])
            throw std::runtime_error("complete group pack incomplete");
        const std::array<uint32_t,8> row={range.begin,range.count,uint32_t(ticket->offset/4),uint32_t(layout.total_words),graph[0],visited_offset+range.visited_offset,range.visited_words,1};
        glBindBuffer(GL_SHADER_STORAGE_BUFFER,work.core.component_buffers[2]);
        glBufferSubData(GL_SHADER_STORAGE_BUFFER,GLintptr(id)*32,32,row.data());
        if(glGetError()!=GL_NO_ERROR)throw std::runtime_error("complete group directory upload");
        ++cold_builds;return true;
    }
    void replay_batch(const std::vector<Task>& batch) {
        std::vector<Key> seeds;std::array<uint32_t,16*8> tasks{};
        {
            StageTimer timing(cost_stage_ms[ReplayPrepare]);
            seeds.reserve(32768);
            for(size_t i=0;i<batch.size();++i) {
                const auto& task=batch[i];const auto base=i*8;
                tasks[base]=task.id;tasks[base+1]=uint32_t(seeds.size());tasks[base+2]=uint32_t(task.seeds.size());tasks[base+3]=4;tasks[base+6]=1;
                seeds.insert(seeds.end(),task.seeds.begin(),task.seeds.end());
            }
            if(seeds.empty()||seeds.size()>32768||batch.empty()||batch.size()>16)throw std::runtime_error("complete group batch bounds");
            work.seeds_upload(seeds);
            glBindBuffer(GL_SHADER_STORAGE_BUFFER,work.core.buffers[9]);glBufferSubData(GL_SHADER_STORAGE_BUFFER,0,GLsizeiptr(batch.size()*32),tasks.data());
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER,0,work.core.buffers[9]);glBindBufferBase(GL_SHADER_STORAGE_BUFFER,1,work.core.component_buffers[0]);
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER,2,work.core.buffers[2]);glBindBufferBase(GL_SHADER_STORAGE_BUFFER,3,work.core.component_buffers[2]);
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER,4,work.core.buffers[4]);glBindBufferBase(GL_SHADER_STORAGE_BUFFER,7,work.core.component_buffers[1]);
            glUseProgram(replay);uu(replay,"task_count",uint32_t(batch.size()));uu(replay,"directory_count",uint32_t(work.directory.size()));
            uu(replay,"member_word_offset",member_offset);uu(replay,"member_capacity",member_cap);uu(replay,"frontier_word_offset",frontier_offset);uu(replay,"frontier_capacity",frontier_cap);
            uu(replay,"boundary_word_offset",boundary_offset);uu(replay,"boundary_capacity",boundary_cap);uu(replay,"visited_word_offset",visited_offset);uu(replay,"visited_word_count",262144);
        }
        {
            StageTimer timing(cost_stage_ms[ReplayExecuteWait]);
            for(uint32_t phase=0;phase<4;++phase){uu(replay,"phase",phase);work.dispatch(replay,phase==0||phase==2?uint32_t(batch.size()):1u);}
            work.wait();
        }
        {
            StageTimer timing(cost_stage_ms[ReplayReadback]);
            std::array<uint32_t,9> control{};work.read_words(work.core.buffers[4],0,9,control.data());
            if(control[0]!=2||control[1])throw std::runtime_error("complete group replay error "+std::to_string(control[1]));
            const uint32_t valid_task_mask=(1u<<uint32_t(batch.size()))-1u;
            if(control[8]&~valid_task_mask)throw std::runtime_error("complete group statistics mask range");
            for(size_t i=0;i<batch.size();++i)if(batch[i].hit) {
                const bool positive=(control[8]&(1u<<uint32_t(i)))!=0;
                bool legacy_positive=positive;
                if(!task_mask_statistics) {
                    std::array<uint32_t,5> meta{};
                    work.read_words(work.core.buffers[4],32u+uint32_t(i)*1056u,5,meta.data());
                    ++stat_read_calls;stat_read_bytes+=sizeof(meta);legacy_positive=meta[4]>0;
                }
                ++cache_replays;
                if(legacy_positive!=positive)throw std::runtime_error("complete group statistics mask mismatch");
                if(positive)++new_group_reuses;
            }
            work.read_header();header=work.header;
            if(header[1]||header[0]>member_cap||header[2]>frontier_cap||header[3]>boundary_cap||header[2]>frontier_cap-pending.size())throw std::runtime_error("complete group output capacity");
        }
        {
            StageTimer timing(cost_stage_ms[Frontier]);
            const auto old=pending.size();pending.resize(old+header[2]);
            if(header[2])work.read_words(work.core.component_buffers[0],frontier_offset,header[2]*4,pending[old].data());
            const uint32_t zero=0;glBindBuffer(GL_SHADER_STORAGE_BUFFER,work.core.component_buffers[0]);glBufferSubData(GL_SHADER_STORAGE_BUFFER,8,4,&zero);header[2]=0;
            ++batches;seed_rows+=seeds.size();max_batch=std::max(max_batch,uint64_t(batch.size()));
        }
    }
    void run(const GpuPaintMeshResources& r,const TriangleMesh& mesh,const SurfacePaintFacetTopology& topology) {
        preparation_ms=std::chrono::duration<double,std::milli>(Clock::now()-work.began).count();
        try {
            {
                StageTimer timing(cost_stage_ms[ColdPrepare]);
                if(!prepared)prepare(r);
            }
            while(!pending.empty()) {
                {
                    StageTimer timing(cost_stage_ms[RequestChecks]);
                    work.check();work.core.source.bind(r,mesh,BorrowedFacetNeighbors(topology));
                    if(surface_paint_select_host_memory_budget(surface_paint_query_host_memory(),0).headroom_bytes<32u*1024u*1024u)throw std::runtime_error("complete group host headroom");
                }
                std::vector<Task> batch;size_t total=0;
                while(!pending.empty()&&batch.size()<16&&total<32768) {
                    Task task{0,{},false};
                    {
                        StageTimer timing(cost_stage_ms[PendingGrouping]);
                        const auto id=work.directory.locate(pending.back()[0]);const auto range=work.directory.at(id);
                        if(std::any_of(batch.begin(),batch.end(),[&](const Task& t){return t.id==id;}))break;
                        task.id=id;task.hit=bool(entries.at(id).storage);
                        for(size_t i=0;i<pending.size()&&task.seeds.size()<32768-total;) {
                            if(pending[i][0]>=range.begin&&pending[i][0]-range.begin<range.count){task.seeds.push_back(pending[i]);pending[i]=pending.back();pending.pop_back();}else ++i;
                        }
                    }
                    if(!task.hit&&!build(r,mesh,topology,task.id)) {
                        StageTimer timing(cost_stage_ms[PendingGrouping]);
                        if(task.seeds.size()>frontier_cap-pending.size())throw std::runtime_error("complete group refinement queue capacity");
                        pending.insert(pending.end(),task.seeds.begin(),task.seeds.end());continue;
                    }
                    {
                        StageTimer timing(cost_stage_ms[PendingGrouping]);
                        std::sort(task.seeds.begin(),task.seeds.end());task.seeds.erase(std::unique(task.seeds.begin(),task.seeds.end()),task.seeds.end());
                        total+=task.seeds.size();batch.push_back(std::move(task));
                    }
                }
                if(batch.empty())throw std::runtime_error("complete group empty batch");
                replay_batch(batch);
            }
            {
                StageTimer timing(cost_stage_ms[FinalValidation]);
                work.check();work.core.source.bind(r,mesh,BorrowedFacetNeighbors(topology));work.read_header();header=work.header;
                complete=header[0]>0&&!header[1]&&!header[2];if(!complete)throw std::runtime_error("complete group incomplete closure");
            }
        }catch(const std::exception& e){stop=e.what();complete=false;}
        wall_ms=std::chrono::duration<double,std::milli>(Clock::now()-work.began).count();
    }
    void export_files(const std::filesystem::path& out) {
        if(!complete)throw std::runtime_error("cannot export incomplete complete-group result");
        work.export_buffer(work.core.component_buffers[0],uint64_t(member_offset)*4,uint64_t(header[0])*16,out/"members.bin");
        work.export_buffer(work.core.component_buffers[0],uint64_t(boundary_offset)*4,uint64_t(header[3])*32,out/"boundaries.bin");
    }
    void export_buffer(GLuint buffer,uint64_t byte_offset,uint64_t bytes,const std::filesystem::path& path,bool append=false) {
        work.export_buffer(buffer,byte_offset,bytes,path,append);
    }
    void export_source(const GpuPaintMeshResources& r,const SurfacePaintFacetTopology& topology,const std::filesystem::path& artifacts,uint64_t annotation_token) {
        work.export_source(r,topology,artifacts,annotation_token);
    }
    nlohmann::json cost_profile()const {
        double accounted_ms=preparation_ms+work.stage_ms[0];
        for(const auto ms:cost_stage_ms)accounted_ms+=ms;
        const auto& probe=*work.core.canonical_probe;
        nlohmann::json completed_probe_wall_ms=nullptr;
        if(probe.complete)completed_probe_wall_ms=probe.report.at("probe_wall_ms");
        return {{"schema","gpu_fill_complete_group_cost_v1"},
            {"stage_wall_ms",{{"pre_run",preparation_ms},{"cold_prepare",cost_stage_ms[ColdPrepare]},
                {"fine",work.stage_ms[0]},{"labels",cost_stage_ms[Labels]},{"census",cost_stage_ms[Census]},
                {"cache_pack",cost_stage_ms[CachePack]},{"replay_prepare",cost_stage_ms[ReplayPrepare]},
                {"replay_execute_wait",cost_stage_ms[ReplayExecuteWait]},{"replay_readback",cost_stage_ms[ReplayReadback]},
                {"frontier",cost_stage_ms[Frontier]},{"pending_grouping",cost_stage_ms[PendingGrouping]},
                {"request_checks",cost_stage_ms[RequestChecks]},{"final_validation",cost_stage_ms[FinalValidation]}}},
            {"unattributed_wall_ms",wall_ms-accounted_ms},
            {"api",{{"dispatch_calls",work.cost_dispatch_calls},{"dispatch_wall_ms",work.cost_dispatch_wall_ms},
                {"wait_calls",work.cost_wait_calls},{"wait_wall_ms",work.cost_wait_wall_ms},
                {"read_calls",work.cost_read_calls},{"read_bytes",work.cost_read_bytes},{"read_wall_ms",work.cost_read_wall_ms}}},
            {"canonical",{{"started",probe.started},{"complete",probe.complete},{"rounds",probe.rounds},
                {"gpu_interval_ms",double(probe.diagnostic_gpu_ns)/1e6},
                {"upload_wall_ms",probe.diagnostic_upload_ms},{"submit_wall_ms",probe.diagnostic_submit_ms},
                {"fence_api_wall_ms",probe.diagnostic_fence_ms},{"fence_elapsed_ms",probe.diagnostic_fence_elapsed_ms},
                {"readback_wall_ms",probe.diagnostic_readback_ms},{"completed_probe_wall_ms",completed_probe_wall_ms}}},
            {"fine_nodes",work.fine_nodes},{"fine_edges",work.fine_edges},
            {"stat_read_calls",stat_read_calls},{"stat_read_bytes",stat_read_bytes},{"gpu_timing_scope","canonical_only"}};
    }
    nlohmann::json metrics()const {
        return {{"engine","complete_groups"},{"stat_readback_mode",task_mask_statistics?"task_mask":"per_task"},
            {"complete",complete},{"errors",header[1]},{"stop_reason",stop},{"budget_bytes",work.core.budget.limit_bytes()},
            {"seed",{1141818,0,0,0}},{"material",4},{"mode","same_color"},{"clip","inactive"},
            {"owned_live_bytes",work.core.budget.live_bytes()},{"owned_peak_bytes",work.core.budget.peak_bytes()},
            {"members",header[0]},{"boundaries",header[3]},{"claimed_groups",header[4]},{"pending_keys",pending.size()},
            {"demanded_ranges",work.directory.size()},{"cold_builds",cold_builds},{"cache_replays",cache_replays},{"new_group_reuses",new_group_reuses},
            {"refinements",refinements},{"replay_batches",batches},{"max_batch",max_batch},{"seed_rows",seed_rows},
            {"cache_pool_bytes",pool_bytes},{"cache_reserved_bytes",arena?arena->reserved_bytes():0},{"cache_live_entries",arena?arena->live_entries():0},
            {"query_wall_ms",wall_ms},{"preparation_wall_ms",preparation_ms},
            {"canonical_dispatches",work.core.canonical_probe->rounds},{"fine_builds",work.builds},
            {"weighted_forest_dispatches",0},{"prior_results_absent",true},{"prior_retired_buffers_drained",prepared},
            {"cpu_selector_prepared",false},{"cpu_leaf_graph_prepared",false},{"gui_outline_tested",false},
            {"cost_profile",cost_profile()}};
    }
    nlohmann::json observation()const {return metrics();}
};
