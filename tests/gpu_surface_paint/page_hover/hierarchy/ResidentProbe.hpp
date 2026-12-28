#pragma once
// Included inside PageHoverTest's private namespace, after its GL helpers and
// memory admission. Diagnostic only: no selection or painting publication.
struct HierarchyResidentProbe {
    GLuint compute = 0;
    std::array<GLuint, 3> buffers{};
    GLsync fence = nullptr;
    uint32_t groups = 0, rounds = 0;
    uint64_t request_id = 0, bytes = 0;
    bool started = false, complete = false;
    Clock::time_point began{};
    nlohmann::json report;
    bool diagnostic_timing=false;
    std::array<GLuint,2> diagnostic_timers{};
    uint64_t diagnostic_gpu_ns=0;
    double diagnostic_upload_ms=0,diagnostic_submit_ms=0,diagnostic_fence_ms=0,diagnostic_readback_ms=0,diagnostic_fence_elapsed_ms=0;
    Clock::time_point diagnostic_fence_began{},diagnostic_session_began{},diagnostic_first_expired{};
    uint32_t diagnostic_deadline_ms=0;
    uint64_t diagnostic_expired_submission_checks=0;
    bool diagnostic_may_submit() {
        if(!diagnostic_timing)return true;
        const auto now=Clock::now();
        const auto elapsed=std::chrono::duration_cast<std::chrono::microseconds>(now-diagnostic_session_began).count();
        if(block_diagnostic_submission_allowed(uint64_t(elapsed),diagnostic_deadline_ms))return true;
        if(diagnostic_first_expired==Clock::time_point{})diagnostic_first_expired=now;
        ++diagnostic_expired_submission_checks;return false;
    }

