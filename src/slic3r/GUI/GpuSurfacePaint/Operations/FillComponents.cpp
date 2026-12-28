#include "../Compute/ComputeBackend.hpp"
#include "FillComponents.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include <algorithm>
#include <array>
#include <limits>
#include <numeric>

namespace Slic3r::GUI {
struct GpuPaintFillComponentsCache {
    std::array<GLuint, 5> buffers{};
    std::array<uint64_t, 5> bytes{};
    std::shared_ptr<const uint8_t> topology_owner;
    uint64_t state_revision = 0;
    uint64_t retained_bytes = 0;

    void release() noexcept
    {
        if (std::any_of(buffers.begin(), buffers.end(),
                [](GLuint buffer) { return buffer != 0u; }))
            ::Slic3r::GUI::paint_compute::DeleteBuffers(GLsizei(buffers.size()), buffers.data());
        buffers = {};
        bytes = {};
        topology_owner.reset();
        state_revision = retained_bytes = 0;
    }
};
struct GpuPaintFillComponentsJob {
    enum class Stage { ValidateGraph, Allocate, Upload, Dispatch, Status, ReadLabels, ValidateLabels };
    Stage stage = Stage::ValidateGraph;
    std::shared_ptr<const uint8_t> topology_owner;
    uint64_t revision = 0, topology_revision = 0, admitted_budget = 0;
    uint64_t started_us = 0, fence_started_us = 0;
    size_t count = 0, neighbor_count = 0, node = 0;
    uint32_t edge = 0, buffer = 0;
    uint64_t byte_offset = 0, dispatch_offset = 0;
    bool node_started = false;
    bool raw_readback = false;
    int phase = 0;
    GLint max_groups = 0, phase_loc = -1, count_loc = -1, offset_loc = -1, states_loc = -1;
    std::array<uint64_t, 5> bytes{};
    GLsync fence = nullptr;
    std::vector<uint32_t> labels;
    GpuPaintFillComponentsReport report;
};
namespace {
// Restore ranges, not only buffer names: the painter may have bound subranges.
struct ComputeScope {
    GLint program = 0, generic = 0;
    std::array<GLint, 5> binding{};
    std::array<GLint64, 5> start{}, size{};
    std::array<GLuint, 5> owned{};
    ComputeScope() {
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_CURRENT_PROGRAM, &program);
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &generic);
        for (GLuint i = 0; i < binding.size(); ++i) {
            ::Slic3r::GUI::paint_compute::GetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, i, &binding[i]);
            ::Slic3r::GUI::paint_compute::GetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START, i, &start[i]);
            ::Slic3r::GUI::paint_compute::GetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, i, &size[i]);
        }
    }
    ~ComputeScope() {
        for (GLuint i = 0; i < binding.size(); ++i) {
            if (binding[i] != 0 && size[i] > 0)
                ::Slic3r::GUI::paint_compute::BindBufferRange(GL_SHADER_STORAGE_BUFFER, i, GLuint(binding[i]),
                                  GLintptr(start[i]), GLsizeiptr(size[i]));
            else
                ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, i, GLuint(binding[i]));
        }
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, GLuint(generic));
        ::Slic3r::GUI::paint_compute::UseProgram(GLuint(program));
        ::Slic3r::GUI::paint_compute::DeleteBuffers(GLsizei(owned.size()), owned.data());
    }
};
struct StageTimer {
    uint64_t& elapsed;
    const uint64_t started = PaintProfiling::timestamp_us();
    explicit StageTimer(uint64_t& value) : elapsed(value) {}
    ~StageTimer() { elapsed += PaintProfiling::timestamp_us() - started; }
};

enum class FillJobAdvance { Pending, Waiting, Complete, Failed };

bool fill_job_fence(GpuPaintFillComponentsJob& job)
{
    job.fence = ::Slic3r::GUI::paint_compute::FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    job.fence_started_us = PaintProfiling::timestamp_us();
    if (job.fence == nullptr) {
        job.report.reason = "fence_allocation";
        return false;
    }
    ++job.report.fence_submissions;
    // A hidden-context test and an idle GUI both need the fence submitted.
    // Flush submits work; it does not wait for the GPU to finish.
    ::Slic3r::GUI::paint_compute::Flush();
    if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) {
        job.report.reason = "dispatch_or_upload";
        return false;
    }
    return true;
}

