#ifndef slic3r_GUI_GpuPaintFillComponents_hpp_
#define slic3r_GUI_GpuPaintFillComponents_hpp_

#include "../Policy/Acceleration.hpp"
#include "FillLabelIndex.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "../Compute/ComputeProgram.hpp"
#include <glad/gl.h>
#include <memory>
#include <vector>

namespace Slic3r::GUI {
struct GpuPaintFillComponentsReport {
    const char* reason = "not_started";
    uint32_t rounds = 0;
    uint64_t gpu_bytes = 0;
    uint64_t elapsed_us = 0;
    // Stage timings are diagnostic only. They do not participate in the
    // compute result or the CPU fallback decision.
    uint64_t cpu_validation_us = 0;
    uint64_t ssbo_upload_us = 0;
    uint64_t dispatch_us = 0;
    // Server-side status reset is a driver call, separate from compute
    // dispatch submission and CPU status readback. It never consumes a
    // compute-dispatch slot in the bounded GUI step.
    uint64_t status_clear_us = 0;
    uint64_t status_clear_calls = 0;
    uint64_t status_readback_us = 0;
    uint64_t label_readback_us = 0;
    uint64_t label_validation_us = 0;
    // Raw readback is not a component result until CPU validation succeeds.
    bool readback_complete = false;
    bool labels_validated = false;
    bool topology_gpu_reused = false;
    uint64_t uploaded_bytes = 0;
    uint64_t retained_gpu_bytes = 0;
    bool asynchronous = false;
    uint32_t async_steps = 0;
    // API calls, bounded work segments and actual GPU waits are separate counts.
    uint64_t micro_steps = 0;
    uint64_t upload_calls = 0;
    uint64_t readback_calls = 0;
    uint64_t readback_bytes = 0;
    uint64_t dispatch_calls = 0;
    uint32_t dispatch_yield_steps = 0;
    uint32_t fence_submissions = 0;
    uint32_t fence_polls = 0;
    uint32_t fence_pending_steps = 0;
    uint64_t active_us = 0;
    // Time from fence submission to observation, including GUI scheduling.
    // This is not a GPU timer and must not be added to elapsed_us.
    uint64_t fence_wait_us = 0;
};

// GL-thread only. Components are computed privately; failure never changes out.
// Production and the explicit GL regression use this same dispatch/validation.
bool gpu_paint_compute_fill_components(GLuint program,
    const TriangleSelector::FillRegionGraph& graph, uint64_t byte_budget,
    std::vector<uint32_t>& out, GpuPaintFillComponentsReport& report);

struct GpuPaintFillComponentsCache;
struct GpuPaintFillComponentsJob;
enum class GpuPaintFillStepStatus : uint8_t { Pending, Complete, Failed };

class GpuPaintFillComponents {
public:
    GpuPaintFillComponents();
    ~GpuPaintFillComponents();
    bool available() const { return m_gate.available(); }
    bool compute(const TriangleSelector::FillRegionGraph& graph, uint64_t byte_budget,
                 std::vector<uint32_t>& out, GpuPaintFillComponentsReport& report);
    // GUI GL thread only. The graph is borrowed for this call; its qualified
    // owner, revision and geometry must remain immutable across pending steps.
    // A changed key/budget fails and discards the job. Only Complete changes out.
    // step_bytes bounds each segment (at most 8 MiB), not the whole call. Multiple
    // segments share a soft time slice, clamped to 1..4000 us. GL allocation,
    // shader compilation and an individual driver call have no hard time bound.
    // At most two compute dispatches are submitted per call, even when more CPU
    // time remains, to limit GPU work ahead of the next canvas frame. An
    // unsignaled fence returns immediately; there is no in-call polling loop.
    GpuPaintFillStepStatus compute_async_step(const TriangleSelector::FillRegionGraph& graph,
        uint64_t byte_budget, std::vector<uint32_t>& out, GpuPaintFillComponentsReport& report,
        uint64_t step_bytes = 8u << 20, uint64_t step_budget_us = 4000u);
    // Integration private handoff only: Complete means full readback, NOT CPU
    // validation. readback_complete is true and labels_validated remains false.
    // The caller must validate/build private indices before publishing, and
    // release GPU resources if its worker fails. CSR/state reuse never certifies
    // labels: every later job initializes/recomputes them. Strict/raw modes
    // cannot be switched while a job is pending.
    GpuPaintFillStepStatus compute_async_readback_step(
        const TriangleSelector::FillRegionGraph& graph, uint64_t byte_budget,
        std::vector<uint32_t>& out, GpuPaintFillComponentsReport& report,
        uint64_t step_bytes = 8u << 20, uint64_t step_budget_us = 4000u);
    bool has_pending_compute() const noexcept;
    void cancel_pending_compute() noexcept;
    // Explicit owner-thread cleanup, with the application's GL context current.
    // The cache destructor never issues GL calls after context teardown.
    void release_gpu_resources() noexcept;
    uint64_t retained_gpu_bytes() const noexcept;
    uint64_t pending_host_bytes() const noexcept;
private:
    GpuPaintFillStepStatus compute_async_step_impl(const TriangleSelector::FillRegionGraph& graph,
        uint64_t byte_budget, std::vector<uint32_t>& out, GpuPaintFillComponentsReport& report,
        uint64_t step_bytes, uint64_t step_budget_us, bool raw_readback);
    bool ensure_program();
    GpuPaintAccelerationGate m_gate;
    std::unique_ptr<GpuPaintComputeProgram> m_program;
    std::unique_ptr<GpuPaintFillComponentsCache> m_cache;
    std::unique_ptr<GpuPaintFillComponentsJob> m_job;
    bool m_program_failed = false;
};
} // namespace Slic3r::GUI
#endif
