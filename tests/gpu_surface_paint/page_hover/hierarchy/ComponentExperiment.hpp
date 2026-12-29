#pragma once
#include "ComponentSourceExport.hpp"
// Test-only synchronous native query. No selector or paint publication.
struct ComponentExperiment {
    using Key=std::array<uint32_t,4>;
    static constexpr uint32_t member_cap=262144,frontier_cap=65536,boundary_cap=131072;
    static constexpr uint32_t member_offset=32,frontier_offset=member_offset+4*member_cap;
    static constexpr uint32_t boundary_offset=frontier_offset+4*frontier_cap;
    static constexpr uint32_t visited_offset=boundary_offset+8*boundary_cap;
    static constexpr uint32_t arena_words=visited_offset+262144;
    struct Cache {std::optional<CacheArena::Allocation> storage;uint64_t age=0;};
    BlockExperiment core;
    ComponentDirectory directory;
    CacheArena cache_arena;
    std::array<GLuint,5> programs{};
    std::vector<Cache> caches;
    std::vector<Key> pending;
    std::array<uint32_t,8> header{};
    uint32_t deadline_ms=60000;
    uint64_t dispatches=0,builds=0,refinements=0,cache_hits=0,cache_evictions=0,cache_age=0;
    uint64_t cache_refreshes=0,cache_cold_misses=0,cache_evicted_misses=0,cache_unvisited_probes=0,cache_missing_probes=0;
    uint64_t probe_expanded_rows=0,probe_unvisited_rows=0,probe_missing_rows=0,cold_builds=0,rebuilds=0;
    std::array<double,6> stage_ms{};
    uint64_t fine_nodes=0,fine_edges=0,zero_claim_builds=0,max_seed_batch=0;
    bool cost_timing=false;
    uint64_t cost_dispatch_calls=0,cost_wait_calls=0,cost_read_calls=0,cost_read_bytes=0;
    double cost_dispatch_wall_ms=0,cost_wait_wall_ms=0,cost_read_wall_ms=0;
    struct StageTimer {
        double& total;Clock::time_point start=Clock::now();
        explicit StageTimer(double& sum):total(sum){}
        ~StageTimer(){total+=std::chrono::duration<double,std::milli>(Clock::now()-start).count();}
    };
    double wall_ms=0,preparation_ms=0;
    bool complete=false;
    std::string stop;
    Clock::time_point began;
    explicit ComponentExperiment(const std::string& shaders,uint32_t facets,uint32_t deadline,Clock::time_point start,uint32_t budget_mib=32)
        :core(shaders,budget_mib,256),directory(facets),cache_arena(cache_alignment()),caches(CacheArena::max_entries),deadline_ms(deadline),began(start) {
        try {
            const char* names[]={"component_labels.cs","component_claim.cs","component_port_pack.cs",
                "component_cache_probe.cs","component_contacts.cs"};
            for(size_t i=0;i<programs.size();++i)programs[i]=program({{GL_COMPUTE_SHADER,read(shaders+"/"+names[i])}});
            pending.reserve(frontier_cap);pending.push_back({1141818,0,0,0});
        }catch(...){for(auto p:programs)if(p)glDeleteProgram(p);throw;}
    }
    ~ComponentExperiment(){for(auto p:programs)if(p)glDeleteProgram(p);}
    static uint64_t cache_alignment() {
        GLint alignment=0;glGetIntegerv(GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT,&alignment);
        if(alignment<=0||surface_paint_select_host_memory_budget(surface_paint_query_host_memory(),0).headroom_bytes<4u*1024u*1024u)
            throw std::runtime_error("component cache capability/host admission");
        return uint64_t(alignment);
    }
    void check()const {
        if(Clock::now()-began>=std::chrono::milliseconds(deadline_ms))throw std::runtime_error("component diagnostic deadline");
    }
    void wait() {
        // A deadline stops new work; queued work still drains before ownership credit.
        std::optional<StageTimer> timing;
        if(cost_timing)timing.emplace(cost_wait_wall_ms);
        GLsync fence=glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE,0);
        if(!fence)throw std::runtime_error("component fence allocation");
        if(cost_timing)++cost_wait_calls;
        glFlush();
        for(;;) {
            const auto status=glClientWaitSync(fence,GL_SYNC_FLUSH_COMMANDS_BIT,1000000);
            if(status==GL_WAIT_FAILED){glDeleteSync(fence);throw std::runtime_error("component fence wait");}
            if(status!=GL_TIMEOUT_EXPIRED)break;
        }
        glDeleteSync(fence);
        if(glGetError()!=GL_NO_ERROR)throw std::runtime_error("component GL error");
        check();
    }
    void dispatch(GLuint p,uint32_t groups) {
        check();
        std::optional<StageTimer> timing;
        if(cost_timing)timing.emplace(cost_dispatch_wall_ms);
        glUseProgram(p);glDispatchCompute(std::max(1u,groups),1,1);++dispatches;
        if(cost_timing)++cost_dispatch_calls;
        glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT|GL_BUFFER_UPDATE_BARRIER_BIT);
    }
    void read_words(GLuint buffer,uint32_t offset,uint32_t count,uint32_t* output) {
        std::optional<StageTimer> timing;
        if(cost_timing)timing.emplace(cost_read_wall_ms);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffer);
        if(cost_timing){++cost_read_calls;cost_read_bytes+=uint64_t(count)*4u;}
        glGetBufferSubData(GL_SHADER_STORAGE_BUFFER,GLintptr(offset)*4,GLsizeiptr(count)*4,output);
        if(glGetError()!=GL_NO_ERROR)throw std::runtime_error("component readback");
    }
    void clear(GLuint buffer) {
        glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffer);const uint32_t zero=0;
        glClearBufferData(GL_SHADER_STORAGE_BUFFER,GL_R32UI,GL_RED_INTEGER,GL_UNSIGNED_INT,&zero);
    }
    void read_header(){read_words(core.component_buffers[0],0,uint32_t(header.size()),header.data());}
    std::array<uint32_t,8> require_control(uint32_t seeds) {
        std::array<uint32_t,8> control{};read_words(core.buffers[4],0,8,control.data());
        if(!control[0]||control[1]||control[4]!=seeds)
            throw std::runtime_error("component local control error "+std::to_string(control[1]));
        return control;
    }
    void request_uniforms(GLuint p,uint32_t nodes,uint32_t seeds,const ComponentDirectory::Entry& range) {
        glUseProgram(p);
        uu(p,"node_count",nodes);uu(p,"seed_count",seeds);uu(p,"material",4);uu(p,"mode",0);
        uu(p,"clip_active",0);uu(p,"source_clip_tag",0);uu(p,"request_clip_tag",0);
        uu(p,"source_identity",1);uu(p,"request_source_identity",1);
        uu(p,"range_begin",range.begin);uu(p,"range_count",range.count);
        uu(p,"visited_word_offset",visited_offset+range.visited_offset);uu(p,"visited_word_count",range.visited_words);
    }
    void source_uniforms(GLuint p,const GpuPaintMeshResources& r,const ComponentDirectory::Entry& range) {
        glUseProgram(p);
        const std::array<GLuint,5> textures={r.root_display_texture,r.compact_mixed_root_texture,
            r.compact_mixed_group_texture,r.compact_mixed_group_tail_texture?r.compact_mixed_group_tail_texture:r.compact_mixed_group_texture,core.canonical_texture};
        const char* names[]={"labels","mixed_roots","group_head","group_tail","canonical"};
        for(GLuint i=0;i<textures.size();++i){glActiveTexture(GL_TEXTURE0+i);glBindTexture(GL_TEXTURE_BUFFER,textures[i]);ui(p,names[i],GLint(i));}
        uu(p,"mixed_count",uint32_t(r.compact_mixed_roots_uploaded_bytes/8));
        uu(p,"group_count",uint32_t(r.compact_mixed_uploaded_bytes/16));
        uu(p,"split_words",uint32_t(r.compact_mixed_group_split_bytes/4));
        uu(p,"root_begin",range.begin);uu(p,"root_count",range.count);
    }
    void admission(const GpuPaintMeshResources& r,uint64_t bytes) {
        check();GLint64 limit=0;glGetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE,&limit);
        const auto host=surface_paint_select_host_memory_budget(surface_paint_query_host_memory(),0);
        if(bytes>uint64_t(limit)||host.headroom_bytes<4u*1024u*1024u||
            !gpu_paint_persistent_hierarchy_admit_peak_residency(core.source.borrowed_bytes,core.budget.live_bytes()+bytes,
                r.paged_store_residency->staged_budget_bytes(),core.admitted_peak))
            throw std::runtime_error("component allocation admission");
    }
    uint64_t allocate(const GpuPaintMeshResources& r,GLuint& buffer,uint64_t bytes) {
        admission(r,bytes);const auto lease=core.budget.reserve(bytes);
        glGenBuffers(1,&buffer);glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffer);
        glBufferData(GL_SHADER_STORAGE_BUFFER,GLsizeiptr(bytes),nullptr,GL_DYNAMIC_DRAW);
        if(glGetError()!=GL_NO_ERROR)throw std::runtime_error("component allocation failed");
        return lease;
    }
    void prepare(const GpuPaintMeshResources& r,bool candidate_buffers=true) {
        check();core.source.capture(r);check();
        core.canonical_probe->diagnostic_timing=true;
        core.canonical_probe->diagnostic_session_began=began;
        core.canonical_probe->diagnostic_deadline_ms=deadline_ms;
        core.canonical_lease=core.budget.reserve(r.compact_mixed_uploaded_bytes/2u+16u);
        for(;;) {
            check();if(core.canonical_probe->step(r,1))break;
            check();std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        check();core.allocate(r);
        if(candidate_buffers) {
            allocate(r,core.component_buffers[0],uint64_t(arena_words)*4);clear(core.component_buffers[0]);
            allocate(r,core.component_buffers[1],CacheArena::capacity_bytes);
        }
    }
    Cache* cached(uint32_t entry) {
        auto& item=caches.at(entry);return item.storage?&item:nullptr;
    }
    void evict(Cache& c,bool refresh=false) {
        // All uses/copies have completed at the last explicit wait().
        if(!c.storage)throw std::runtime_error("component cache eviction ticket");
        cache_arena.release(*c.storage);c={};
        if(refresh)++cache_refreshes;else ++cache_evictions;
    }
    void cache_ports(const GpuPaintMeshResources& r,uint32_t entry,uint32_t nodes,uint32_t seeds) {
        StageTimer timing(stage_ms[4]);
        const auto range=directory.at(entry);const auto p=programs[2];
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER,7,core.buffers[1]);
        request_uniforms(p,nodes,seeds,range);uu(p,"port_capacity",nodes);dispatch(p,1);wait();require_control(seeds);
        std::array<uint32_t,8> packed{};read_words(core.buffers[1],0,8,packed.data());
        if(packed[0]!=2||packed[1]!=range.begin||packed[2]!=range.count||packed[3]!=nodes||packed[4]>nodes||packed[7]!=1)
            throw std::runtime_error("component port cache header");
        const uint64_t bytes=32u+uint64_t(packed[4])*20u;
        if(auto* old=cached(entry))evict(*old,true);
        for(;;) {
            if(auto allocation=cache_arena.try_allocate(bytes)) {
                auto& slot=caches.at(entry);slot.storage=*allocation;slot.age=++cache_age;
                glBindBuffer(GL_COPY_READ_BUFFER,core.buffers[1]);glBindBuffer(GL_COPY_WRITE_BUFFER,core.component_buffers[1]);
                check();glCopyBufferSubData(GL_COPY_READ_BUFFER,GL_COPY_WRITE_BUFFER,0,GLintptr(allocation->offset),GLsizeiptr(bytes));wait();
                return;
            }
            Cache* oldest=nullptr;for(auto& c:caches)if(c.storage&&(!oldest||c.age<oldest->age))oldest=&c;
            if(!oldest)throw std::runtime_error("component cache capacity");evict(*oldest);
        }
    }
    void seeds_upload(const std::vector<Key>& seeds) {
        if(seeds.empty()||seeds.size()>32768)throw std::runtime_error("component seed capacity");
        glBindBuffer(GL_SHADER_STORAGE_BUFFER,core.buffers[2]);
        glBufferSubData(GL_SHADER_STORAGE_BUFFER,0,GLsizeiptr(seeds.size()*sizeof(Key)),seeds.data());
    }
    bool probe(uint32_t entry,const std::vector<Key>& seeds) {
        StageTimer timing(stage_ms[1]);
        auto* cache=cached(entry);if(!cache){
            if(directory.at(entry).nodes)++cache_evicted_misses;else ++cache_cold_misses;
            return false;
        }
        const auto range=directory.at(entry);if(!range.visited_words)throw std::runtime_error("component cache unbound");
        seeds_upload(seeds);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER,1,core.component_buffers[0]);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER,2,core.buffers[2]);glBindBufferBase(GL_SHADER_STORAGE_BUFFER,4,core.buffers[4]);
        glBindBufferRange(GL_SHADER_STORAGE_BUFFER,7,core.component_buffers[1],GLintptr(cache->storage->offset),GLsizeiptr(cache->storage->bytes));
        request_uniforms(programs[3],range.nodes,uint32_t(seeds.size()),range);dispatch(programs[3],1);wait();const auto control=require_control(uint32_t(seeds.size()));
        if(control[6]>seeds.size()||control[7]>seeds.size()-control[6])throw std::runtime_error("component cache probe counters");
        probe_unvisited_rows+=control[6];probe_missing_rows+=control[7];probe_expanded_rows+=seeds.size()-control[6]-control[7];
        if(control[6])++cache_unvisited_probes;if(control[7])++cache_missing_probes;
        if(control[6]||control[7])return false;
        cache->age=++cache_age;++cache_hits;return true;
    }
    bool fine(const GpuPaintMeshResources& r,const TriangleMesh& mesh,const SurfacePaintFacetTopology& topology,uint32_t entry) {
        StageTimer timing(stage_ms[0]);
        const auto range=directory.at(entry);
        SurfacePaintHostVector<std::array<uint32_t,8>> records;
        try {records=core.source.topology(mesh,BorrowedFacetNeighbors(topology),range.begin,range.count);}
        catch(const std::runtime_error&) {
            if(range.count==1)throw;
            directory.split(entry);++refinements;return false;
        }
        check();glBindBuffer(GL_SHADER_STORAGE_BUFFER,core.buffers[7]);
        glBufferSubData(GL_SHADER_STORAGE_BUFFER,0,GLsizeiptr(records.size()*32),records.data());clear(core.buffers[5]);
        for(GLuint i=0;i<8;++i)glBindBufferBase(GL_SHADER_STORAGE_BUFFER,i,core.buffers[i]);
        source_uniforms(core.source_program,r,range);uu(core.source_program,"node_capacity",core.node_capacity);uu(core.source_program,"edge_capacity",core.edge_capacity);
        for(uint32_t phase=0;phase<4;++phase) {
            glUseProgram(core.source_program);uu(core.source_program,"phase",phase);
            dispatch(core.source_program,phase==1?1:((phase==3?core.node_capacity:range.count)+63)/64);
        }
        wait();++builds;if(range.nodes)++rebuilds;else ++cold_builds;
        std::array<uint32_t,4> status{};read_words(core.buffers[5],0,4,status.data());
        if(status[2]) {
            if((status[2]&~(8u|32u))==0u&&range.count>1){directory.split(entry);++refinements;return false;}
            throw std::runtime_error("component fine source error "+std::to_string(status[2])+" at "+std::to_string(range.begin));
        }
        fine_nodes+=status[0];fine_edges+=status[1];
        directory.bind_nodes(entry,status[0]);return true;
    }
    void expand(const GpuPaintMeshResources& r,uint32_t entry,const std::vector<Key>& seeds) {
        const auto range=directory.at(entry);const auto count=uint32_t(seeds.size());
        const auto prior_groups=header[4];
        {
        StageTimer timing(stage_ms[2]);
        seeds_upload(seeds);std::array<uint32_t,4> source{};read_words(core.buffers[5],0,4,source.data());
        request_uniforms(programs[0],range.nodes,count,range);uu(programs[0],"edge_count",source[1]);dispatch(programs[0],1);wait();require_control(count);
        }
        {
        StageTimer timing(stage_ms[3]);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER,1,core.component_buffers[0]);
        const auto claim=programs[1];glUseProgram(claim);uu(claim,"node_count",range.nodes);uu(claim,"seed_count",count);
        uu(claim,"member_word_offset",member_offset);uu(claim,"member_capacity",member_cap);
        uu(claim,"visited_word_offset",visited_offset+range.visited_offset);uu(claim,"visited_word_count",range.visited_words);
        uu(claim,"phase",0);dispatch(claim,1);uu(claim,"phase",1);dispatch(claim,(range.nodes+63)/64);
        const auto contacts=programs[4];source_uniforms(contacts,r,range);
        uu(contacts,"node_count",range.nodes);uu(contacts,"seed_count",count);uu(contacts,"material",4);
        uu(contacts,"clip_active",0);uu(contacts,"request_mode",0);uu(contacts,"work_capacity",200000);
        uu(contacts,"frontier_word_offset",frontier_offset);uu(contacts,"frontier_capacity",frontier_cap);
        uu(contacts,"boundary_word_offset",boundary_offset);uu(contacts,"boundary_capacity",boundary_cap);
        dispatch(contacts,(range.nodes+63)/64);wait();require_control(count);read_header();
        if(header[1]||header[0]>member_cap||header[2]>frontier_cap||header[3]>boundary_cap)
            throw std::runtime_error("component global error "+std::to_string(header[1]));
        if(header[2]>frontier_cap-pending.size())throw std::runtime_error("component pending capacity");
        const auto old=pending.size();pending.resize(old+header[2]);
        if(header[2])read_words(core.component_buffers[0],frontier_offset,header[2]*4,pending[old].data());
        const uint32_t zero=0;glBindBuffer(GL_SHADER_STORAGE_BUFFER,core.component_buffers[0]);glBufferSubData(GL_SHADER_STORAGE_BUFFER,8,4,&zero);
        if(header[4]==prior_groups)++zero_claim_builds;
        }
        cache_ports(r,entry,range.nodes,count);
    }
    void run(const GpuPaintMeshResources& r,const TriangleMesh& mesh,const SurfacePaintFacetTopology& topology) {
        preparation_ms=std::chrono::duration<double,std::milli>(Clock::now()-began).count();
        try {
            if(!collect_retired_blocks())throw std::runtime_error("component previous allocations still retiring");
            prepare(r);
            while(!pending.empty()) {
                check();core.source.bind(r,mesh,BorrowedFacetNeighbors(topology));
                const auto id=directory.locate(pending.back()[0]);const auto range=directory.at(id);
                std::vector<Key> seeds;seeds.reserve(std::min(size_t(32768),pending.size()));
                {
                StageTimer timing(stage_ms[5]);
                for(size_t i=0;i<pending.size();) {
                    const auto& key=pending[i];
                    if(key[0]>=range.begin&&key[0]-range.begin<range.count&&seeds.size()<32768) {
                        seeds.push_back(key);pending[i]=pending.back();pending.pop_back();
                    }else ++i;
                }
                std::sort(seeds.begin(),seeds.end());seeds.erase(std::unique(seeds.begin(),seeds.end()),seeds.end());
                max_seed_batch=std::max(max_seed_batch,uint64_t(seeds.size()));
                }
                if(probe(id,seeds))continue;
                if(!fine(r,mesh,topology,id)) {
                    if(seeds.size()>frontier_cap-pending.size())throw std::runtime_error("component refinement pending capacity");
                    pending.insert(pending.end(),seeds.begin(),seeds.end());continue;
                }
                expand(r,id,seeds);
            }
            check();core.source.capture(r);read_header();
            complete=header[0]>0&&header[1]==0&&header[2]==0;
            if(!complete)throw std::runtime_error("component incomplete closure");
        }catch(const std::exception& e){stop=e.what();complete=false;}
        wall_ms=std::chrono::duration<double,std::milli>(Clock::now()-began).count();
    }
    void export_buffer(GLuint buffer,uint64_t byte_offset,uint64_t bytes,const std::filesystem::path& path,bool append=false) {
        export_component_buffer(buffer,byte_offset,bytes,path,append);
    }
    void export_source(const GpuPaintMeshResources& r,const SurfacePaintFacetTopology& topology,const std::filesystem::path& artifacts,uint64_t annotation_token) {
        export_component_source(core.source,r,topology,artifacts,annotation_token);
    }
    nlohmann::json observation()const {
        return {{"complete",complete},{"errors",header[1]},{"stop_reason",stop},{"budget_bytes",core.budget.limit_bytes()},
            {"seed",{1141818,0,0,0}},{"material",4},{"mode","same_color"},{"clip","inactive"},
            {"owned_live_bytes",core.budget.live_bytes()},{"owned_peak_bytes",core.budget.peak_bytes()},
            {"query_wall_ms",wall_ms},{"cold_target_ms",3000},{"cold_target_met",complete&&wall_ms<=3000},
            {"preparation_wall_ms",preparation_ms},{"canonical_dispatches",core.canonical_probe->rounds},
            {"canonical_gpu_ms",double(core.canonical_probe->diagnostic_gpu_ns)/1e6},
            {"members",header[0]},{"boundaries",header[3]},{"claimed_groups",header[4]},
            {"pending_keys",pending.size()},{"demanded_ranges",directory.size()},{"fine_builds",builds},
            {"refinements",refinements},{"cache_hits",cache_hits},{"cache_evictions",cache_evictions},{"cache_bytes",cache_arena.live_bytes()},
            {"cache_refreshes",cache_refreshes},{"cache_reserved_bytes",cache_arena.reserved_bytes()},
            {"cache_live_entries",cache_arena.live_entries()},{"cache_arena_bytes",CacheArena::capacity_bytes},
            {"cache_cold_misses",cache_cold_misses},{"cache_evicted_misses",cache_evicted_misses},
            {"cache_unvisited_probes",cache_unvisited_probes},{"cache_missing_probes",cache_missing_probes},
            {"probe_expanded_seed_rows",probe_expanded_rows},{"probe_unvisited_seed_rows",probe_unvisited_rows},{"probe_missing_seed_rows",probe_missing_rows},
            {"cold_builds",cold_builds},{"rebuilds",rebuilds},{"fine_nodes",fine_nodes},{"fine_edges",fine_edges},
            {"zero_claim_builds",zero_claim_builds},{"max_seed_batch",max_seed_batch},
            {"stage_wall_ms",{{"fine",stage_ms[0]},{"probe",stage_ms[1]},{"labels",stage_ms[2]},
                {"claim_contacts",stage_ms[3]},{"cache_pack_copy",stage_ms[4]},{"pending_grouping",stage_ms[5]}}},
            {"dispatches",dispatches},{"weighted_forest_dispatches",0},{"cpu_selector_prepared",false},
            {"cpu_leaf_graph_prepared",false},{"gui_outline_tested",false}};
    }
};