FillJobAdvance advance_fill_job(GpuPaintFillComponentsJob& job,
    GpuPaintFillComponentsCache& cache, const TriangleSelector::FillRegionGraph& graph,
    GLuint program, uint64_t step_bytes, uint64_t step_deadline)
{
    auto fail = [&](const char* why) {
        job.report.reason = why;
        return FillJobAdvance::Failed;
    };
    if (job.fence != nullptr) {
        ++job.report.fence_polls;
        const GLenum ready = ::Slic3r::GUI::paint_compute::ClientWaitSync(job.fence, 0, 0);
        if (ready == GL_TIMEOUT_EXPIRED) {
            ++job.report.fence_pending_steps;
            job.report.reason = "gpu_pending";
            return FillJobAdvance::Waiting;
        }
        if (ready != GL_ALREADY_SIGNALED && ready != GL_CONDITION_SATISFIED)
            return fail("fence_wait_failed");
        job.report.fence_wait_us += PaintProfiling::timestamp_us() - job.fence_started_us;
        ::Slic3r::GUI::paint_compute::DeleteSync(job.fence);
        job.fence = nullptr;
        if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR)
            return fail("fence_wait_failed");
    }
    // CPU scans are bounded by both work and a short soft deadline. Check the
    // clock in batches so the timer does not become the dominant per-edge work.
    const uint64_t scan_units = std::max<uint64_t>(1u, step_bytes / sizeof(uint32_t));
    uint64_t work = 0;
    auto yield_scan = [&] {
        return work >= scan_units || ((work & 1023u) == 0u &&
            PaintProfiling::timestamp_us() >= step_deadline);
    };
    using Stage = GpuPaintFillComponentsJob::Stage;
    switch (job.stage) {
    case Stage::ValidateGraph: {
        StageTimer timer(job.report.cpu_validation_us);
        job.report.reason = "validating_graph";
        while (job.node < job.count) {
            if (!job.node_started) {
                if (graph.offsets[job.node] > graph.offsets[job.node + 1u] ||
                    graph.offsets[job.node + 1u] > graph.neighbors.size())
                    return fail("invalid_graph");
                job.edge = graph.offsets[job.node];
                job.node_started = true;
                ++work;
                if (yield_scan()) break;
            }
            if (job.edge < graph.offsets[job.node + 1u]) {
                const uint32_t neighbor = graph.neighbors[job.edge];
                if (neighbor >= job.count) return fail("invalid_neighbor");
                if (job.edge > graph.offsets[job.node] &&
                    graph.neighbors[job.edge - 1u] > neighbor)
                    return fail("unsorted_graph");
                ++job.edge;
                ++work;
                if (yield_scan()) break;
            } else {
                ++job.node;
                job.node_started = false;
            }
        }
        if (job.node == job.count) {
            job.node = 0;
            job.node_started = false;
            job.stage = Stage::Allocate;
        }
        return FillJobAdvance::Pending;
    }
    case Stage::Allocate: {
        StageTimer timer(job.report.ssbo_upload_us);
        job.report.reason = "allocating_buffers";
        const uint32_t i = job.buffer;
        glGenBuffers(1, &cache.buffers[i]);
        if (cache.buffers[i] == 0u) return fail("buffer_allocation");
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, cache.buffers[i]);
        // Allocate one buffer per segment, then upload its contents in bounded
        // chunks. Never pass an entire large CSR vector to ::Slic3r::GUI::paint_compute::BufferData.
        ::Slic3r::GUI::paint_compute::BufferData(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(job.bytes[i]), nullptr, GL_DYNAMIC_COPY);
        if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) return fail("buffer_allocation");
        cache.bytes[i] = job.bytes[i];
        cache.retained_bytes += job.bytes[i];
        if (++job.buffer == cache.buffers.size()) {
            job.buffer = 0;
            job.stage = Stage::Upload;
        }
        // Buffer allocation and ordered uploads have no CPU read dependency.
        return FillJobAdvance::Pending;
    }
    case Stage::Upload: {
        StageTimer timer(job.report.ssbo_upload_us);
        job.report.reason = job.report.topology_gpu_reused ? "uploading_states" : "uploading_graph";
        if (job.buffer == 2u) ++job.buffer; // Labels are initialized by shader phase 0.
        if (job.buffer == cache.buffers.size()) {
            job.stage = Stage::Dispatch;
            return FillJobAdvance::Pending;
        }
        const uint32_t zero = 0;
        const std::array<const void*, 5> data = {graph.offsets.data(),
            graph.neighbors.empty() ? static_cast<const void*>(&zero) : graph.neighbors.data(),
            nullptr, &zero, graph.states.data()};
        const uint32_t i = job.buffer;
        const uint64_t bytes = std::min(step_bytes, job.bytes[i] - job.byte_offset);
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, cache.buffers[i]);
        ::Slic3r::GUI::paint_compute::BufferSubData(GL_SHADER_STORAGE_BUFFER, GLintptr(job.byte_offset), GLsizeiptr(bytes),
            static_cast<const uint8_t*>(data[i]) + job.byte_offset);
        if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) return fail("buffer_upload");
        ++job.report.upload_calls;
        job.report.uploaded_bytes += bytes;
        job.byte_offset += bytes;
        if (job.byte_offset == job.bytes[i]) {
            job.byte_offset = 0;
            ++job.buffer;
        }
        return FillJobAdvance::Pending;
    }
    case Stage::Dispatch: {
        if (job.phase == 3) {
            StageTimer timer(job.report.status_clear_us);
            job.report.reason = "clearing_status";
            const GLuint zero = 0u;
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, cache.buffers[3]);
            // GL 4.3 clears one complete R32UI element (4-byte aligned offset
            // and size). Prior shader writes were made visible to buffer-update
            // commands by the preceding dispatch barrier. This ordered server
            // operation has no host readback/fence and consumes no dispatch slot.
            ::Slic3r::GUI::paint_compute::ClearBufferSubData(GL_SHADER_STORAGE_BUFFER, GL_R32UI, 0, sizeof(zero),
                GL_RED_INTEGER, GL_UNSIGNED_INT, &zero);
            ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
            if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) return fail("status_clear");
            ++job.report.status_clear_calls;
            job.phase = 1;
            return FillJobAdvance::Pending;
        }
        StageTimer timer(job.report.dispatch_us);
        job.report.reason = "dispatch_pending";
        for (GLuint i = 0; i < cache.buffers.size(); ++i)
            ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, i, cache.buffers[i]);
        ::Slic3r::GUI::paint_compute::UseProgram(program);
        ::Slic3r::GUI::paint_compute::Uniform1ui(job.count_loc, GLuint(job.count));
        ::Slic3r::GUI::paint_compute::Uniform1i(job.states_loc, 1);
        ::Slic3r::GUI::paint_compute::Uniform1i(job.phase_loc, job.phase);
        ::Slic3r::GUI::paint_compute::Uniform1ui(job.offset_loc, GLuint(job.dispatch_offset));
        {
            // Keep intermediate chunks workgroup-aligned: the shader's tail
            // guard is the full node count, rather than a per-chunk end index.
            const uint64_t chunk_nodes = std::min(uint64_t(job.max_groups) * 64u,
                std::max<uint64_t>(64u, step_bytes / (64u * sizeof(uint32_t)) * 64u));
            const uint64_t nodes = std::min(chunk_nodes, job.count - job.dispatch_offset);
            ::Slic3r::GUI::paint_compute::DispatchCompute(GLuint((nodes + 63u) / 64u), 1, 1);
            job.dispatch_offset += nodes;
            if (job.dispatch_offset == job.count) {
                job.dispatch_offset = 0;
                if (job.phase == 0) job.phase = 3;
                else if (job.phase == 1) job.phase = 2;
                else {
                    ++job.report.rounds;
                    job.phase = 3;
                    if (job.report.rounds % 4u == 0u) job.stage = Stage::Status;
                }
            }
        }
        ++job.report.dispatch_calls;
        ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
        if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) return fail("dispatch_or_upload");
        // Ordered dispatches and memory barriers establish GPU dependencies.
        // A host fence is needed only before CPU status/labels readback, after
        // the complete four-round batch. Never poll a newly submitted fence in
        // this call: returning to the event loop also avoids a busy wait.
        if (job.stage == Stage::Status)
            return fill_job_fence(job) ? FillJobAdvance::Waiting : FillJobAdvance::Failed;
        return FillJobAdvance::Pending;
    }
    case Stage::Status: {
        StageTimer timer(job.report.status_readback_us);
        job.report.reason = "status_pending";
        // The dispatch fence has signaled before this readback is reached.
        GLuint changed = 0;
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, cache.buffers[3]);
        ::Slic3r::GUI::paint_compute::GetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(changed), &changed);
        if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) return fail("status_readback");
        ++job.report.readback_calls;
        job.report.readback_bytes += sizeof(changed);
        if (changed == 0u) {
            job.byte_offset = 0;
            job.stage = Stage::ReadLabels;
        } else if (job.report.rounds >= 64u) {
            return fail("iteration_limit");
        } else {
            job.stage = Stage::Dispatch;
        }
        return FillJobAdvance::Pending;
    }
    case Stage::ReadLabels: {
        if (job.labels.capacity() < job.count) {
            job.report.reason = "allocating_labels";
            // Allocation itself has no hard real-time bound. Reserve avoids
            // touching the entire result on this GUI step; initialize below.
            job.labels.reserve(job.count);
            return FillJobAdvance::Pending;
        }
        if (job.labels.size() < job.count) {
            job.report.reason = "initializing_labels";
            const size_t nodes = std::min(job.count - job.labels.size(),
                size_t(step_bytes / sizeof(uint32_t)));
            job.labels.insert(job.labels.end(), nodes, 0u);
            return FillJobAdvance::Pending;
        }
        StageTimer timer(job.report.label_readback_us);
        job.report.reason = "reading_labels";
        const uint64_t bytes = std::min(step_bytes, job.bytes[2] - job.byte_offset);
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, cache.buffers[2]);
        ::Slic3r::GUI::paint_compute::GetBufferSubData(GL_SHADER_STORAGE_BUFFER, GLintptr(job.byte_offset), GLsizeiptr(bytes),
            reinterpret_cast<uint8_t*>(job.labels.data()) + job.byte_offset);
        if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) return fail("label_readback");
        ++job.report.readback_calls;
        job.report.readback_bytes += bytes;
        job.byte_offset += bytes;
        if (job.byte_offset == job.bytes[2]) {
            job.report.readback_complete = true;
            if (job.raw_readback) return FillJobAdvance::Complete;
            job.node = 0;
            job.node_started = false;
            job.stage = Stage::ValidateLabels;
        }
        return FillJobAdvance::Pending;
    }
    case Stage::ValidateLabels: {
        StageTimer timer(job.report.label_validation_us);
        job.report.reason = "validating_labels";
        while (job.node < job.count) {
            if (!job.node_started) {
                const uint32_t root = job.labels[job.node];
                if (root > job.node || job.labels[root] != root) return fail("invalid_labels");
                job.edge = graph.offsets[job.node];
                job.node_started = true;
                ++work;
                if (yield_scan()) break;
            }
            if (job.edge < graph.offsets[job.node + 1u]) {
                const uint32_t neighbor = graph.neighbors[job.edge++];
                if (graph.states[job.node] == graph.states[neighbor] &&
                    job.labels[job.node] != job.labels[neighbor])
                    return fail("incomplete_components");
                ++work;
                if (yield_scan()) break;
            } else {
                ++job.node;
                job.node_started = false;
            }
        }
        if (job.node == job.count) {
            job.report.labels_validated = true;
            return FillJobAdvance::Complete;
        }
        return FillJobAdvance::Pending;
    }
    }
    return fail("invalid_job_stage");
}

