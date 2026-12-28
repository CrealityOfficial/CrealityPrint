#pragma once
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace Slic3r::GUI::PageFill::cpu_sparse {
// Optional observation only. All clocks use the same steady epoch as the native
// input/draw receipts. A null profile performs no added clock reads.
inline uint64_t pipeline_clock_ns() noexcept {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
struct DiagnosticClock {
    using Now=uint64_t(*)() noexcept;
    Now now=pipeline_clock_ns;
    uint64_t clock_reads=0;
    uint64_t stamp_us() noexcept {++clock_reads;return now()/1000u;}
};
struct PhaseCost {uint64_t calls=0,ns=0;};
struct ShaderCosts:DiagnosticClock {PhaseCost setup,compile,link;};
struct UploadCosts:DiagnosticClock {
    ShaderCosts shader;
    PhaseCost preflight,shader_read,buffer_create_bind,buffer_data,bindings,fence_create_flush;
    // wait_loop is inclusive. wait_guard and wait_call are children, never
    // additive siblings of wait_loop or upload wall. Shader setup/compile/link
    // and the other top-level stages are disjoint; residual wall is explicit.
    PhaseCost wait_loop,wait_guard,wait_call;
    uint64_t begin_us=0,end_us=0,wait_polls=0,already_signaled=0,condition_satisfied=0,timeouts=0,wait_failed=0;
    uint32_t last_wait_status=0;
    bool enabled=true,capture_vertices=false,complete=false;
};
template<class Costs>class ScopedPipelineCost {
public:
    ScopedPipelineCost(Costs* costs,PhaseCost Costs::*phase,DiagnosticClock::Now now=nullptr) noexcept
        :m_costs(costs),m_phase(phase),m_now(now?now:(costs?costs->now:pipeline_clock_ns)) {
        if(m_costs){++(m_costs->*m_phase).calls;++m_costs->clock_reads;m_start=m_now();}
    }
    ~ScopedPipelineCost() noexcept {
        if(m_costs){++m_costs->clock_reads;(m_costs->*m_phase).ns+=m_now()-m_start;}
    }
    ScopedPipelineCost(const ScopedPipelineCost&)=delete;
    ScopedPipelineCost& operator=(const ScopedPipelineCost&)=delete;
private:
    Costs* m_costs;PhaseCost Costs::*m_phase;DiagnosticClock::Now m_now;uint64_t m_start=0;
};
class ScopedUploadWall {
public:
    explicit ScopedUploadWall(UploadCosts* costs) noexcept:m_costs(costs) {
        if(m_costs){m_costs->shader.now=m_costs->now;m_costs->begin_us=m_costs->stamp_us();}
    }
    ~ScopedUploadWall() noexcept {if(m_costs)m_costs->end_us=m_costs->stamp_us();}
private:UploadCosts* m_costs;
};
enum class PipelineOutcome:uint8_t {None,Queued,Running,Completed,Published,Cancelled,Failed,Consumed,Drawn};
inline const char* pipeline_outcome(PipelineOutcome value) noexcept {
    switch(value) {
    case PipelineOutcome::Queued:return "queued";case PipelineOutcome::Running:return "running";
    case PipelineOutcome::Completed:return "completed";case PipelineOutcome::Published:return "published";
    case PipelineOutcome::Cancelled:return "cancelled";case PipelineOutcome::Failed:return "failed";
    case PipelineOutcome::Consumed:return "consumed";case PipelineOutcome::Drawn:return "drawn";
    default:return "none";
    }
}
struct WorkerTimeline {
    bool enabled=false;PipelineOutcome outcome=PipelineOutcome::None;
    uint64_t request=0,parameter_generation=0,session_id=0;
    uint64_t request_us=0,submit_us=0,worker_start_us=0,worker_finish_us=0,publish_us=0,gui_poll_us=0;
    uint64_t upload_begin_us=0,upload_end_us=0,first_draw_us=0;
};
template<class Row,size_t Capacity>struct TimelineRing {
    std::array<Row,Capacity> records{};uint64_t total=0;
    void push(const Row& row) noexcept {records[size_t(total%Capacity)]=row;++total;}
    size_t size()const noexcept {return total<Capacity?size_t(total):Capacity;}
    uint64_t overwritten()const noexcept {return total>Capacity?total-Capacity:0u;}
    const Row& at(size_t index)const noexcept {return records[size_t((total-size()+index)%Capacity)];}
};
struct PipelineRecord {WorkerTimeline timeline;UploadCosts upload;};
// Included in the session's existing 256 KiB control reservation, not an extra
// budget. Covers fixed GUI rings, both Work records and profile metadata.
// JSON report serialization uses the existing GUI observation/report domain,
// outside the worker selection allocation scope and the measured endpoint.
inline constexpr uint64_t pipeline_gui_control_bytes=40u*1024u;
} // namespace Slic3r::GUI::PageFill::cpu_sparse