    explicit HierarchyResidentProbe(const std::string& directory) {
        auto source = read(directory + "/canonical.cs");
        const std::string version = "#version 430";
        const auto at = source.find(version);
        if (at != 0) throw std::runtime_error("canonical probe shader version");
        source.insert(version.size(), "\n#define BORROWED_GROUPS");
        compute = program({{GL_COMPUTE_SHADER, source}});
    }
    ~HierarchyResidentProbe() {
        if (fence) glDeleteSync(fence);
        // GL retains queued buffer storage on deletion; these names are never
        // reused by this probe, and no production buffer is owned here.
        glDeleteBuffers(GLsizei(buffers.size()), buffers.data());
        if (compute) glDeleteProgram(compute);
        if(diagnostic_timers[0])glDeleteQueries(2,diagnostic_timers.data());
    }
    bool step(const GpuPaintMeshResources& resource, uint64_t request,bool allow_submit=true) {
        if (started && request != request_id)
            throw std::runtime_error("probe request superseded; rearm required");
        if (complete) return true;
        if (!exact_compact_current(resource))
            throw std::runtime_error("probe compact certificate changed");
        if (!started) {
            began = Clock::now(); request_id = request;
            groups = uint32_t(resource.compact_mixed_uploaded_bytes / 16u);
            bytes = uint64_t(groups) * 8u + 16u;
            uint64_t peak = 0;
            const auto residency = resource.paged_store_residency;
            const auto host = surface_paint_select_host_memory_budget(surface_paint_query_host_memory(), 0);
            if (!groups || bytes > 32u * 1024u * 1024u || host.headroom_bytes < 65536u ||
                !gpu_paint_persistent_hierarchy_admit_peak_residency(retained_gpu_bytes(resource),
                    bytes, residency->staged_budget_bytes(), peak))
                throw std::runtime_error("probe group/memory admission");
            GLint64 block_limit = 0;
            glGetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &block_limit);
            if (uint64_t(groups) * 4u > uint64_t(block_limit))
                throw std::runtime_error("probe SSBO capability");
            glGenBuffers(GLsizei(buffers.size()), buffers.data());
            for (size_t i = 0; i < buffers.size(); ++i) {
                glBindBuffer(GL_SHADER_STORAGE_BUFFER, buffers[i]);
                glBufferData(GL_SHADER_STORAGE_BUFFER, i == 2 ? 16 : GLsizeiptr(groups)*4, nullptr, GL_DYNAMIC_DRAW);
                const uint32_t fill = i == 0 ? UINT32_MAX : 0u;
                glClearBufferData(GL_SHADER_STORAGE_BUFFER, GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT, &fill);
            }
            if (glGetError() != GL_NO_ERROR) throw std::runtime_error("probe allocation failed");
            report = {{"borrowed_groups", true}, {"source_roots", resource.source_facet_count},
                {"physical_groups", groups}, {"mixed_roots", resource.compact_mixed_roots_uploaded_bytes/8u},
                {"owned_gpu_bytes", bytes}, {"admitted_total_peak_bytes", peak},
                {"single_u32_per_source_root_bytes", uint64_t(resource.source_facet_count)*4u},
                {"borrowed_group_buffers", {resource.compact_mixed_group_buffer, resource.compact_mixed_group_tail_buffer}},
                {"borrowed_position_buffer", resource.source_position_buffer},
                {"borrowed_index_buffer", resource.source_facet_index_buffer},
                {"cpu_selector_prepared", false}, {"cpu_leaf_graph_prepared", false},
                {"outline_generated", false}, {"input_upload_bytes", 0u}};
            started = true;
        }
        if (fence) {
            const auto poll_start=Clock::now();
            const GLenum wait = glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
            if(diagnostic_timing)diagnostic_fence_ms+=std::chrono::duration<double,std::milli>(Clock::now()-poll_start).count();
            if (wait == GL_TIMEOUT_EXPIRED) return false;
            if (wait == GL_WAIT_FAILED) throw std::runtime_error("probe fence failed");
            glDeleteSync(fence); fence = nullptr;
            if(diagnostic_timing)diagnostic_fence_elapsed_ms+=std::chrono::duration<double,std::milli>(Clock::now()-diagnostic_fence_began).count();
            const auto read_start=Clock::now();
            if(diagnostic_timing){GLuint64 a=0,b=0;glGetQueryObjectui64v(diagnostic_timers[0],GL_QUERY_RESULT,&a);glGetQueryObjectui64v(diagnostic_timers[1],GL_QUERY_RESULT,&b);diagnostic_gpu_ns+=b-a;}
            std::array<uint32_t, 4> status{};
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, buffers[2]);
            glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(status), status.data());
            if (status[1]) throw std::runtime_error("probe invalid compact child");
            if (status[0] == 0u) {
                std::array<uint32_t, 16384> chunk{};
                uint64_t uniform = 0u, mixed = 0u;
                glBindBuffer(GL_SHADER_STORAGE_BUFFER, buffers[1]);
                for (uint32_t offset = 0; offset < groups;) {
                    const auto count = std::min(uint32_t(chunk.size()), groups-offset);
                    glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, GLintptr(offset)*4, GLsizeiptr(count)*4, chunk.data());
                    for (uint32_t i = 0; i < count; ++i) {
                        if (chunk[i] <= 64u) ++uniform;
                        else if (chunk[i] == (0x80000000u | (offset+i))) ++mixed;
                        else throw std::runtime_error("probe invalid canonical result");
                    }
                    offset += count;
                }
                if (glGetError() != GL_NO_ERROR) throw std::runtime_error("probe readback failed");
                report["canonical_uniform_groups"] = uniform;
                report["canonical_mixed_groups"] = mixed;
                report["rounds"] = rounds;
                report["status_readback_bytes"] = rounds*16u;
                report["diagnostic_readback_bytes"] = uint64_t(groups)*4u;
                report["probe_wall_ms"] = std::chrono::duration<double, std::milli>(Clock::now()-began).count();
                complete = true;
                if(diagnostic_timing)diagnostic_readback_ms+=std::chrono::duration<double,std::milli>(Clock::now()-read_start).count();
                return true;
            }
            std::swap(buffers[0], buffers[1]);
            if(diagnostic_timing)diagnostic_readback_ms+=std::chrono::duration<double,std::milli>(Clock::now()-read_start).count();
        }
        if (rounds >= 32u) throw std::runtime_error("probe cycle/depth limit");
        if(!allow_submit || !diagnostic_may_submit())return false;
        const std::array<uint32_t, 4> zero{};
        const auto upload_start=Clock::now();
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, buffers[2]);
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(zero), zero.data());
        if(diagnostic_timing)diagnostic_upload_ms+=std::chrono::duration<double,std::milli>(Clock::now()-upload_start).count();
        const auto submit_start=Clock::now();
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, buffers[0]);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, buffers[1]);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, buffers[2]);
        glUseProgram(compute);
        glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_BUFFER, resource.compact_mixed_group_texture);
        glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_BUFFER, resource.compact_mixed_group_tail_texture ?
            resource.compact_mixed_group_tail_texture : resource.compact_mixed_group_texture);
        ui(compute, "group_head", 0); ui(compute, "group_tail", 1);
        uu(compute, "split_words", uint32_t(resource.compact_mixed_group_split_bytes/4u));
        uu(compute, "group_count", groups);
        if(!diagnostic_may_submit())return false;
        if(diagnostic_timing){if(!diagnostic_timers[0])glGenQueries(2,diagnostic_timers.data());glQueryCounter(diagnostic_timers[0],GL_TIMESTAMP);}
        glDispatchCompute((groups+127u)/128u, 1, 1);
        glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
        if(diagnostic_timing)glQueryCounter(diagnostic_timers[1],GL_TIMESTAMP);
        fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        if (!fence || glGetError() != GL_NO_ERROR) throw std::runtime_error("probe dispatch failed");
        glFlush(); ++rounds;
        if(diagnostic_timing)diagnostic_fence_began=Clock::now();
        if(diagnostic_timing)diagnostic_submit_ms+=std::chrono::duration<double,std::milli>(Clock::now()-submit_start).count();
        return false;
    }
};