bool compute_fill_components(GLuint program,
    const TriangleSelector::FillRegionGraph& graph, uint64_t byte_budget,
    std::vector<uint32_t>& out, GpuPaintFillComponentsReport& report,
    GpuPaintFillComponentsCache* cache = nullptr)
{
    const uint64_t started = PaintProfiling::timestamp_us();
    report = {};
    auto fail = [&](const char* why) {
        if (cache != nullptr)
            cache->release();
        report.reason = why;
        report.retained_gpu_bytes = 0;
        report.elapsed_us = PaintProfiling::timestamp_us() - started;
        return false;
    };
    const size_t count = graph.facets.size();
    {
        StageTimer validation(report.cpu_validation_us);
        if (program == 0 || count == 0 || count >= UINT32_MAX ||
            graph.offsets.size() != count + 1 || graph.offsets.front() != 0 ||
            graph.offsets.back() != graph.neighbors.size() ||
            (!graph.states.empty() && graph.states.size() != count))
            return fail("invalid_graph");
        // A retained owner token denotes immutable geometry, not a vector
        // address or revision which another selector could reuse. Generic
        // inputs always receive the full strict graph validation below.
        const bool trusted_topology = cache != nullptr &&
            cache->topology_owner == graph.topology_owner &&
            cache->bytes[0] == graph.offsets.size() * sizeof(uint32_t) &&
            cache->bytes[1] == std::max<uint64_t>(4u, graph.neighbors.size() * sizeof(uint32_t)) &&
            cache->bytes[2] == count * sizeof(uint32_t);
        if (!trusted_topology) {
            // Validate every span before dereferencing any edge (including hostile input).
            for (size_t i = 0; i < count; ++i)
                if (graph.offsets[i] > graph.offsets[i + 1] || graph.offsets[i + 1] > graph.neighbors.size())
                    return fail("invalid_graph");
            for (size_t i = 0; i < count; ++i) {
                const auto first = graph.neighbors.begin() + graph.offsets[i];
                const auto last = graph.neighbors.begin() + graph.offsets[i + 1];
                if (!std::is_sorted(first, last)) return fail("unsorted_graph");
                for (auto edge = first; edge != last; ++edge)
                    if (*edge >= count) return fail("invalid_neighbor");
            }
        }
        if (cache == nullptr)
            for (uint32_t i = 0; i < count; ++i)
                for (uint32_t e = graph.offsets[i]; e < graph.offsets[i + 1]; ++e) {
                    const auto j = graph.neighbors[e];
                    if (!std::binary_search(graph.neighbors.begin() + graph.offsets[j],
                        graph.neighbors.begin() + graph.offsets[j + 1], i)) return fail("directed_graph");
                }
    }
    const GLint abi_location = ::Slic3r::GUI::paint_compute::GetUniformLocation(program, "u_fill_abi_version");
    GLuint abi = 0;
    if (abi_location >= 0) ::Slic3r::GUI::paint_compute::GetUniformuiv(program, abi_location, &abi);
    if (abi != 2u) return fail("shader_abi_mismatch");
    GLint64 max_block = 0;
    GLint max_groups = 0;
    ::Slic3r::GUI::paint_compute::GetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &max_block);
    ::Slic3r::GUI::paint_compute::GetIntegeri_v(GL_MAX_COMPUTE_WORK_GROUP_COUNT, 0, &max_groups);
    const std::array<uint64_t, 5> bytes = {
        graph.offsets.size() * 4ull, std::max<uint64_t>(4u, graph.neighbors.size() * 4ull),
        count * 4ull, 4ull, graph.states.empty() ? 4ull : count * 4ull};
    report.gpu_bytes = std::accumulate(bytes.begin(), bytes.end(), uint64_t(0));
    if (max_block <= 0 || max_groups <= 0 || report.gpu_bytes > byte_budget ||
        *std::max_element(bytes.begin(), bytes.end()) > uint64_t(max_block))
        return fail("buffer_budget");
    if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) return fail("incoming_gl_error");
    try {
        ComputeScope scope;
        const GLuint zero = 0;
        const std::array<const void*, 5> data = {graph.offsets.data(),
            graph.neighbors.empty() ? static_cast<const void*>(&zero) : graph.neighbors.data(),
            nullptr, &zero, graph.states.empty() ? static_cast<const void*>(&zero) : graph.states.data()};
        {
            StageTimer upload(report.ssbo_upload_us);
            const bool reuse = cache != nullptr &&
                cache->topology_owner == graph.topology_owner && cache->bytes == bytes &&
                std::all_of(cache->buffers.begin(), cache->buffers.end(),
                    [](GLuint buffer) { return buffer != 0u; });
            report.topology_gpu_reused = reuse;
            if (cache != nullptr && !reuse)
                cache->release(); // Retire old ownership before allocating its replacement.
            auto& buffers = cache != nullptr ? cache->buffers : scope.owned;
            if (!reuse)
                glGenBuffers(GLsizei(buffers.size()), buffers.data());
            for (GLuint i = 0; i < buffers.size(); ++i) {
                if (buffers[i] == 0) return fail("buffer_allocation");
                ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, buffers[i]);
                if (!reuse) {
                    ::Slic3r::GUI::paint_compute::BufferData(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(bytes[i]), data[i], GL_DYNAMIC_COPY);
                    if (data[i] != nullptr)
                        report.uploaded_bytes += bytes[i];
                } else if (i == 4u && cache->state_revision != graph.revision) {
                    ::Slic3r::GUI::paint_compute::BufferSubData(GL_SHADER_STORAGE_BUFFER, 0, GLsizeiptr(bytes[i]), data[i]);
                    report.uploaded_bytes += bytes[i];
                }
                ::Slic3r::GUI::paint_compute::BindBufferBase(GL_SHADER_STORAGE_BUFFER, i, buffers[i]);
            }
            if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) return fail("buffer_allocation");
            if (cache != nullptr) {
                cache->topology_owner = graph.topology_owner;
                cache->state_revision = graph.revision;
                cache->bytes = bytes;
                cache->retained_bytes = report.gpu_bytes;
            }
        }
        const auto& buffers = cache != nullptr ? cache->buffers : scope.owned;
        ::Slic3r::GUI::paint_compute::UseProgram(program);
        const GLint phase_loc = ::Slic3r::GUI::paint_compute::GetUniformLocation(program, "u_phase");
        const GLint count_loc = ::Slic3r::GUI::paint_compute::GetUniformLocation(program, "u_node_count");
        const GLint offset_loc = ::Slic3r::GUI::paint_compute::GetUniformLocation(program, "u_offset");
        const GLint filter_states_loc = ::Slic3r::GUI::paint_compute::GetUniformLocation(program, "u_filter_states");
        if (phase_loc < 0 || count_loc < 0 || offset_loc < 0 ||
            (!graph.states.empty() && filter_states_loc < 0))
            return fail("shader_contract");
        ::Slic3r::GUI::paint_compute::Uniform1ui(count_loc, GLuint(count));
        if (filter_states_loc >= 0)
            ::Slic3r::GUI::paint_compute::Uniform1i(filter_states_loc, graph.states.empty() ? 0 : 1);
        auto dispatch = [&](int phase) {
            StageTimer dispatch_timer(report.dispatch_us);
            ::Slic3r::GUI::paint_compute::Uniform1i(phase_loc, phase);
            const uint64_t chunk = uint64_t(max_groups) * 64u;
            for (uint64_t offset = 0; offset < count; offset += chunk) {
                const GLuint groups = GLuint((std::min(chunk, count - offset) + 63u) / 64u);
                ::Slic3r::GUI::paint_compute::Uniform1ui(offset_loc, GLuint(offset));
                ::Slic3r::GUI::paint_compute::DispatchCompute(groups, 1, 1);
                ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
            }
        };
        dispatch(0);
        bool converged = false;
        // Read one status word per FOUR rounds, never one readback per BFS level.
        // Bounded work; non-convergence falls back with no partial selection.
        for (uint32_t batch = 0; batch < 16; ++batch) {
            GLuint changed = 0;
            for (uint32_t step = 0; step < 4; ++step) {
                {
                    StageTimer reset_dispatch(report.dispatch_us);
                    ::Slic3r::GUI::paint_compute::Uniform1i(phase_loc, 3);
                    ::Slic3r::GUI::paint_compute::Uniform1ui(offset_loc, 0);
                    ::Slic3r::GUI::paint_compute::DispatchCompute(1, 1, 1);
                    ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
                }
                dispatch(1);
                dispatch(2);
                ++report.rounds;
            }
            ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
            ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, buffers[3]);
            {
                StageTimer readback(report.status_readback_us);
                ::Slic3r::GUI::paint_compute::GetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 4, &changed);
            }
            if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) return fail("dispatch_or_readback");
            if (changed == 0) { converged = true; break; }
        }
        if (!converged) return fail("iteration_limit");
        std::vector<uint32_t> labels(count);
        ::Slic3r::GUI::paint_compute::MemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_SHADER_STORAGE_BUFFER, buffers[2]);
        {
            StageTimer readback(report.label_readback_us);
            ::Slic3r::GUI::paint_compute::GetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, GLsizeiptr(bytes[2]), labels.data());
        }
        if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) return fail("label_readback");
        report.readback_complete = true;
        {
            StageTimer validation(report.label_validation_us);
            const char* reason = "not_started";
            if (!gpu_paint_validate_fill_labels(graph, labels, reason)) return fail(reason);
        }
        report.labels_validated = true;
        out = std::move(labels);
        report.reason = "complete";
        report.retained_gpu_bytes = cache != nullptr ? cache->retained_bytes : 0u;
        report.elapsed_us = PaintProfiling::timestamp_us() - started;
        return true;
    } catch (const std::bad_alloc&) {
        return fail("host_allocation");
    }
}
} // namespace

