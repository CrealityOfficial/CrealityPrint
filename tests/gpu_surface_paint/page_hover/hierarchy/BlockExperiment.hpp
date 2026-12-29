#pragma once
// Read-only construction probe. The query/outline path cannot publish this data.
struct RetiredBlockBuffers {
    std::array<GLuint,80> buffers{};
    GLsync fence=nullptr;
    uint64_t bytes=0;
};
std::vector<RetiredBlockBuffers> retired_block_buffers;
uint64_t block_collected_bytes=0,block_deleted_buffers=0;
bool collect_retired_blocks() {
    for(auto it=retired_block_buffers.begin();it!=retired_block_buffers.end();) {
        const auto status=glClientWaitSync(it->fence,GL_SYNC_FLUSH_COMMANDS_BIT,0);
        if(status==GL_WAIT_FAILED)throw std::runtime_error("block retirement fence failed");
        if(status==GL_TIMEOUT_EXPIRED){++it;continue;}
        glDeleteSync(it->fence);glDeleteBuffers(GLsizei(it->buffers.size()),it->buffers.data());
        for(auto name:it->buffers)if(name){if(glIsBuffer(name))throw std::runtime_error("block buffer deletion failed");++block_deleted_buffers;}
        block_collected_bytes+=it->bytes;
        it=retired_block_buffers.erase(it);
    }
    return retired_block_buffers.empty();
}
struct BlockExperiment {
    static constexpr uint32_t node_capacity=32768,edge_capacity=98304;
    BlockBudget budget;
    BlockRefinement refinement;
    BlockWindow window;
    BlockSource source;
    std::unique_ptr<HierarchyResidentProbe> canonical_probe;
    GLuint source_program=0,build_program=0,pack_program=0,canonical_texture=0;
    std::array<GLuint,10> buffers{};
    // Optional component controller storage shares this owner's budget/fence.
    // It is mutually exclusive with diagnostic snapshot/cache storage.
    std::array<GLuint,3> component_buffers{};
    std::array<GLuint,2> timers{};
    GLsync fence=nullptr;
    uint32_t block_roots=256,next_root=0,pending_root=0,pending_count=0;
    static constexpr uint32_t batch_capacity=16;
    uint32_t pending_blocks=0;
    std::array<std::pair<uint32_t,uint32_t>,batch_capacity> pending_ranges{};
    std::string pending_stop;
    uint64_t gpu_ns=0,raw_terminals=0;
    uint64_t lease=0,canonical_lease=0,blocks=0,leaves=0,terminals=0,links=0,serialized_bytes=0;
    uint64_t peak_block_bytes=0,admitted_peak=0;
    Clock::time_point began{},ended{};
    bool complete=false;
    bool budget_probe_requested=false;
    bool abort_after_canonical=false;
    nlohmann::json budget_report;
    std::string stop_reason;
    nlohmann::json construction_failures=nlohmann::json::array();
    BlockDiagnosticConfig diagnostic_config;
    BlockDiagnosticLedger diagnostic_ledger;
    BlockDiagnosticCache diagnostic_cache;
    static constexpr uint64_t diagnostic_slot_bytes=node_capacity*32u+24u;
    static constexpr uint64_t diagnostic_file_limit=64u*1024u*1024u;
    GLuint diagnostic_snapshots=0;
    uint64_t diagnostic_snapshot_lease=0,diagnostic_file_bytes=0;
    uint32_t diagnostic_slots=0;
    std::array<GLuint,batch_capacity*12> diagnostic_queries{};
    std::array<uint64_t,6> diagnostic_gpu_ns{};
    double diagnostic_upload_ms=0,diagnostic_submit_ms=0,diagnostic_fence_ms=0,diagnostic_readback_ms=0,diagnostic_export_ms=0,diagnostic_transfer_submit_ms=0;
    Clock::time_point diagnostic_fence_began{},diagnostic_deadline_stop{},diagnostic_copy_began{};
    double diagnostic_fence_elapsed_ms=0,diagnostic_copy_elapsed_ms=0;
    GLsync diagnostic_copy_fence=nullptr;
    bool diagnostic_finish_pending=false;
    std::string diagnostic_finish_reason;
    uint64_t diagnostic_expired_submission_checks=0,diagnostic_retained_copy_dispatches=0,diagnostic_retained_copies_blocked=0;
    bool diagnostic_may_submit() {
        if(!diagnostic_config.enabled)return true;
        const auto now=Clock::now();
        const auto elapsed=std::chrono::duration_cast<std::chrono::microseconds>(now-began).count();
        if(block_diagnostic_submission_allowed(uint64_t(elapsed),window.deadline_ms))return true;
        if(diagnostic_deadline_stop==Clock::time_point{})diagnostic_deadline_stop=now;
        ++diagnostic_expired_submission_checks;return false;
    }
    void configure_diagnostics(const BlockDiagnosticConfig& config) {
        if(began!=Clock::time_point{} || buffers[0])throw std::runtime_error("block diagnostics already started");
        if(!config.enabled)return;
        if(!window.end || !window.max_blocks || window.max_blocks>64 || window.deadline_ms>30000 ||
            budget.limit_bytes()!=32u*1024u*1024u || config.artifact_directory.empty())
            throw std::runtime_error("unsupported diagnostics require bounded window and artifact directory");
        uint32_t next=window.begin;
        if(config.final_ranges.size()>64)throw std::runtime_error("unsupported diagnostic final partition capacity");
        for(const auto& range:config.final_ranges) {
            if(range.first!=next || !range.second || range.second>block_roots || range.second>window.end-next)
                throw std::runtime_error("unsupported diagnostic final partition");
            next+=range.second;
        }
        if(!config.final_ranges.empty() && next!=window.end)throw std::runtime_error("incomplete diagnostic final partition");
        diagnostic_config=config;canonical_probe->diagnostic_timing=true;
    }
    uint32_t diagnostic_count_at(uint32_t begin)const {
        if(!diagnostic_config.final_ranges.empty()) {
            for(const auto& range:diagnostic_config.final_ranges)if(range.first==begin)return range.second;
            throw std::runtime_error("diagnostic final partition cursor mismatch");
        }
        return refinement.count_at(begin,window.end);
    }
    void diagnostic_stamp(uint32_t row,uint32_t phase,bool end) {
        if(diagnostic_config.enabled)glQueryCounter(diagnostic_queries[row*12+phase*2+(end?1:0)],GL_TIMESTAMP);
    }
    void diagnostic_export(GLuint buffer,uint64_t offset,uint64_t bytes,uint32_t artifact) {
        const auto start=Clock::now();
        const auto readback_before=diagnostic_readback_ms;
        if(bytes>diagnostic_file_limit-diagnostic_file_bytes)throw std::runtime_error("unsupported diagnostic artifact byte cap");
        const auto host=surface_paint_select_host_memory_budget(surface_paint_query_host_memory(),0);
        if(host.headroom_bytes<65536u)throw std::runtime_error("unsupported diagnostic artifact host headroom");
        const auto path=diagnostic_config.artifact_directory+"/attempt-"+std::to_string(artifact)+".packed";
        std::ofstream output(path,std::ios::binary|std::ios::trunc);
        if(!output)throw std::runtime_error("diagnostic artifact open failed");
        std::array<uint32_t,16384> chunk{};
        glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffer);
        for(uint64_t done=0;done<bytes;) {
            const auto count=std::min<uint64_t>(sizeof(chunk),bytes-done);
            const auto read_start=Clock::now();
            glGetBufferSubData(GL_SHADER_STORAGE_BUFFER,GLintptr(offset+done),GLsizeiptr(count),chunk.data());
            diagnostic_readback_ms+=std::chrono::duration<double,std::milli>(Clock::now()-read_start).count();
            if(glGetError()!=GL_NO_ERROR)throw std::runtime_error("diagnostic packed readback failed");
            output.write(reinterpret_cast<const char*>(chunk.data()),std::streamsize(count));
            if(!output)throw std::runtime_error("diagnostic artifact write failed");
            done+=count;
        }
        output.close();if(!output)throw std::runtime_error("diagnostic artifact close failed");
        diagnostic_file_bytes+=bytes;
        diagnostic_export_ms+=std::chrono::duration<double,std::milli>(Clock::now()-start).count()-(diagnostic_readback_ms-readback_before);
    }
    void diagnostic_complete_batch(const std::array<std::array<uint32_t,8>,batch_capacity>& statuses,const GpuPaintMeshResources& resource) {
        struct CopyBindings {
            GLint read=0,write=0;
            CopyBindings(){glGetIntegerv(GL_COPY_READ_BUFFER_BINDING,&read);glGetIntegerv(GL_COPY_WRITE_BUFFER_BINDING,&write);}
            ~CopyBindings(){glBindBuffer(GL_COPY_READ_BUFFER,GLuint(read));glBindBuffer(GL_COPY_WRITE_BUFFER,GLuint(write));}
        } copy_bindings;
        std::array<BlockAttempt,batch_capacity> rows{};
        if(pending_blocks>BlockDiagnosticLedger::capacity-diagnostic_ledger.size())throw std::runtime_error("unsupported diagnostic ledger full");
        for(uint32_t row=0;row<pending_blocks;++row) {
            auto& out=rows[row];out.begin=pending_ranges[row].first;out.count=pending_ranges[row].second;out.status=statuses[row];
            for(uint32_t phase=0;phase<6;++phase) {
                GLuint64 a=0,b=0;glGetQueryObjectui64v(diagnostic_queries[row*12+phase*2],GL_QUERY_RESULT,&a);
                glGetQueryObjectui64v(diagnostic_queries[row*12+phase*2+1],GL_QUERY_RESULT,&b);
                out.gpu_ns[phase]=b-a;diagnostic_gpu_ns[phase]+=b-a;
            }
        }
        // Record every submitted row even if packed readback/export later fails.
        const auto ledger_begin=diagnostic_ledger.size();
        diagnostic_ledger.complete_batch(rows.data(),pending_blocks,false);
        for(uint32_t row=0;row<pending_blocks;++row) {
            auto& out=rows[row];
            if(out.status[2])continue;
            const auto bytes=block_diagnostic_packed_bytes(out.status[0],out.status[1]);
            if(bytes!=out.status[6] || bytes>diagnostic_slot_bytes)throw std::runtime_error("diagnostic packed length invalid");
            std::array<uint32_t,6> header{};glBindBuffer(GL_SHADER_STORAGE_BUFFER,diagnostic_snapshots);
            glGetBufferSubData(GL_SHADER_STORAGE_BUFFER,GLintptr(row*diagnostic_slot_bytes),sizeof(header),header.data());
            if(glGetError()!=GL_NO_ERROR || header[0]!=1 || header[1]!=out.begin || header[2]!=out.count ||
                header[3]!=out.status[0] || header[4]!=out.status[1] || uint64_t(header[5])*4!=bytes)
                throw std::runtime_error("diagnostic packed header invalid");
            out.artifact=uint32_t(ledger_begin+row);
            diagnostic_export(diagnostic_snapshots,row*diagnostic_slot_bytes,bytes,out.artifact);
            diagnostic_ledger.mark_artifact(ledger_begin+row,out.artifact);
        }
        if(!diagnostic_config.retain_valid)return;
        uint32_t copied=0;
        for(uint32_t row=0;row<pending_blocks;++row) {
            const auto& out=rows[row];if(out.status[2])continue;
            if(!diagnostic_may_submit()){++diagnostic_retained_copies_blocked;break;}
            if(diagnostic_cache.size()==64 || diagnostic_cache.find(out.begin,out.count))throw std::runtime_error("unsupported diagnostic cache capacity/duplicate");
            const auto bytes=block_diagnostic_packed_bytes(out.status[0],out.status[1]);
            if(bytes>budget.limit_bytes()-budget.live_bytes() ||
                !gpu_paint_persistent_hierarchy_admit_peak_residency(source.borrowed_bytes,budget.live_bytes()+bytes,
                    resource.paged_store_residency->staged_budget_bytes(),admitted_peak))
                throw std::runtime_error("unsupported diagnostic retained summary budget");
            const auto candidate=budget.reserve(bytes);GLuint buffer=0;glGenBuffers(1,&buffer);
            // The cache owns the name before any operation that may fail.
            diagnostic_cache.remember(out.begin,out.count,buffer,bytes,candidate,out.artifact,out.status);
            const auto transfer_start=Clock::now();
            glBindBuffer(GL_COPY_WRITE_BUFFER,buffer);glBufferData(GL_COPY_WRITE_BUFFER,GLsizeiptr(bytes),nullptr,GL_DYNAMIC_DRAW);
            glBindBuffer(GL_COPY_READ_BUFFER,diagnostic_snapshots);
            glCopyBufferSubData(GL_COPY_READ_BUFFER,GL_COPY_WRITE_BUFFER,GLintptr(row*diagnostic_slot_bytes),0,GLsizeiptr(bytes));
            if(glGetError()!=GL_NO_ERROR)throw std::runtime_error("diagnostic retained summary copy failed");
            diagnostic_transfer_submit_ms+=std::chrono::duration<double,std::milli>(Clock::now()-transfer_start).count();
            diagnostic_ledger.mark_retained(ledger_begin+row);
            ++copied;++diagnostic_retained_copy_dispatches;
        }
        if(copied) {
            glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
            diagnostic_copy_fence=glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE,0);glFlush();diagnostic_copy_began=Clock::now();
            if(!diagnostic_copy_fence)throw std::runtime_error("diagnostic retained copy fence unavailable");
        }
    }
    bool finish(std::string reason={}) {
        if(diagnostic_copy_fence){diagnostic_finish_pending=true;diagnostic_finish_reason=std::move(reason);return false;}
        stop_reason=std::move(reason);ended=Clock::now();complete=true;return true;
    }
    explicit BlockExperiment(const std::string& directory,uint32_t mib,uint32_t roots)
        :budget(block_budget_limit(mib)),refinement(roots),block_roots(roots) {
        if(roots!=256&&roots!=1024&&roots!=4096)throw std::runtime_error("block root size");
        // Arm admits only after the previous queue has drained. One owner can
        // retire scratch plus one failed diagnostic allocation without allocating
        // host memory in its destructor.
        retired_block_buffers.reserve(4);
        try {
            canonical_probe=std::make_unique<HierarchyResidentProbe>(directory);
            source_program=program({{GL_COMPUTE_SHADER,read(directory+"/block_source.cs")}});
            auto builder=read(directory+"/block_build.cs");
            builder.insert(builder.find('\n')+1,"#define SOURCE_GRAPH\n");
            build_program=program({{GL_COMPUTE_SHADER,builder}});
            pack_program=program({{GL_COMPUTE_SHADER,read(directory+"/block_pack.cs")}});
        }catch(...){if(source_program)glDeleteProgram(source_program);if(build_program)glDeleteProgram(build_program);throw;}
    }
    ~BlockExperiment() {
        if(fence)glDeleteSync(fence);
        if(diagnostic_copy_fence)glDeleteSync(diagnostic_copy_fence);
        if(budget.live_bytes()) {
            // No allowance is reused until this queue is observed complete.
            RetiredBlockBuffers retired;
            std::copy(buffers.begin(),buffers.end(),retired.buffers.begin());
            if(canonical_probe){std::copy(canonical_probe->buffers.begin(),canonical_probe->buffers.end(),retired.buffers.begin()+10);canonical_probe->buffers={};}
            retired.buffers[13]=diagnostic_snapshots;
            for(size_t i=0;i<diagnostic_cache.size();++i)retired.buffers[14+i]=diagnostic_cache.at(i).buffer;
            for(size_t i=0;i<component_buffers.size();++i)if(component_buffers[i]) {
                if(retired.buffers[13+i])std::terminate();
                retired.buffers[13+i]=component_buffers[i];
            }
            retired.fence=glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE,0);retired.bytes=budget.live_bytes();
            retired_block_buffers.push_back(retired);
            glFlush();
        }
        if(canonical_texture)glDeleteTextures(1,&canonical_texture);
        if(source_program)glDeleteProgram(source_program);if(build_program)glDeleteProgram(build_program);
        if(pack_program)glDeleteProgram(pack_program);if(timers[0])glDeleteQueries(2,timers.data());
        if(diagnostic_queries[0])glDeleteQueries(GLsizei(diagnostic_queries.size()),diagnostic_queries.data());
    }
    void allocate(const GpuPaintMeshResources& r) {
        const std::array<uint64_t,10> sizes={node_capacity*32u,edge_capacity*16u,node_capacity*16u,
            node_capacity*4u,node_capacity*16u,32u,node_capacity*16u,block_roots*32u,node_capacity*32u+24u,batch_capacity*32u};
        uint64_t bytes=0;for(auto n:sizes)bytes+=n;
        const auto host=surface_paint_select_host_memory_budget(surface_paint_query_host_memory(),0);
        if(host.headroom_bytes<block_roots*32u+65536u+(diagnostic_config.enabled?1024u*1024u:0u) ||
            !gpu_paint_persistent_hierarchy_admit_peak_residency(source.borrowed_bytes,budget.live_bytes()+bytes,
                r.paged_store_residency->staged_budget_bytes(),admitted_peak))throw std::runtime_error("block total admission rejected");
        GLint64 limit=0;glGetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE,&limit);
        for(auto n:sizes)if(n>uint64_t(limit))throw std::runtime_error("block SSBO capability");
        lease=budget.reserve(bytes);glGenBuffers(GLsizei(buffers.size()),buffers.data());
        for(size_t i=0;i<buffers.size();++i){glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffers[i]);glBufferData(GL_SHADER_STORAGE_BUFFER,GLsizeiptr(sizes[i]),nullptr,GL_DYNAMIC_DRAW);}
        if(glGetError()!=GL_NO_ERROR)throw std::runtime_error("block scratch allocation failed");
        glGenTextures(1,&canonical_texture);glBindTexture(GL_TEXTURE_BUFFER,canonical_texture);
        glTexBuffer(GL_TEXTURE_BUFFER,GL_R32UI,canonical_probe->buffers[1]);
        glGenQueries(2,timers.data());
        if(diagnostic_config.enabled) {
            diagnostic_slots=block_diagnostic_batch_slots(budget.limit_bytes()-budget.live_bytes(),diagnostic_slot_bytes,
                diagnostic_config.retain_valid?diagnostic_slot_bytes:0,batch_capacity);
            if(!diagnostic_slots)throw std::runtime_error("unsupported diagnostic batch snapshot budget");
            const auto snapshot_bytes=diagnostic_slots*diagnostic_slot_bytes;
            if(snapshot_bytes>uint64_t(limit) || !gpu_paint_persistent_hierarchy_admit_peak_residency(source.borrowed_bytes,
                budget.live_bytes()+snapshot_bytes,r.paged_store_residency->staged_budget_bytes(),admitted_peak))
                throw std::runtime_error("unsupported diagnostic snapshot admission");
            diagnostic_snapshot_lease=budget.reserve(snapshot_bytes);
            glGenBuffers(1,&diagnostic_snapshots);glBindBuffer(GL_SHADER_STORAGE_BUFFER,diagnostic_snapshots);
            glBufferData(GL_SHADER_STORAGE_BUFFER,GLsizeiptr(snapshot_bytes),nullptr,GL_DYNAMIC_DRAW);
            glGenQueries(GLsizei(diagnostic_queries.size()),diagnostic_queries.data());
            if(glGetError()!=GL_NO_ERROR)throw std::runtime_error("diagnostic snapshot allocation failed");
        }
    }
    void configure_window(const BlockWindow& value) {
        if(began!=Clock::time_point{} || buffers[0])throw std::runtime_error("block window already started");
        window=value;next_root=value.begin;
    }
    template<class Neighbors>
    bool step(const GpuPaintMeshResources& r,const TriangleMesh& mesh,const Neighbors& neighbors,uint64_t request) {
        source.bind(r,mesh,neighbors);
        if(diagnostic_config.enabled)diagnostic_ledger.bind_identity(source.identity);
        if(diagnostic_config.enabled && began!=Clock::time_point{} && diagnostic_deadline_stop==Clock::time_point{} &&
            Clock::now()-began>std::chrono::milliseconds(window.deadline_ms))diagnostic_deadline_stop=Clock::now();
        if(diagnostic_copy_fence) {
            const auto poll_start=Clock::now();
            const auto wait=glClientWaitSync(diagnostic_copy_fence,GL_SYNC_FLUSH_COMMANDS_BIT,0);
            diagnostic_fence_ms+=std::chrono::duration<double,std::milli>(Clock::now()-poll_start).count();
            if(wait==GL_TIMEOUT_EXPIRED)return false;
            if(wait==GL_WAIT_FAILED)throw std::runtime_error("diagnostic retained copy fence failed");
            glDeleteSync(diagnostic_copy_fence);diagnostic_copy_fence=nullptr;
            diagnostic_copy_elapsed_ms+=std::chrono::duration<double,std::milli>(Clock::now()-diagnostic_copy_began).count();
        }
        if(diagnostic_finish_pending)return finish(diagnostic_finish_reason);
        if(!window.end)window=BlockWindow::whole(uint32_t(r.source_facet_count));
        if(complete)return true;
        if(began==Clock::time_point{}) {
            began=Clock::now();canonical_lease=budget.reserve(r.compact_mixed_uploaded_bytes/2u+16u);
            if(diagnostic_config.enabled){canonical_probe->diagnostic_session_began=began;canonical_probe->diagnostic_deadline_ms=window.deadline_ms;}
        }
        const bool deadline=diagnostic_config.enabled?!diagnostic_may_submit():Clock::now()-began>std::chrono::milliseconds(window.deadline_ms);
        if(deadline && !diagnostic_config.enabled)return finish("bounded scan deadline");
        if(deadline && diagnostic_deadline_stop==Clock::time_point{})diagnostic_deadline_stop=Clock::now();
        // Diagnostic deadlines stop submission, but in-flight work still drains
        // and exports its status before its allocation can retire.
        if(deadline && !fence && !canonical_probe->fence)return finish("bounded scan deadline");
        const bool canonical_ready=canonical_probe->step(r,request,!diagnostic_config.enabled || !deadline);
        if(diagnostic_config.enabled && diagnostic_deadline_stop==Clock::time_point{} && canonical_probe->diagnostic_first_expired!=Clock::time_point{})
            diagnostic_deadline_stop=canonical_probe->diagnostic_first_expired;
        if(abort_after_canonical)throw std::runtime_error("injected block canonical dispatch failure");
        if(!canonical_ready)return false;
        if(!buffers[0])allocate(r);
        if(fence) {
            const auto poll_start=Clock::now();
            const GLenum wait=glClientWaitSync(fence,GL_SYNC_FLUSH_COMMANDS_BIT,0);
            if(diagnostic_config.enabled)diagnostic_fence_ms+=std::chrono::duration<double,std::milli>(Clock::now()-poll_start).count();
            if(wait==GL_TIMEOUT_EXPIRED)return false;
            if(wait==GL_WAIT_FAILED)throw std::runtime_error("block build fence failed");
            glDeleteSync(fence);fence=nullptr;
            if(diagnostic_config.enabled)diagnostic_fence_elapsed_ms+=std::chrono::duration<double,std::milli>(Clock::now()-diagnostic_fence_began).count();
            const auto read_start=Clock::now();
            std::array<std::array<uint32_t,8>,batch_capacity> statuses{};
            glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffers[9]);glGetBufferSubData(GL_SHADER_STORAGE_BUFFER,0,pending_blocks*32,statuses.data());
            if(glGetError()!=GL_NO_ERROR)throw std::runtime_error("block status readback failed");
            GLuint64 start=0,end=0;glGetQueryObjectui64v(timers[0],GL_QUERY_RESULT,&start);glGetQueryObjectui64v(timers[1],GL_QUERY_RESULT,&end);gpu_ns+=end-start;
            if(diagnostic_config.enabled) {
                diagnostic_readback_ms+=std::chrono::duration<double,std::milli>(Clock::now()-read_start).count();
                diagnostic_complete_batch(statuses,r);
            }
            for(uint32_t row=0;row<pending_blocks;++row) {
                const auto& status=statuses[row];
                if(status[2]) {
                    const auto range=pending_ranges[row];
                    if(construction_failures.size()<64)construction_failures.push_back({{"root",range.first},{"roots",range.second},{"status",status}});
                    if(status[2]==(0x10000u|8u)&&range.second>1) {
                        if(diagnostic_config.enabled && !diagnostic_config.final_ranges.empty())return finish("unsupported diagnostic frozen partition overflow");
                        refinement.split(range.first,range.second);pending_stop.clear();break;
                    }
                    return finish("GPU construction error "+std::to_string(status[2])+" at root "+std::to_string(range.first));
                }
                ++blocks;leaves+=status[4];terminals+=status[0];links+=status[1];raw_terminals+=status[7];
                const uint64_t bytes=24u+uint64_t(status[0])*20u+uint64_t(status[1])*12u;
                if(status[6]!=bytes)throw std::runtime_error("block packed byte count mismatch");
                serialized_bytes+=bytes;peak_block_bytes=std::max(peak_block_bytes,bytes);
                next_root=pending_ranges[row].first+pending_ranges[row].second;
            }
            if(budget_probe_requested&&blocks>0)return finish("budget probe only");
            if(!pending_stop.empty())return finish(pending_stop);
        }
        if(deadline || (diagnostic_config.enabled && !diagnostic_may_submit()))return finish("bounded scan deadline");
        if(next_root>=window.end)return finish();
        if(window.max_blocks && blocks>=window.max_blocks)return finish("bounded block count");
        pending_blocks=0;uint32_t cursor=next_root;
        glQueryCounter(timers[0],GL_TIMESTAMP);
        const auto batch_limit=window.batch_limit(blocks,budget_probe_requested?1u:(diagnostic_config.enabled?diagnostic_slots:batch_capacity));
        for(uint32_t batch=0;batch<batch_limit&&cursor<window.end;++batch) {
        if(!diagnostic_may_submit()) {
            pending_stop="bounded scan deadline";break;
        }
        if(diagnostic_config.enabled && diagnostic_ledger.size()+pending_blocks>=BlockDiagnosticLedger::capacity) {
            pending_stop="unsupported diagnostic attempt ledger capacity";break;
        }
        const auto count=diagnostic_config.enabled?diagnostic_count_at(cursor):refinement.count_at(cursor,window.end);
        if(diagnostic_config.enabled && diagnostic_config.retain_valid) {
            if(const auto* cached=diagnostic_cache.find(cursor,count)) {
                if(pending_blocks)break;
                auto replayed=*cached;replayed.artifact=uint32_t(diagnostic_ledger.size());
                diagnostic_export(cached->buffer,0,cached->bytes,replayed.artifact);
                diagnostic_ledger.replay(replayed,cached->status);
                ++blocks;leaves+=cached->status[4];terminals+=cached->status[0];links+=cached->status[1];raw_terminals+=cached->status[7];
                serialized_bytes+=cached->bytes;peak_block_bytes=std::max(peak_block_bytes,cached->bytes);
                cursor+=count;next_root=cursor;
                if(window.max_blocks && blocks>=window.max_blocks)break;
                continue;
            }
        }
        SurfacePaintHostVector<std::array<uint32_t,8>> topology;
        try{topology=source.topology(mesh,neighbors,cursor,count);}
        catch(const std::exception& e){pending_stop=e.what();break;}
        if(!diagnostic_may_submit()){pending_stop="bounded scan deadline";break;}
        const auto upload_start=Clock::now();
        glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffers[7]);glBufferSubData(GL_SHADER_STORAGE_BUFFER,0,GLsizeiptr(topology.size()*32),topology.data());
        std::array<uint32_t,8> zero{};glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffers[5]);glBufferSubData(GL_SHADER_STORAGE_BUFFER,0,sizeof(zero),zero.data());
        if(diagnostic_config.enabled)diagnostic_upload_ms+=std::chrono::duration<double,std::milli>(Clock::now()-upload_start).count();
        const auto submit_start=Clock::now();
        for(GLuint i=0;i<8;++i)glBindBufferBase(GL_SHADER_STORAGE_BUFFER,i,buffers[i]);
        const std::array<GLuint,5> textures={r.root_display_texture,r.compact_mixed_root_texture,
            r.compact_mixed_group_texture,r.compact_mixed_group_tail_texture?r.compact_mixed_group_tail_texture:r.compact_mixed_group_texture,canonical_texture};
        const char* names[]={"labels","mixed_roots","group_head","group_tail","canonical"};
        glUseProgram(source_program);
        for(GLuint i=0;i<5;++i){glActiveTexture(GL_TEXTURE0+i);glBindTexture(GL_TEXTURE_BUFFER,textures[i]);ui(source_program,names[i],GLint(i));}
        uu(source_program,"mixed_count",uint32_t(r.compact_mixed_roots_uploaded_bytes/8u));
        uu(source_program,"group_count",uint32_t(r.compact_mixed_uploaded_bytes/16u));
        uu(source_program,"split_words",uint32_t(r.compact_mixed_group_split_bytes/4u));
        uu(source_program,"root_begin",cursor);uu(source_program,"root_count",count);
        uu(source_program,"node_capacity",node_capacity);uu(source_program,"edge_capacity",edge_capacity);
        if(!diagnostic_may_submit()){pending_stop="bounded scan deadline";break;}
        diagnostic_stamp(pending_blocks,0,false);uu(source_program,"phase",0);glDispatchCompute((count+63)/64,1,1);glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);diagnostic_stamp(pending_blocks,0,true);
        diagnostic_stamp(pending_blocks,1,false);uu(source_program,"phase",1);glDispatchCompute(1,1,1);glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);diagnostic_stamp(pending_blocks,1,true);
        diagnostic_stamp(pending_blocks,2,false);uu(source_program,"phase",2);glDispatchCompute((count+63)/64,1,1);glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);diagnostic_stamp(pending_blocks,2,true);
        diagnostic_stamp(pending_blocks,3,false);uu(source_program,"phase",3);glDispatchCompute((node_capacity+63)/64,1,1);glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);diagnostic_stamp(pending_blocks,3,true);
        diagnostic_stamp(pending_blocks,4,false);glUseProgram(build_program);glDispatchCompute(1,1,1);glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT|GL_BUFFER_UPDATE_BARRIER_BIT);diagnostic_stamp(pending_blocks,4,true);
        glUseProgram(pack_program);glBindBufferBase(GL_SHADER_STORAGE_BUFFER,2,buffers[8]);
        uu(pack_program,"root_begin",cursor);uu(pack_program,"root_count",count);
        diagnostic_stamp(pending_blocks,5,false);glDispatchCompute((node_capacity+63)/64,1,1);glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT|GL_BUFFER_UPDATE_BARRIER_BIT);diagnostic_stamp(pending_blocks,5,true);
        GLint previous_read=0,previous_write=0;glGetIntegerv(GL_COPY_READ_BUFFER_BINDING,&previous_read);glGetIntegerv(GL_COPY_WRITE_BUFFER_BINDING,&previous_write);
        glBindBuffer(GL_COPY_READ_BUFFER,buffers[5]);glBindBuffer(GL_COPY_WRITE_BUFFER,buffers[9]);
        glCopyBufferSubData(GL_COPY_READ_BUFFER,GL_COPY_WRITE_BUFFER,0,pending_blocks*32,32);
        if(diagnostic_config.enabled) {
            glBindBuffer(GL_COPY_READ_BUFFER,buffers[8]);glBindBuffer(GL_COPY_WRITE_BUFFER,diagnostic_snapshots);
            glCopyBufferSubData(GL_COPY_READ_BUFFER,GL_COPY_WRITE_BUFFER,0,GLintptr(pending_blocks*diagnostic_slot_bytes),GLsizeiptr(diagnostic_slot_bytes));
        }
        glBindBuffer(GL_COPY_READ_BUFFER,GLuint(previous_read));glBindBuffer(GL_COPY_WRITE_BUFFER,GLuint(previous_write));
        pending_ranges[pending_blocks++]={cursor,count};cursor+=count;
        if(diagnostic_config.enabled)diagnostic_submit_ms+=std::chrono::duration<double,std::milli>(Clock::now()-submit_start).count();
        }
        glQueryCounter(timers[1],GL_TIMESTAMP);
        if(diagnostic_config.enabled && !pending_blocks) {
            if(!pending_stop.empty())return finish(pending_stop);
            if(next_root>=window.end)return finish();
            if(window.max_blocks && blocks>=window.max_blocks)return finish("bounded block count");
            return false;
        }
        fence=glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE,0);glFlush();
        if(diagnostic_config.enabled)diagnostic_fence_began=Clock::now();
        if(!fence||glGetError()!=GL_NO_ERROR)throw std::runtime_error("block source/build dispatch failed");
        return false;
    }
    nlohmann::json diagnostic_observation()const {
        const auto& totals=diagnostic_ledger.totals();
        const auto metrics=[](uint64_t blocks,uint64_t roots,uint64_t leaves,uint64_t edges) {
            return nlohmann::json{{"blocks",blocks},{"roots",roots},{"leaves",leaves},{"edges",edges}};
        };
        nlohmann::json ledger=nlohmann::json::array(),ranges=nlohmann::json::array();
        const char* dispositions[]={"accepted","discarded","failed","replayed"};
        for(size_t i=0;i<diagnostic_ledger.size();++i) {
            const auto& row=diagnostic_ledger.at(i);
            nlohmann::json intervals=nlohmann::json::array();for(auto ns:row.gpu_ns)intervals.push_back(double(ns)/1e6);
            nlohmann::json file=nullptr;
            if(row.artifact!=UINT32_MAX)file=diagnostic_config.artifact_directory+"/attempt-"+std::to_string(row.artifact)+".packed";
            ledger.push_back({{"begin",row.begin},{"count",row.count},{"status",row.status},
                {"disposition",dispositions[static_cast<size_t>(row.disposition)]},{"retained",row.retained},
                {"artifact_file",file},{"gpu_interval_ms",intervals}});
            if(row.disposition==BlockDisposition::accepted || row.disposition==BlockDisposition::replayed)
                ranges.push_back({row.begin,row.count});
        }
        return {{"mode",diagnostic_config.retain_valid?"retain_valid":"baseline"},
            {"timestamp_semantics","GPU timestamp intervals include CPU submission gaps; not kernel busy"},
            {"cpu_ms",{{"identity",source.cpu_identity_ms},{"topology",source.cpu_prepare_ms},
                {"upload",diagnostic_upload_ms+canonical_probe->diagnostic_upload_ms},
                {"submit",diagnostic_submit_ms+canonical_probe->diagnostic_submit_ms},
                {"fence_poll",diagnostic_fence_ms+canonical_probe->diagnostic_fence_ms},
                {"readback",diagnostic_readback_ms+canonical_probe->diagnostic_readback_ms},{"artifact_export",diagnostic_export_ms},
                {"retained_transfer_submit",diagnostic_transfer_submit_ms}}},
            {"gpu_interval_ms",{{"canonical",double(canonical_probe->diagnostic_gpu_ns)/1e6},
                {"count",double(diagnostic_gpu_ns[0])/1e6},{"prefix",double(diagnostic_gpu_ns[1])/1e6},
                {"writeleaf",double(diagnostic_gpu_ns[2])/1e6},{"adjacency",double(diagnostic_gpu_ns[3])/1e6},
                {"forest",double(diagnostic_gpu_ns[4])/1e6},{"pack",double(diagnostic_gpu_ns[5])/1e6}}},
            {"stage_timing_note","Unscheduled stages have zero interval; failed/skipped shader dispatch intervals remain measured. Forest includes its internal tree adjacency and contraction. Retained copy GPU busy time is unmeasured; its CPU submission and final fence are separate."},
            {"attempted",metrics(totals.attempted_blocks,totals.attempted_roots,totals.attempted_leaves,totals.attempted_edges)},
            {"accepted",metrics(totals.accepted_blocks,totals.accepted_roots,totals.accepted_leaves,totals.accepted_edges)},
            {"discarded",metrics(totals.discarded_blocks,totals.discarded_roots,totals.discarded_leaves,totals.discarded_edges)},
            {"replayed",metrics(totals.replayed_blocks,totals.replayed_roots,totals.replayed_leaves,totals.replayed_edges)},
            {"failures",totals.failures},{"ledger",ledger},{"final_ranges",ranges},
            {"retained_gpu_summary_bytes",diagnostic_cache.live_bytes()},{"snapshot_slots",diagnostic_slots},
            {"snapshot_gpu_bytes",diagnostic_slots*diagnostic_slot_bytes},{"artifact_bytes",diagnostic_file_bytes},
            {"artifact_byte_limit",diagnostic_file_limit},{"attempt_ledger_limit",BlockDiagnosticLedger::capacity},
            {"host_fixed_metadata_bytes",sizeof(diagnostic_ledger)+sizeof(diagnostic_cache)+sizeof(diagnostic_queries)},
            {"expired_submission_checks",diagnostic_expired_submission_checks+canonical_probe->diagnostic_expired_submission_checks},
            {"canonical_dispatches",canonical_probe->rounds},{"block_dispatches",totals.attempted_blocks},
            {"retained_copy_dispatches",diagnostic_retained_copy_dispatches},{"retained_copy_submissions_blocked",diagnostic_retained_copies_blocked},
            {"fence_elapsed_ms",diagnostic_fence_elapsed_ms},
            {"canonical_fence_elapsed_ms",canonical_probe->diagnostic_fence_elapsed_ms},
            {"retained_copy_fence_elapsed_ms",diagnostic_copy_elapsed_ms},
            {"deadline_submission_stop_ms",diagnostic_deadline_stop==Clock::time_point{}?nlohmann::json(nullptr):nlohmann::json(std::chrono::duration<double,std::milli>(diagnostic_deadline_stop-began).count())},
            {"deadline_drain_ms",diagnostic_deadline_stop==Clock::time_point{}?0.:std::chrono::duration<double,std::milli>((complete?ended:Clock::now())-diagnostic_deadline_stop).count()}};
    }
    nlohmann::json observation()const {
        nlohmann::json result={{"retirement_receipt",{{"pending_batches",retired_block_buffers.size()},{"collected_bytes",block_collected_bytes},{"deleted_buffers",block_deleted_buffers}}},
            {"budget_probe",budget_report},{"budget_bytes",budget.limit_bytes()},{"owned_live_bytes",budget.live_bytes()},{"owned_peak_bytes",budget.peak_bytes()},
            {"admitted_total_peak_bytes",admitted_peak},{"source",source.snapshot()},
            {"complete_scan",complete&&stop_reason.empty()&&window.begin==0&&window.end==source.identity.at(1)},
            {"complete_range",complete&&stop_reason.empty()&&next_root==window.end},
            {"source_root_begin",window.begin},{"source_root_end",window.end},{"next_source_root",next_root},
            {"max_blocks",window.max_blocks},{"deadline_ms",window.deadline_ms},
            {"processed_source_roots",window.end?window.processed(next_root):0},{"block_roots",block_roots},{"blocks",blocks},{"canonical_leaves",leaves},
            {"retained_nodes",terminals},{"compressed_links",links},{"serialized_summary_bytes",serialized_bytes},
            {"raw_terminals",raw_terminals},{"batch_capacity",batch_capacity},{"native_gpu_interval_ms",double(gpu_ns)/1e6},
            {"refinements",refinement.splits()},{"construction_failures",construction_failures},
            {"peak_block_bytes",peak_block_bytes},{"stop_reason",stop_reason},{"all_summaries_resident",false},
            {"scan_wall_ms",began==Clock::time_point{}?0.:std::chrono::duration<double,std::milli>((complete?ended:Clock::now())-began).count()},
            {"outline_generated",false},{"acceptance_complete",false}};
        if(diagnostic_config.enabled)result["diagnostics"]=diagnostic_observation();
        return result;
    }
    nlohmann::json budget_probe(const GpuPaintMeshResources& resource) {
        if(!buffers[0]||fence)throw std::runtime_error("block budget probe needs idle owned scratch");
        const auto available=budget.limit_bytes()-budget.live_bytes();
        uint64_t total=0;
        if(available<32 || !gpu_paint_persistent_hierarchy_admit_peak_residency(retained_gpu_bytes(resource),
            budget.limit_bytes(),resource.paged_store_residency->staged_budget_bytes(),total))
            throw std::runtime_error("block budget diagnostic total admission");
        std::array<uint32_t,4> before{},after{};
        glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffers[6]);glGetBufferSubData(GL_SHADER_STORAGE_BUFFER,0,16,before.data());
        const auto candidate=budget.reserve(available);GLuint temp=0;GLsync completion=nullptr;
        try {
            glGenBuffers(1,&temp);glBindBuffer(GL_SHADER_STORAGE_BUFFER,temp);
            glBufferData(GL_SHADER_STORAGE_BUFFER,GLsizeiptr(available),nullptr,GL_DYNAMIC_DRAW);
            const uint32_t marker=0x51aabbcc;glClearBufferData(GL_SHADER_STORAGE_BUFFER,GL_R32UI,GL_RED_INTEGER,GL_UNSIGNED_INT,&marker);
            GLint64 actual=0;glGetBufferParameteri64v(GL_SHADER_STORAGE_BUFFER,GL_BUFFER_SIZE,&actual);
            if(glGetError()!=GL_NO_ERROR||uint64_t(actual)!=available)throw std::runtime_error("block budget actual allocation");
            bool rejected=false;try{budget.reserve(1);}catch(const std::runtime_error&){rejected=true;}
            if(!rejected)throw std::runtime_error("block over-budget allocation accepted");
            completion=glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE,0);glFlush();
            if(!completion)throw std::runtime_error("block budget fence unavailable");
            budget.retire(candidate,1);
            rejected=false;try{budget.reserve(1);}catch(const std::runtime_error&){rejected=true;}
            if(!rejected)throw std::runtime_error("block pending retirement freed early");
            const auto deadline=Clock::now()+std::chrono::seconds(2);
            GLenum wait=GL_TIMEOUT_EXPIRED;
            while(wait==GL_TIMEOUT_EXPIRED&&Clock::now()<deadline)wait=glClientWaitSync(completion,GL_SYNC_FLUSH_COMMANDS_BIT,0);
            if(wait!=GL_ALREADY_SIGNALED&&wait!=GL_CONDITION_SATISFIED)throw std::runtime_error("block budget retirement deadline");
            glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffers[6]);glGetBufferSubData(GL_SHADER_STORAGE_BUFFER,0,16,after.data());
            if(before!=after||glGetError()!=GL_NO_ERROR)throw std::runtime_error("block rejection changed previous data");
            glDeleteSync(completion);completion=nullptr;glDeleteBuffers(1,&temp);temp=0;budget.collect(1);
            return {{"actual_candidate_bytes",available},{"actual_allocation_size_matched",true},
                {"rejection_retained_previous_data",true},{"pending_retirement_charged",true},{"completed_retirement_collected",true},
                {"owned_peak_bytes",budget.peak_bytes()},{"admitted_total_peak_bytes",total}};
        }catch(...) {
            if(completion)glDeleteSync(completion);
            if(temp){RetiredBlockBuffers record;record.buffers[0]=temp;record.bytes=available;record.fence=glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE,0);retired_block_buffers.push_back(record);glFlush();}
            throw;
        }
    }
};
