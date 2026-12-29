#pragma once
// Included after nlohmann::json and pipeline cost types in the test namespace.
struct CpuPagePipelineJson {
    static nlohmann::json worker_observation(const cpu_sparse::WorkerTimeline& row) {
        return nlohmann::json::array({row.request,row.parameter_generation,row.session_id,row.request_us,row.submit_us,
            row.worker_start_us,row.worker_finish_us,row.publish_us,cpu_sparse::pipeline_outcome(row.outcome)});
    }
    static nlohmann::json worker_history(const cpu_sparse::TimelineRing<cpu_sparse::WorkerTimeline,16>& history) {
        auto rows=nlohmann::json::array();
        for(size_t i=0;i<history.size();++i)rows.push_back(worker_observation(history.at(i)));
        return {{"columns",nlohmann::json::array({"request","parameter_generation","session_id","request_us","submit_us",
                "worker_start_us","worker_finish_us","publish_us","outcome"})},
            {"records",std::move(rows)},{"total",history.total},{"overwritten",history.overwritten()},{"capacity",16u}};
    }
    static nlohmann::json timeline_observation(const cpu_sparse::WorkerTimeline& row) {
        return {{"enabled",row.enabled},{"request",row.request},{"parameter_generation",row.parameter_generation},
            {"session_id",row.session_id},{"outcome",cpu_sparse::pipeline_outcome(row.outcome)},
            {"request_us",row.request_us},{"submit_us",row.submit_us},{"worker_start_us",row.worker_start_us},
            {"worker_finish_us",row.worker_finish_us},{"publish_us",row.publish_us},{"gui_poll_us",row.gui_poll_us},
            {"upload_begin_us",row.upload_begin_us},{"upload_end_us",row.upload_end_us},{"first_draw_us",row.first_draw_us}};
    }
    static nlohmann::json upload_observation(const cpu_sparse::UploadCosts& row) {
        const auto phase=[](const cpu_sparse::PhaseCost& cost) {
            return nlohmann::json{{"calls",cost.calls},{"ns",cost.ns}};
        };
        const uint64_t exclusive=row.preflight.ns+row.shader_read.ns+row.shader.setup.ns+row.shader.compile.ns+
            row.shader.link.ns+row.buffer_create_bind.ns+row.buffer_data.ns+row.bindings.ns+row.fence_create_flush.ns+row.wait_loop.ns;
        const uint64_t wall=row.end_us>=row.begin_us?(row.end_us-row.begin_us)*1000u:0u;
        return {{"schema","cpu_contour_upload_costs_v1"},{"enabled",row.enabled},{"clock","steady_clock epoch; absolute us, elapsed ns"},
            {"begin_us",row.begin_us},{"end_us",row.end_us},{"complete",row.complete},{"capture_vertices",row.capture_vertices},
            {"clock_reads",row.clock_reads},{"total_clock_reads",row.clock_reads+row.shader.clock_reads},{"exclusive_phase_sum_ns",exclusive},
            {"wall_ns_microsecond_resolution",wall},{"unattributed_wall_ns",wall>exclusive?wall-exclusive:0u},
            {"shader",{{"clock_reads",row.shader.clock_reads},{"setup",phase(row.shader.setup)},
                {"compile",phase(row.shader.compile)},{"link",phase(row.shader.link)}}},
            {"preflight",phase(row.preflight)},{"shader_read",phase(row.shader_read)},
            {"buffer_create_bind",phase(row.buffer_create_bind)},{"buffer_data",phase(row.buffer_data)},
            {"bindings",phase(row.bindings)},{"fence_create_flush",phase(row.fence_create_flush)},
            {"wait_loop",phase(row.wait_loop)},{"wait_guard",phase(row.wait_guard)},{"wait_call",phase(row.wait_call)},
            {"wait_polls",row.wait_polls},{"last_wait_status",row.last_wait_status},{"already_signaled",row.already_signaled},
            {"condition_satisfied",row.condition_satisfied},{"timeouts",row.timeouts},{"wait_failed",row.wait_failed},
            {"accounting","top-level phases disjoint; wait detail is inside wait_loop; never add detail to top-level sum"},
            {"instrumentation","CPU wall only; original GL calls/queries/wait flags and timeout retained; no GPU timestamp/FPS claim"}};
    }
};