bool gpu_paint_compute_fill_components(GLuint program,
    const TriangleSelector::FillRegionGraph& graph, uint64_t byte_budget,
    std::vector<uint32_t>& out, GpuPaintFillComponentsReport& report)
{
    return compute_fill_components(program, graph, byte_budget, out, report);
}

GpuPaintFillComponents::GpuPaintFillComponents() = default;
GpuPaintFillComponents::~GpuPaintFillComponents() = default;

void GpuPaintFillComponents::release_gpu_resources() noexcept
{
    cancel_pending_compute();
    if (m_cache != nullptr)
        m_cache->release();
    m_cache.reset();
    // Keep the compiled shader through ordinary eviction/topology changes.
    // Its existing member destructor follows the painter's GL lifecycle.
}

uint64_t GpuPaintFillComponents::retained_gpu_bytes() const noexcept
{
    return m_cache != nullptr ? m_cache->retained_bytes : 0u;
}

uint64_t GpuPaintFillComponents::pending_host_bytes() const noexcept
{
    return m_job != nullptr ? uint64_t(m_job->labels.capacity()) * sizeof(uint32_t) : 0u;
}

bool GpuPaintFillComponents::has_pending_compute() const noexcept
{
    return m_job != nullptr;
}

void GpuPaintFillComponents::cancel_pending_compute() noexcept
{
    if (m_job == nullptr)
        return;
    if (m_job->fence != nullptr)
        ::Slic3r::GUI::paint_compute::DeleteSync(m_job->fence);
    m_job.reset();
    if (m_cache != nullptr)
        m_cache->release();
}

bool GpuPaintFillComponents::ensure_program()
{
    if (!m_program && !m_program_failed) {
        auto program = std::make_unique<GpuPaintComputeProgram>();
        GpuPaintComputeProgram::ShaderFilenames files = {};
        files[size_t(GpuPaintComputeProgram::EShaderType::Compute)] =
            "140/surface_paint/gpu_surface_paint_fill_components.cs";
        if (program->init_from_files("gpu_surface_paint_fill_components", files))
            m_program = std::move(program);
        else
            m_program_failed = true;
    }
    return m_program != nullptr;
}

GpuPaintFillStepStatus GpuPaintFillComponents::compute_async_step(
    const TriangleSelector::FillRegionGraph& graph, uint64_t byte_budget,
    std::vector<uint32_t>& out, GpuPaintFillComponentsReport& report,
    uint64_t step_bytes, uint64_t step_budget_us)
{
    return compute_async_step_impl(graph, byte_budget, out, report,
        step_bytes, step_budget_us, false);
}

GpuPaintFillStepStatus GpuPaintFillComponents::compute_async_readback_step(
    const TriangleSelector::FillRegionGraph& graph, uint64_t byte_budget,
    std::vector<uint32_t>& out, GpuPaintFillComponentsReport& report,
    uint64_t step_bytes, uint64_t step_budget_us)
{
    return compute_async_step_impl(graph, byte_budget, out, report,
        step_bytes, step_budget_us, true);
}

GpuPaintFillStepStatus GpuPaintFillComponents::compute_async_step_impl(
    const TriangleSelector::FillRegionGraph& graph, uint64_t byte_budget,
    std::vector<uint32_t>& out, GpuPaintFillComponentsReport& report,
    uint64_t step_bytes, uint64_t step_budget_us, bool raw_readback)
{
    const uint64_t step_started = PaintProfiling::timestamp_us();
    const uint64_t step_deadline = step_started + std::clamp<uint64_t>(step_budget_us, 1u, 4000u);
    report = {};
    report.asynchronous = true;
    auto fail = [&](const char* why) {
        if (m_job != nullptr) {
            report = m_job->report;
            report.elapsed_us = PaintProfiling::timestamp_us() - m_job->started_us;
        } else {
            report.elapsed_us = PaintProfiling::timestamp_us() - step_started;
        }
        report.active_us += PaintProfiling::timestamp_us() - step_started;
        report.reason = why;
        report.retained_gpu_bytes = 0;
        release_gpu_resources();
        return GpuPaintFillStepStatus::Failed;
    };
    try {
        if (!available()) return fail(m_gate.reason());
        if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) return fail("incoming_gl_error");
        ComputeScope scope;
        if (!ensure_program()) return fail("shader_unavailable");
        const size_t count = graph.facets.size();
        if (!graph.topology_owner || !graph.validated_symmetric || count == 0u || count >= UINT32_MAX ||
            graph.states.size() != count || graph.offsets.size() != count + 1u ||
            graph.offsets.front() != 0u || graph.offsets.back() != graph.neighbors.size())
            return fail("async_unqualified_graph");
        // All byte operations are uint32_t-aligned and bounded even if a caller
        // supplies an excessive per-step allowance.
        step_bytes = std::max<uint64_t>(sizeof(uint32_t),
            std::min<uint64_t>(8u << 20, step_bytes) / sizeof(uint32_t) * sizeof(uint32_t));
        if (m_job != nullptr) {
            if (m_job->raw_readback != raw_readback) return fail("async_mode_changed");
            if (m_job->topology_owner != graph.topology_owner || m_job->revision != graph.revision ||
                m_job->topology_revision != graph.topology_revision || m_job->count != count ||
                m_job->neighbor_count != graph.neighbors.size())
                return fail("stale_graph");
            if (byte_budget < m_job->admitted_budget || m_job->report.gpu_bytes > byte_budget)
                return fail("buffer_budget");
        } else {
            auto job = std::make_unique<GpuPaintFillComponentsJob>();
            job->topology_owner = graph.topology_owner;
            job->revision = graph.revision;
            job->topology_revision = graph.topology_revision;
            job->admitted_budget = byte_budget;
            job->raw_readback = raw_readback;
            job->started_us = step_started;
            job->count = count;
            job->neighbor_count = graph.neighbors.size();
            job->report.asynchronous = true;
            job->bytes = {graph.offsets.size() * 4ull,
                std::max<uint64_t>(4u, graph.neighbors.size() * 4ull), count * 4ull, 4ull, count * 4ull};
            job->report.gpu_bytes = std::accumulate(job->bytes.begin(), job->bytes.end(), uint64_t(0));
            report = job->report;
            GLint64 max_block = 0;
            ::Slic3r::GUI::paint_compute::GetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &max_block);
            ::Slic3r::GUI::paint_compute::GetIntegeri_v(GL_MAX_COMPUTE_WORK_GROUP_COUNT, 0, &job->max_groups);
            if (max_block <= 0 || job->max_groups <= 0 || job->report.gpu_bytes > byte_budget ||
                *std::max_element(job->bytes.begin(), job->bytes.end()) > uint64_t(max_block))
                return fail("buffer_budget");
            const GLuint program = m_program->get_id();
            const GLint abi_location = ::Slic3r::GUI::paint_compute::GetUniformLocation(program, "u_fill_abi_version");
            GLuint abi = 0;
            if (abi_location >= 0) ::Slic3r::GUI::paint_compute::GetUniformuiv(program, abi_location, &abi);
            if (abi != 2u) return fail("shader_abi_mismatch");
            job->phase_loc = ::Slic3r::GUI::paint_compute::GetUniformLocation(program, "u_phase");
            job->count_loc = ::Slic3r::GUI::paint_compute::GetUniformLocation(program, "u_node_count");
            job->offset_loc = ::Slic3r::GUI::paint_compute::GetUniformLocation(program, "u_offset");
            job->states_loc = ::Slic3r::GUI::paint_compute::GetUniformLocation(program, "u_filter_states");
            if (job->phase_loc < 0 || job->count_loc < 0 || job->offset_loc < 0 || job->states_loc < 0)
                return fail("shader_contract");
            if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) return fail("shader_contract");
            if (m_cache == nullptr) m_cache = std::make_unique<GpuPaintFillComponentsCache>();
            const bool reuse = m_cache->topology_owner == graph.topology_owner &&
                m_cache->bytes == job->bytes &&
                std::all_of(m_cache->buffers.begin(), m_cache->buffers.end(),
                    [](GLuint buffer) { return buffer != 0u; });
            job->report.topology_gpu_reused = reuse;
            if (reuse) {
                job->stage = GpuPaintFillComponentsJob::Stage::Upload;
                job->buffer = m_cache->state_revision == graph.revision ? 5u : 4u;
            } else {
                m_cache->release();
            }
            m_job = std::move(job);
        }
        auto& job = *m_job;
        ++job.report.async_steps;
        FillJobAdvance result = FillJobAdvance::Pending;
        // Always make at least one bounded segment of progress, even if setup
        // exhausted this soft slice. The segment cap also bounds very small
        // inputs/allowances independently of timer resolution.
        uint32_t segments = 0;
        const uint64_t dispatches_before = job.report.dispatch_calls;
        do {
            ++job.report.micro_steps;
            result = advance_fill_job(job, *m_cache, graph, m_program->get_id(),
                step_bytes, step_deadline);
            ++segments;
            if (result == FillJobAdvance::Pending &&
                job.report.dispatch_calls - dispatches_before >= 2u) {
                // A CPU deadline cannot bound queued GPU time. Submit only a
                // short compute burst before returning to the canvas renderer.
                ++job.report.dispatch_yield_steps;
                job.report.reason = "dispatch_budget";
                break;
            }
        } while (result == FillJobAdvance::Pending && segments < 256u &&
            PaintProfiling::timestamp_us() < step_deadline);
        if (result == FillJobAdvance::Pending && job.report.dispatch_calls > dispatches_before) {
            // Submit an intermediate burst without creating a CPU dependency.
            // The four-round status batch still owns the only readback fence.
            ::Slic3r::GUI::paint_compute::Flush();
            if (::Slic3r::GUI::paint_compute::GetError() != GL_NO_ERROR) {
                job.report.reason = "dispatch_or_upload";
                result = FillJobAdvance::Failed;
            }
        }
        job.report.active_us += PaintProfiling::timestamp_us() - step_started;
        job.report.elapsed_us = PaintProfiling::timestamp_us() - job.started_us;
        job.report.retained_gpu_bytes = m_cache->retained_bytes;
        report = job.report;
        if (result == FillJobAdvance::Failed) {
            release_gpu_resources();
            report.retained_gpu_bytes = 0;
            return GpuPaintFillStepStatus::Failed;
        }
        if (result == FillJobAdvance::Complete) {
            m_cache->topology_owner = job.topology_owner;
            m_cache->state_revision = job.revision;
            m_cache->bytes = job.bytes;
            out = std::move(job.labels);
            report.reason = job.raw_readback ? "readback_complete" : "complete";
            m_job.reset();
            return GpuPaintFillStepStatus::Complete;
        }
        return GpuPaintFillStepStatus::Pending;
    } catch (const std::bad_alloc&) {
        return fail("host_allocation");
    }
}

bool GpuPaintFillComponents::compute(const TriangleSelector::FillRegionGraph& graph,
    uint64_t byte_budget, std::vector<uint32_t>& out, GpuPaintFillComponentsReport& report)
{
    cancel_pending_compute();
    report = {};
    try {
        if (!available()) {
            if (m_cache != nullptr) m_cache->release();
            report.reason = m_gate.reason(); return false;
        }
        if (!ensure_program()) {
            if (m_cache != nullptr) m_cache->release();
            report.reason = "shader_unavailable"; return false;
        }
        const bool cacheable = graph.topology_owner != nullptr && graph.validated_symmetric &&
            !graph.states.empty() && graph.states.size() == graph.facets.size();
        if (!cacheable) {
            if (m_cache != nullptr) m_cache->release();
            return compute_fill_components(m_program->get_id(), graph, byte_budget, out, report);
        }
        if (m_cache == nullptr)
            m_cache = std::make_unique<GpuPaintFillComponentsCache>();
        return compute_fill_components(m_program->get_id(), graph, byte_budget, out, report, m_cache.get());
    } catch (const std::bad_alloc&) {
        if (m_cache != nullptr) m_cache->release();
        report.reason = "host_allocation";
        return false;
    }
}
} // namespace Slic3r::GUI
