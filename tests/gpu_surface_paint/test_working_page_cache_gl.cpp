// Explicit Windows GL regression; creates a hidden context, no UI automation.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "slic3r/GUI/GpuSurfacePaint/Archive/WorkingPageCache.hpp"
#include "FillPageLayoutGlRegression.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/GapPreviewFormat.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/PendingTrianglePreview.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Fill/CpuPageSeed.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Fill/PageFillSession.hpp"
#include "page_hover/hierarchy/CpuPageRegionGraphReplay.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Working/WorkingCacheGrowthPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Working/PersistentHierarchyWorking.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Operations/FillComponents.hpp"
#include "libslic3r/Utils.hpp"
#include "page_hover/hierarchy/BlockPredicates.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
using namespace Slic3r::GUI;
static void check(bool okay, const char* why) { if (!okay) throw std::runtime_error(why); }
static GLADapiproc load_gl(const char* name)
{
    auto p = wglGetProcAddress(name);
    if (!p || p == reinterpret_cast<PROC>(1) || p == reinterpret_cast<PROC>(2) ||
        p == reinterpret_cast<PROC>(3) || p == reinterpret_cast<PROC>(-1))
        p = GetProcAddress(GetModuleHandleA("opengl32.dll"), name);
    return reinterpret_cast<GLADapiproc>(p);
}
static std::string read(const std::string& path)
{
    std::ifstream f(path); check(bool(f), "shader file missing");
    std::string source{std::istreambuf_iterator<char>(f), {}};
    std::cout << "Shader input: " << path << " bytes=" << source.size() << '\n';
    return source;
}
static GLuint compile(GLenum stage, const std::string& text)
{
    GLuint shader = glCreateShader(stage); const char* ptr = text.c_str();
    glShaderSource(shader, 1, &ptr, nullptr); glCompileShader(shader);
    GLint ok; glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char source[96]{}; GLsizei count = 0;
        glGetShaderSource(shader, sizeof(source), &count, source);
        std::cerr << "Shader compile failure stage=" << stage << " bytes=" << text.size()
                  << " input_prefix=" << text.substr(0u, 95u)
                  << " source_prefix=" << source << '\n';
        char error[8192]{}; glGetShaderInfoLog(shader, sizeof(error), nullptr, error);
        throw std::runtime_error(error);
    }
    return shader;
}
static GLuint link(std::initializer_list<GLuint> shaders)
{
    GLuint program = glCreateProgram(); for (auto s : shaders) glAttachShader(program, s);
    glLinkProgram(program); GLint ok; glGetProgramiv(program, GL_LINK_STATUS, &ok);
    for (auto s : shaders) glDeleteShader(s);
    if (!ok) { char error[8192]{}; glGetProgramInfoLog(program, sizeof(error), nullptr, error); throw std::runtime_error(error); }
    return program;
}
#ifdef GPU_PAINT_TEST_WORKING_RUNTIME
#include "test_work_relation_boundaries.ipp"
#endif
static void check_parent_only_vertex_ownership(const std::string& vertex)
{
    const GLuint shader = compile(GL_VERTEX_SHADER, vertex);
    const GLuint program = glCreateProgram();
    glAttachShader(program, shader);
    const char* varying = "gl_Position";
    glTransformFeedbackVaryings(program, 1, &varying, GL_INTERLEAVED_ATTRIBS);
    glLinkProgram(program);
    GLint okay = 0; glGetProgramiv(program, GL_LINK_STATUS, &okay);
    check(okay != 0, "parent-only vertex transform feedback link");
    glDeleteShader(shader);
    glUseProgram(program);
    const auto uniform = [&](const char* name, int value) {
        glUniform1i(glGetUniformLocation(program, name), value);
    };
    check(glGetUniformLocation(program, "gpu_paint_parent_only_residency") >= 0,
        "parent-only capability uniform was optimized out");
    const float identity[16]{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    glUniformMatrix4fv(glGetUniformLocation(program, "view_model_matrix"), 1, GL_FALSE, identity);
    glUniformMatrix4fv(glGetUniformLocation(program, "projection_matrix"), 1, GL_FALSE, identity);
    GLuint buffers[5]{}, textures[4]{};
    glGenBuffers(5, buffers); glGenTextures(4, textures);
    const float positions[]{-.5f,-.5f,0, .5f,-.5f,0, 0,.5f,0};
    const uint32_t indices[]{0,1,2, 0,1,2};
    const uint32_t current[]{0u,UINT32_MAX,0u,UINT32_MAX};
    const uint32_t parent[]{0u,1u,0u,1u};
    const void* data[]{positions,indices,current,parent};
    const size_t bytes[]{sizeof(positions),sizeof(indices),sizeof(current),sizeof(parent)};
    const GLenum formats[]{GL_R32F,GL_R32UI,GL_R32UI,GL_R32UI};
    for (unsigned i = 0u; i < 4u; ++i) {
        glActiveTexture(GL_TEXTURE0 + i);
        glBindBuffer(GL_TEXTURE_BUFFER, buffers[i]);
        glBufferData(GL_TEXTURE_BUFFER, bytes[i], data[i], GL_STATIC_DRAW);
        glBindTexture(GL_TEXTURE_BUFFER, textures[i]);
        glTexBuffer(GL_TEXTURE_BUFFER, formats[i], buffers[i]);
    }
    uniform("gpu_paint_source_position_buffer", 0);
    uniform("gpu_paint_source_facet_index_buffer", 1);
    uniform("gpu_paint_root_display_buffer", 1);
    uniform("gpu_paint_committed_active_root_buffer", 1);
    uniform("gpu_paint_source_facet_normal_buffer", 0);
    uniform("persistent_hierarchy_cow_override_buffer", 2);
    uniform("persistent_hierarchy_cow_parent_override_buffer", 3);
    uniform("gpu_paint_use_source_mesh_buffer", 1);
    uniform("gpu_paint_archive_enabled", 1);
    uniform("gpu_paint_compact_mixed_draw", 1); // Legacy exclusion bypass witness.
    uniform("persistent_hierarchy_root_count", 2);
    uniform("persistent_hierarchy_cow_root_capacity", 2);
    uniform("persistent_hierarchy_cow_root_count", 1);
    uniform("persistent_hierarchy_cow_parent_root_capacity", 2);
    uniform("persistent_hierarchy_cow_parent_root_count", 2);
    glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, buffers[4]);
    glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, 12u * sizeof(float), nullptr, GL_STREAM_READ);
    glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0u, buffers[4]);
    glEnable(GL_RASTERIZER_DISCARD);
    const auto draw = [&](bool parent_pass, bool borrow, GLint first, bool clipped) {
        uniform("gpu_paint_cow_parent_sparse_draw", parent_pass);
        uniform("gpu_paint_cow_sparse_draw", !parent_pass);
        uniform("gpu_paint_parent_only_residency", borrow);
        glBeginTransformFeedback(GL_TRIANGLES);
        glDrawArrays(GL_TRIANGLES, first, 3);
        glEndTransformFeedback();
        glMemoryBarrier(GL_TRANSFORM_FEEDBACK_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
        float got[12]{};
        glGetBufferSubData(GL_TRANSFORM_FEEDBACK_BUFFER, 0, sizeof(got), got);
        for (unsigned i = 0u; i < 3u; ++i) {
            check(got[i*4u+3u] == 1.f, "vertex transform produced invalid homogeneous position");
            for (unsigned axis = 0u; axis < 3u; ++axis)
                check(got[i*4u+axis] == (clipped ? 2.f : positions[i*3u+axis]),
                    "parent-only ownership excluded the wrong source facet");
        }
    };
    draw(true, false, 0, false);
    draw(true, true, 0, true);  // Current-owned parent cannot read missing pin pages.
    draw(true, true, 3, false); // Actual parent ownership remains fully visible.
    draw(false, true, 0, false); // Current COW draw is never clipped by this capability.
    draw(true, false, 0, false); // Reset restores the conservative shader contract.
    glDisable(GL_RASTERIZER_DISCARD);
    glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0u, 0u);
    glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, 0u);
    for (unsigned i = 0u; i < 4u; ++i) {
        glActiveTexture(GL_TEXTURE0 + i); glBindTexture(GL_TEXTURE_BUFFER, 0u);
    }
    glActiveTexture(GL_TEXTURE0);
    glDeleteTextures(4, textures); glDeleteBuffers(5, buffers); glDeleteProgram(program);
    check(glGetError() == GL_NO_ERROR, "parent-only vertex ownership GL error");
    std::cout << "Parent-only vertex ownership / current-layer reset passed\n";
}
static void check_fill_components(const std::string& source, const std::string& shader_root)
{
    const GLuint program = link({compile(GL_COMPUTE_SHADER, source)});
    const GLuint caller_program = link({compile(GL_COMPUTE_SHADER, source)});
    Slic3r::TriangleSelector::FillRegionGraph graph;
    constexpr uint32_t chain = 4096, count = chain + 3;
    std::vector<std::vector<uint32_t>> edges(count);
    auto connect = [&](uint32_t a, uint32_t b) { edges[a].push_back(b); edges[b].push_back(a); };
    for (uint32_t i = 1; i < chain; ++i) connect(((i-1)*2053u)%chain, (i*2053u)%chain);
    connect(chain, chain+1);
    for (uint32_t i = 0; i < count; ++i) {
        graph.facets.push_back(int(i)); graph.offsets.push_back(uint32_t(graph.neighbors.size()));
        std::sort(edges[i].begin(), edges[i].end());
        graph.neighbors.insert(graph.neighbors.end(), edges[i].begin(), edges[i].end());
    }
    graph.offsets.push_back(uint32_t(graph.neighbors.size()));
    GLuint sentinel; glGenBuffers(1, &sentinel);
    GLint alignment; glGetIntegerv(GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT, &alignment);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, sentinel);
    glBufferData(GL_SHADER_STORAGE_BUFFER, 6 * alignment + 256, nullptr, GL_DYNAMIC_COPY);
    for (GLuint i = 0; i < 5; ++i)
        glBindBufferRange(GL_SHADER_STORAGE_BUFFER, i, sentinel, (i + 1) * alignment, 256);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, sentinel);
    glUseProgram(caller_program);
    const auto check_caller_state = [&]() {
        for (GLuint i = 0; i < 5; ++i) {
            GLint binding; GLint64 start, size;
            glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, i, &binding);
            glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START, i, &start);
            glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, i, &size);
            check(binding == GLint(sentinel) && start == GLint64(i + 1) * alignment && size == 256,
                "fill compute did not restore all five caller SSBO ranges");
        }
        GLint generic, current;
        glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &generic);
        glGetIntegerv(GL_CURRENT_PROGRAM, &current);
        check(generic == GLint(sentinel) && current == GLint(caller_program),
            "fill compute did not restore caller program/generic SSBO");
    };
    std::vector<uint32_t> labels;
    GpuPaintFillComponentsReport report;
    check(gpu_paint_compute_fill_components(program, graph, 1u << 20, labels, report) &&
        report.readback_complete && report.labels_validated, "production connected-components dispatch");
    for (uint32_t i = 0; i < count; ++i)
        check(labels[i] == (i < chain ? 0u : i < chain+2 ? chain : chain+2), "shuffled long chain/disconnected component mismatch");
    check_caller_state();
    const auto expected = labels;
    check(!gpu_paint_compute_fill_components(program, graph, 1u, labels, report) && labels == expected,
        "budget failure published partial labels");
    auto malformed = graph; malformed.offsets[1] = UINT32_MAX;
    check(!gpu_paint_compute_fill_components(program, malformed, 1u << 20, labels, report) && labels == expected,
        "malformed CSR span accepted");
    malformed = {}; malformed.facets = {0,1}; malformed.offsets = {0,1,1}; malformed.neighbors = {1};
    malformed.validated_symmetric = true;
    malformed.topology_owner = std::make_shared<const uint8_t>(0u);
    check(!gpu_paint_compute_fill_components(program, malformed, 1u << 20, labels, report) && labels == expected,
        "generic entry trusted a directed graph carrying a production validation flag");
    check_caller_state();

    // Exercise the production owner cache rather than a test-only buffer path.
    // Tokens below model successful immutable selector topology construction.
    const std::string previous_resources = Slic3r::resources_dir();
    Slic3r::set_resources_dir(std::filesystem::path(shader_root).parent_path().parent_path().string());
    const bool previous_acceleration = gpu_paint_acceleration_enabled();
    gpu_paint_set_acceleration_enabled(true);
    GpuPaintFillComponents cached;
    graph.revision = graph.topology_revision = 1u;
    graph.states.assign(count, 0u);
    graph.validated_symmetric = true;
    graph.topology_owner = std::make_shared<const uint8_t>(0u);
    check(cached.compute(graph, 1u << 20, labels, report) && labels == expected &&
        !report.topology_gpu_reused && report.uploaded_bytes > count * sizeof(uint32_t) &&
        report.retained_gpu_bytes == report.gpu_bytes && cached.retained_gpu_bytes() == report.gpu_bytes,
        "first production fill did not retain the exact GPU topology");
    check_caller_state();
    check(cached.compute(graph, 1u << 20, labels, report) && labels == expected &&
        report.topology_gpu_reused && report.uploaded_bytes == 0u,
        "unchanged fill did not reuse topology and state buffers");
    check_caller_state();
    graph.states[chain / 2] = 2u;
    ++graph.revision;
    std::vector<uint32_t> recolored;
    check(gpu_paint_compute_fill_components(program, graph, 1u << 20, recolored, report) && recolored != expected,
        "same-state barrier fixture did not split its component");
    check(cached.compute(graph, 1u << 20, labels, report) && labels == recolored &&
        report.topology_gpu_reused && report.uploaded_bytes == count * sizeof(uint32_t),
        "color-only change rebuilt CSR or reused stale material states");
    check_caller_state();
    const auto recolored_expected = labels;
    check(!cached.compute(graph, 1u, labels, report) && labels == recolored_expected &&
        cached.retained_gpu_bytes() == 0u && report.retained_gpu_bytes == 0u,
        "reduced budget retained GPU capacity or published partial labels");
    check_caller_state();
    check(cached.compute(graph, 1u << 20, labels, report) && !report.topology_gpu_reused,
        "budget rejection failed to discard its GPU cache");
    malformed = graph; malformed.states.pop_back();
    check(!cached.compute(malformed, 1u << 20, labels, report) && labels == recolored_expected &&
        cached.retained_gpu_bytes() == 0u, "invalid states retained cache or changed labels");
    check_caller_state();

    Slic3r::TriangleSelector::FillRegionGraph alternate;
    alternate.facets = {0,1,2,3}; alternate.offsets = {0,1,2,3,4};
    alternate.neighbors = {1,0,3,2}; alternate.states = {0,0,0,0};
    alternate.revision = alternate.topology_revision = 7u;
    alternate.validated_symmetric = true;
    alternate.topology_owner = std::make_shared<const uint8_t>(0u);
    check(cached.compute(alternate, 1u << 20, labels, report) &&
        labels == std::vector<uint32_t>({0,0,2,2}), "first alternate topology mismatch");
    alternate.neighbors = {2,3,0,1};
    alternate.topology_owner = std::make_shared<const uint8_t>(0u);
    check(cached.compute(alternate, 1u << 20, labels, report) && !report.topology_gpu_reused &&
        labels == std::vector<uint32_t>({0,1,0,1}),
        "same-sized graph/revision reused another topology owner's CSR");
    check_caller_state();
    alternate.topology_owner.reset();
    check(cached.compute(alternate, 1u << 20, labels, report) && !report.topology_gpu_reused &&
        report.retained_gpu_bytes == 0u && cached.retained_gpu_bytes() == 0u &&
        labels == std::vector<uint32_t>({0,1,0,1}), "owner-less graph entered the persistent GPU cache");
    cached.release_gpu_resources();
    cached.release_gpu_resources();
    check(cached.retained_gpu_bytes() == 0u, "explicit GPU fill release is not idempotent");
    check_caller_state();

    // Every asynchronous step must leave both the published output and the
    // caller's full GL state untouched until the privately validated result.
    const auto before_async = labels;
    check(cached.compute_async_step(graph, 1u << 20, labels, report, 4096u, 1u) ==
            GpuPaintFillStepStatus::Pending && cached.has_pending_compute() &&
            report.asynchronous && labels == before_async,
        "first asynchronous fill step published partial labels");
    check_caller_state();
    const ULONGLONG cancel_deadline = GetTickCount64() + 20000u;
    while (report.upload_calls == 0u) {
        check(GetTickCount64() < cancel_deadline, "asynchronous fill upload did not progress");
        check(cached.compute_async_step(graph, 1u << 20, labels, report, 4096u, 1u) ==
                GpuPaintFillStepStatus::Pending && labels == before_async,
            "upload stage unexpectedly published asynchronous fill");
        check_caller_state();
        Sleep(1);
    }
    check(report.fence_submissions == 0u && report.fence_polls == 0u &&
            report.dispatch_calls == 0u && cached.retained_gpu_bytes() > 0u,
        "ordered allocation/upload unnecessarily waited for a GPU fence");
    cached.cancel_pending_compute();
    cached.cancel_pending_compute();
    check(!cached.has_pending_compute() && cached.retained_gpu_bytes() == 0u &&
            cached.pending_host_bytes() == 0u && labels == before_async,
        "asynchronous cancellation retained buffers or changed output");
    check_caller_state();

    const auto drain_async = [&](const Slic3r::TriangleSelector::FillRegionGraph& input,
                                 const std::vector<uint32_t>& expected_labels,
                                 uint64_t time_budget_us = 4000u, bool raw_readback = false) {
        const auto unpublished = labels;
        uint64_t uploaded = 0, upload_calls = 0, readback_bytes = 0, readback_calls = 0;
        uint64_t pending_host_peak = 0, dispatch_calls = 0;
        bool batched_progress = false;
        const ULONGLONG deadline = GetTickCount64() + 20000u;
        for (;;) {
            check(GetTickCount64() < deadline, "asynchronous fill failed to finish");
            const uint64_t prior_micro_steps = report.micro_steps;
            const auto status = raw_readback ?
                cached.compute_async_readback_step(input, 1u << 20, labels, report, 4096u, time_budget_us) :
                cached.compute_async_step(input, 1u << 20, labels, report, 4096u, time_budget_us);
            // The first call resets the report from the preceding job.
            if (report.async_steps > 1u)
                batched_progress |= report.micro_steps - prior_micro_steps > 1u;
            else
                batched_progress |= report.micro_steps > 1u;
            pending_host_peak = std::max(pending_host_peak, cached.pending_host_bytes());
            if (std::strcmp(report.reason, "allocating_labels") == 0 ||
                std::strcmp(report.reason, "initializing_labels") == 0)
                check(cached.pending_host_bytes() >= input.facets.size() * sizeof(uint32_t),
                    "private asynchronous label capacity was not accounted");
            check_caller_state();
            check(report.asynchronous && report.uploaded_bytes >= uploaded &&
                report.upload_calls >= upload_calls &&
                report.uploaded_bytes - uploaded <= (report.upload_calls - upload_calls) * 4096u,
                "batched fill exceeded its per-segment upload allowance");
            check(report.readback_bytes >= readback_bytes && report.readback_calls >= readback_calls &&
                report.readback_bytes - readback_bytes <= (report.readback_calls - readback_calls) * 4096u,
                "batched fill exceeded its per-segment readback allowance");
            check(report.fence_polls <= report.async_steps &&
                report.fence_pending_steps <= report.fence_polls,
                "asynchronous fill busy-polled within a GUI step");
            check(report.dispatch_calls >= dispatch_calls &&
                report.dispatch_calls - dispatch_calls <= 2u &&
                report.dispatch_yield_steps <= report.async_steps,
                "asynchronous fill queued an unbounded GPU burst before rendering");
            dispatch_calls = report.dispatch_calls;
            uploaded = report.uploaded_bytes; upload_calls = report.upload_calls;
            readback_bytes = report.readback_bytes; readback_calls = report.readback_calls;
            check(status != GpuPaintFillStepStatus::Failed, "asynchronous fill rejected a qualified graph");
            if (status == GpuPaintFillStepStatus::Complete) break;
            check(labels == unpublished, "pending asynchronous fill published partial labels");
            Sleep(1); // Simulate the GUI returning to its event loop between polls.
        }
        check(report.readback_complete && report.labels_validated == !raw_readback &&
            (!raw_readback || (report.label_validation_us == 0u &&
                std::strcmp(report.reason, "readback_complete") == 0)),
            "raw readback was certified or strict asynchronous validation was skipped");
        check(labels == expected_labels && !cached.has_pending_compute() &&
            cached.pending_host_bytes() == 0u && report.async_steps > 1u && report.fence_polls > 0u,
            "asynchronous fill result or job retirement mismatch");
        check(report.fence_submissions == report.rounds / 4u &&
            report.fence_submissions < report.dispatch_calls,
            "asynchronous fill fenced transfer/dispatch segments instead of status batches");
        const uint64_t node_chunks = (input.facets.size() * sizeof(uint32_t) + 4095u) / 4096u;
        check(report.status_clear_calls == report.rounds &&
            report.dispatch_calls == node_chunks * (1u + 2u * report.rounds),
            "status reset consumed compute dispatch slots or retained a stale changed word");
        check(report.readback_bytes == input.facets.size() * sizeof(uint32_t) +
                report.fence_submissions * sizeof(uint32_t) &&
            report.readback_calls == (input.facets.size() * sizeof(uint32_t) + 4095u) / 4096u +
                report.fence_submissions,
            "asynchronous fill read back an unbounded or incomplete result");
        if (time_budget_us == 1u)
            check(pending_host_peak >= input.facets.size() * sizeof(uint32_t),
                "private asynchronous label capacity was not observable/accounted");
        else
            check(batched_progress && report.micro_steps > report.async_steps &&
                    report.dispatch_yield_steps > 0u,
                "normal GUI time slice did not batch work or yield bounded GPU bursts");
    };
    // A minimal soft slice exposes intermediate private label allocation;
    // ordinary slices below exercise multiple segments and stages per call.
    drain_async(graph, recolored_expected, 1u);
    check(!report.topology_gpu_reused && report.uploaded_bytes > count * sizeof(uint32_t),
        "cold asynchronous fill did not upload its private graph");
    drain_async(graph, recolored_expected);
    check(report.topology_gpu_reused && report.uploaded_bytes == 0u,
        "warm asynchronous fill reuploaded unchanged graph or states");
    graph.states[chain / 3] = 3u;
    ++graph.revision;
    std::vector<uint32_t> async_recolored;
    check(gpu_paint_compute_fill_components(program, graph, 1u << 20, async_recolored, report),
        "asynchronous state-only reference failed");
    drain_async(graph, async_recolored);
    check(report.topology_gpu_reused && report.uploaded_bytes == count * sizeof(uint32_t),
        "asynchronous state-only fill reuploaded CSR or kept stale states");

    // The dedicated private handoff ends at full readback. It preserves all
    // nonblocking/GL-state invariants, but only the CPU helper certifies labels.
    drain_async(graph, async_recolored, 4000u, true);
    check(report.topology_gpu_reused && report.uploaded_bytes == 0u,
        "raw readback discarded valid CSR/state reuse");
    std::vector<uint32_t> worker_heads, worker_next;
    GpuPaintFillLabelIndexReport worker_report;
    check(gpu_paint_validate_fill_labels_and_build_index(graph, labels, 1u << 20,
            worker_heads, worker_next, worker_report) && worker_report.labels_validated &&
            worker_heads.size() == labels.size() && worker_next.size() == labels.size(),
        "private raw result could not be validated/indexed by the CPU worker helper");
    check_caller_state();
    // Retained input buffers after raw completion do not certify another job's
    // labels: the unchanged strict API must still perform its own validation.
    drain_async(graph, async_recolored);
    const auto async_expected = labels;
    check(cached.compute_async_step(graph, 1u << 20, labels, report, 4096u, 1u) ==
            GpuPaintFillStepStatus::Pending,
        "strict/raw mode fixture did not start");
    check(cached.compute_async_readback_step(graph, 1u << 20, labels, report, 4096u, 1u) ==
            GpuPaintFillStepStatus::Failed && std::strcmp(report.reason, "async_mode_changed") == 0 &&
            labels == async_expected && !report.labels_validated &&
            !cached.has_pending_compute() && cached.retained_gpu_bytes() == 0u,
        "strict pending job changed to a raw-result contract");
    check_caller_state();
    check(cached.compute_async_readback_step(graph, 1u << 20, labels, report, 4096u, 1u) ==
            GpuPaintFillStepStatus::Pending,
        "raw/strict mode fixture did not start");
    check(cached.compute_async_step(graph, 1u << 20, labels, report, 4096u, 1u) ==
            GpuPaintFillStepStatus::Failed && std::strcmp(report.reason, "async_mode_changed") == 0 &&
            labels == async_expected && !report.labels_validated &&
            !cached.has_pending_compute() && cached.retained_gpu_bytes() == 0u,
        "raw pending job silently became a validated-result job");
    check_caller_state();
    check(cached.compute_async_readback_step(graph, 1u << 20, labels, report, 4096u, 1u) ==
            GpuPaintFillStepStatus::Pending,
        "raw cancellation fixture did not start");
    cached.cancel_pending_compute();
    check(labels == async_expected && !cached.has_pending_compute() &&
            cached.pending_host_bytes() == 0u && cached.retained_gpu_bytes() == 0u,
        "raw cancellation retained private results or changed published labels");
    check_caller_state();
    check(cached.compute_async_step(graph, 1u << 20, labels, report, 4096u) ==
        GpuPaintFillStepStatus::Pending, "asynchronous stale-state fixture did not start");
    const ULONGLONG stale_deadline = GetTickCount64() + 20000u;
    while (report.dispatch_calls == 0u) {
        check(GetTickCount64() < stale_deadline, "asynchronous stale-state dispatch did not progress");
        check(cached.compute_async_step(graph, 1u << 20, labels, report, 4096u) ==
                GpuPaintFillStepStatus::Pending && labels == async_expected,
            "asynchronous stale-state fixture published before invalidation");
        check_caller_state();
        Sleep(1);
    }
    auto stale = graph;
    ++stale.revision;
    check(cached.compute_async_step(stale, 1u << 20, labels, report, 4096u) ==
            GpuPaintFillStepStatus::Failed && labels == async_expected &&
            !cached.has_pending_compute() && cached.retained_gpu_bytes() == 0u,
        "asynchronous fill accepted a changed state revision or leaked buffers");
    check_caller_state();
    check(cached.compute_async_step(graph, 1u << 20, labels, report, 4096u) ==
        GpuPaintFillStepStatus::Pending, "asynchronous stale-owner fixture did not start");
    stale = graph;
    stale.topology_owner = std::make_shared<const uint8_t>(0u);
    check(cached.compute_async_step(stale, 1u << 20, labels, report, 4096u) ==
            GpuPaintFillStepStatus::Failed && labels == async_expected &&
            !cached.has_pending_compute() && cached.retained_gpu_bytes() == 0u,
        "asynchronous fill accepted a changed topology owner");
    check_caller_state();
    check(cached.compute_async_step(graph, 1u << 20, labels, report, 4096u) ==
        GpuPaintFillStepStatus::Pending, "asynchronous budget fixture did not start");
    check(cached.compute_async_step(graph, (1u << 20) - 1u, labels, report, 4096u) ==
            GpuPaintFillStepStatus::Failed && labels == async_expected &&
            !cached.has_pending_compute() && cached.retained_gpu_bytes() == 0u,
        "asynchronous fill continued after its admitted budget shrank");
    check_caller_state();
    check(cached.compute_async_step(graph, 1u << 20, labels, report, 4096u) ==
        GpuPaintFillStepStatus::Pending, "asynchronous-to-synchronous fixture did not start");
    check(cached.compute(graph, 1u << 20, labels, report) && labels == async_expected &&
            !cached.has_pending_compute() && !report.asynchronous,
        "synchronous exact fill did not cancel its pending asynchronous job");
    check_caller_state();
    stale = graph; stale.topology_owner.reset();
    check(cached.compute_async_step(stale, 1u << 20, labels, report, 4096u) ==
            GpuPaintFillStepStatus::Failed && labels == async_expected &&
            !cached.has_pending_compute() && cached.retained_gpu_bytes() == 0u,
        "unqualified graph entered asynchronous production compute");
    check_caller_state();
    cached.release_gpu_resources();
    gpu_paint_set_acceleration_enabled(previous_acceleration);
    Slic3r::set_resources_dir(previous_resources);

    for (GLuint i = 0; i < 5; ++i) glBindBufferBase(GL_SHADER_STORAGE_BUFFER, i, 0);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0); glUseProgram(0);
    glDeleteBuffers(1, &sentinel); glDeleteProgram(program); glDeleteProgram(caller_program);
    check(glGetError() == GL_NO_ERROR, "fill components GL state error");
}
// Exercise the production pending-input lookup and discard at the start of
// main(). Only bypass lighting afterwards so exact color/depth is observable.
static void check_cached_pending_overlay(std::string fragment)
{
    const auto cutoff = fragment.find("    bool immediate_height =", fragment.find("void main()"));
    check(cutoff != std::string::npos, "pending overlay production probe boundary");
    fragment.resize(cutoff);
    fragment += R"(
    out_color = pending_state >= 0 ? domain_palette_color(uint(pending_state)) : vec4(1.0);
}
)";
    const GLuint program = link({compile(GL_VERTEX_SHADER, R"(#version 140
out vec3 clipping_planes_dots;
out vec4 model_pos;
centroid out vec3 gpu_paint_surface_position;
centroid out vec3 gpu_paint_surface_clipping_dots;
flat out vec3 gpu_paint_source_facet_normal;
void main() {
    gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, 0.0, 1.0);
    model_pos = gl_Position;
    gpu_paint_surface_position = model_pos.xyz;
    gpu_paint_surface_clipping_dots = vec3(1.0);
    clipping_planes_dots = vec3(1.0);
    gpu_paint_source_facet_normal = vec3(0.0, 0.0, 1.0);
})"), compile(GL_FRAGMENT_SHADER, fragment)});
    GLuint fbo = 0, color = 0, depth = 0, buffer = 0, texture = 0;
    glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenRenderbuffers(1, &color); glBindRenderbuffer(GL_RENDERBUFFER, color);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA32F, 1, 1);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, color);
    glGenRenderbuffers(1, &depth); glBindRenderbuffer(GL_RENDERBUFFER, depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, 1, 1);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
    check(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "pending overlay framebuffer");
    GLint viewport[4]{}; glGetIntegerv(GL_VIEWPORT, viewport); glViewport(0, 0, 1, 1);
    glUseProgram(program);
    glUniform1i(glGetUniformLocation(program, "gpu_paint_pending_only_draw"), 1);
    glUniform1i(glGetUniformLocation(program, "gpu_paint_use_source_mesh_buffer"), 1);
    glUniform1i(glGetUniformLocation(program, "gpu_paint_centroid_surface_position"), 1);
    glUniform1i(glGetUniformLocation(program, "facet_state_color_count"), 3);
    const GLfloat palette[] = {0,1,0,1, 1,0,0,1, 0,0,1,1};
    glUniform4fv(glGetUniformLocation(program, "facet_state_colors[0]"), 3, palette);
    glGenBuffers(1, &buffer); glBindBuffer(GL_TEXTURE_BUFFER, buffer);
    glGenTextures(1, &texture); glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_BUFFER, texture);
    glUniform1i(glGetUniformLocation(program, "gpu_pending_paint_buffer"), 0);
    std::array<float, 64> words{};
    const auto brush = [&](size_t offset, float center, float state) {
        const std::array<float, 32> record = {center,0,0,.5f, center,0,0,state,
            0,0,0,0, 0,0,0,1, 1,0,0,0, 0,1,0,0, 0,0,1,0, -1,0,0,-1};
        std::copy(record.begin(), record.end(), words.begin() + offset);
    };
    const auto draw = [&](int count, int expected) {
        glBufferData(GL_TEXTURE_BUFFER, sizeof(words), words.data(), GL_STREAM_DRAW);
        glTexBuffer(GL_TEXTURE_BUFFER, GL_RGBA32F, buffer);
        glUniform1i(glGetUniformLocation(program, "gpu_pending_paint_count"), count);
        glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LEQUAL); glDepthMask(GL_TRUE);
        glClearColor(.25f,.5f,.75f,1.f); glClearDepth(.75);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        float pixel[4]{}, z = 0;
        glReadPixels(0,0,1,1,GL_RGBA,GL_FLOAT,pixel);
        glReadPixels(0,0,1,1,GL_DEPTH_COMPONENT,GL_FLOAT,&z);
        if (expected < 0) {
            check(pixel[0] == .25f && pixel[1] == .5f && pixel[2] == .75f && std::abs(z - .75f) < 1e-6f,
                "a pending miss erased committed baseline color or depth");
        } else {
            check(std::equal(pixel, pixel + 4, palette + expected * 4) && std::abs(z - .5f) < 1e-6f,
                "pending paint/erase order or overlay depth is incorrect");
        }
    };
    draw(0, -1);
    brush(0, 4.f, 2.f); draw(1, -1);
    brush(0, 0.f, 2.f); draw(1, 2);
    // Production inverse-transpose filtering under rotation, nonuniform scale
    // and mirroring; both circle and sphere must retain source-owned depth.
    size_t overhang_cases = 0u;
    for (const float rotation : {0.f, 2.f, 3.14159265f}) {
        for (const float mirror : {-1.f, 1.f}) {
            const Eigen::Matrix3f transform = Eigen::AngleAxisf(rotation, Eigen::Vector3f::UnitY()).toRotationMatrix() *
                Eigen::Vector3f(2.f * mirror, .5f, 1.5f).asDiagonal();
            const Eigen::Vector3f world_normal = transform.inverse().transpose() * Eigen::Vector3f::UnitZ();
            for (const float angle : {0.f, 22.f, 45.f, 90.f}) {
                const float limit = -std::cos(angle * 3.14159265358979323846f / 180.f);
                for (const int circle : {0, 1}) {
                    brush(0, 0.f, 2.f);
                    words[10] = -1.f; words[11] = float(circle);
                    for (int row = 0; row < 3; ++row) {
                        for (int col = 0; col < 3; ++col) words[16 + row * 4 + col] = transform(row, col);
                        words[19 + row * 4] = row == 2 ? -1.f : 0.f;
                    }
                    words[28] = angle; words[31] = limit;
                    const bool admitted = world_normal.z() / world_normal.norm() < limit;
                    draw(1, admitted ? 2 : -1);
                    // An ineligible seed suppresses the whole queued sample,
                    // including otherwise eligible neighbours in its footprint.
                    words[31] = -1.f; draw(1, -1);
                    ++overhang_cases;
                }
            }
        }
    }
    std::cout << "Pending overhang angle/transform cases: " << overhang_cases << '\n';
    brush(0, 0.f, 2.f);
    brush(32, 0.f, 0.f); draw(2, 0); // Newer Shift erase must win, including state zero.
    brush(32, 4.f, 0.f); draw(2, 2); // An unrelated newer stroke must not hide the older preview.
    // Previously composited prefix color survives a suffix miss; paint/erase
    // replaces it in order while the source surface continues to own depth.
    const GLint pending_first = glGetUniformLocation(program, "gpu_pending_paint_first");
    check(pending_first >= 0, "incremental pending shader contract missing");
    for (const int target : {0, 1, 2}) {
        brush(0, 0.f, 2.f); draw(1, 2);
        brush(32, 4.f, float(target));
        glBufferData(GL_TEXTURE_BUFFER, sizeof(words), words.data(), GL_STREAM_DRAW);
        glTexBuffer(GL_TEXTURE_BUFFER, GL_RGBA32F, buffer);
        glUniform1i(glGetUniformLocation(program, "gpu_pending_paint_count"), 2);
        glUniform1i(pending_first, 1);
        glDepthFunc(GL_EQUAL); glDepthMask(GL_FALSE);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        float pixel[4]{}, z = 0.f;
        glReadPixels(0,0,1,1,GL_RGBA,GL_FLOAT,pixel);
        check(std::equal(pixel, pixel+4, palette+8), "suffix miss lost previously composited paint");
        brush(32, 0.f, float(target));
        glBufferData(GL_TEXTURE_BUFFER, sizeof(words), words.data(), GL_STREAM_DRAW);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glReadPixels(0,0,1,1,GL_RGBA,GL_FLOAT,pixel);
        glReadPixels(0,0,1,1,GL_DEPTH_COMPONENT,GL_FLOAT,&z);
        check(std::equal(pixel, pixel+4, palette+target*4) && std::abs(z-.5f)<1e-6f,
            "suffix paint/erase must replace prefix color without changing source depth");
        glUniform1i(pending_first, 0);
    }
    // Verify that the differential probes distinguish independent rejection
    // rules and cannot change either the visible color or cached depth.
    const GLint probe_mode = glGetUniformLocation(program, "gpu_paint_pending_probe_mode");
    check(probe_mode >= 0, "pending coverage diagnostic shader contract missing");
    GLuint probe_query = 0; glGenQueries(1, &probe_query);
    const auto coverage = [&](int mode, GLenum depth_func, int count, GLuint expected) {
        glBufferData(GL_TEXTURE_BUFFER, sizeof(words), words.data(), GL_STREAM_DRAW);
        glTexBuffer(GL_TEXTURE_BUFFER, GL_RGBA32F, buffer);
        glUniform1i(glGetUniformLocation(program, "gpu_pending_paint_count"), count);
        glUniform1i(probe_mode, mode);
        glDepthMask(GL_TRUE); glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);
        glClearColor(.25f,.5f,.75f,1.f); glClearDepth(.75);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glDepthMask(GL_FALSE); glColorMask(GL_FALSE,GL_FALSE,GL_FALSE,GL_FALSE);
        glDepthFunc(depth_func);
        glBeginQuery(GL_SAMPLES_PASSED, probe_query);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glEndQuery(GL_SAMPLES_PASSED);
        GLuint samples = 0; glGetQueryObjectuiv(probe_query, GL_QUERY_RESULT, &samples);
        check(samples == expected, "pending differential counter did not isolate the rejection rule");
        float pixel[4]{}, z = 0.f;
        glReadPixels(0,0,1,1,GL_RGBA,GL_FLOAT,pixel);
        glReadPixels(0,0,1,1,GL_DEPTH_COMPONENT,GL_FLOAT,&z);
        check(pixel[0] == .25f && pixel[1] == .5f && pixel[2] == .75f &&
            std::abs(z-.75f) < 1e-6f, "diagnostic probe wrote color/depth");
    };
    brush(0, 0.f, 0.f);
    // Wrong conservative bound excludes a brush which really contains the point.
    const std::array<float,32> bad_bound{4,4,4,1, 5,5,5,0, 0,0,0,3, 0,0,0,0,
                                        1,0,0,0, 0,1,0,0, 0,0,1,0, -1,0,0,-1};
    std::copy(bad_bound.begin(),bad_bound.end(),words.begin()+32);
    coverage(0,GL_LEQUAL,2,0); coverage(1,GL_LEQUAL,2,1); coverage(2,GL_LEQUAL,2,0);
    // The source normal is +Z; this circle's frozen direction rejects it.
    words[10]=1.f; words[11]=1.f; words[27]=1.f;
    coverage(0,GL_LEQUAL,1,0); coverage(1,GL_LEQUAL,1,0); coverage(2,GL_LEQUAL,1,1);
    brush(0,0.f,0.f);
    coverage(0,GL_EQUAL,1,0); coverage(0,GL_LEQUAL,1,1);
    coverage(3,GL_LESS,0,1); // Geometry probe deliberately ignores absent input.
    glUniform1i(probe_mode,0);
    glDepthMask(GL_TRUE); glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);
    glDeleteQueries(1,&probe_query);
    glDisable(GL_DEPTH_TEST); glDepthFunc(GL_LESS); glClearDepth(1.0); glClearColor(0,0,0,0);
    glUseProgram(0); glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    glDeleteTextures(1,&texture); glDeleteBuffers(1,&buffer);
    glDeleteRenderbuffers(1,&color); glDeleteRenderbuffers(1,&depth);
    glDeleteFramebuffers(1,&fbo); glDeleteProgram(program);
    check(glGetError() == GL_NO_ERROR, "pending overlay GL error");
}

// Use the production source-facet vertex path and circle eligibility, including
// cached multisample depth. The previous 1-pixel synthetic vertex probe could
// not expose a replacement using a different normal/raster path from its base.
static void check_source_pending_msaa(const std::string& vertex, std::string fragment)
{
    const auto cutoff = fragment.find("    bool immediate_height =", fragment.find("void main()"));
    check(cutoff != std::string::npos, "source pending probe boundary");
    fragment.resize(cutoff);
    fragment += "    out_color = pending_state >= 0 ? domain_palette_color(uint(pending_state)) : uniform_color;\n}\n";
    const GLuint program = link({compile(GL_VERTEX_SHADER, vertex), compile(GL_FRAGMENT_SHADER, fragment)});
    glUseProgram(program);
    const auto ui = [&](const char* name, GLint value) { glUniform1i(glGetUniformLocation(program, name), value); };
    const float identity[16]{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    for (const char* name : {"view_model_matrix", "projection_matrix", "volume_world_matrix"})
        glUniformMatrix4fv(glGetUniformLocation(program, name), 1, GL_FALSE, identity);
    glUniform2f(glGetUniformLocation(program, "z_range"), -10.f, 10.f);
    glUniform4f(glGetUniformLocation(program, "clipping_plane"), 0.f, 0.f, 0.f, 1.f);
    glUniform4f(glGetUniformLocation(program, "uniform_color"), .25f, .5f, .75f, 1.f);
    const float palette[12]{0,1,0,1, 1,0,0,1, 0,0,1,1};
    ui("facet_state_color_count", 3);
    glUniform4fv(glGetUniformLocation(program, "facet_state_colors[0]"), 3, palette);
    ui("gpu_paint_use_source_mesh_buffer", 1);
    check(glGetUniformLocation(program, "gpu_paint_centroid_surface_position") >= 0,
        "covered source position shader contract missing");
    ui("gpu_paint_centroid_surface_position", 1);
    ui("gpu_pending_paint_buffer", 0);
    ui("gpu_paint_source_position_buffer", 1);
    ui("gpu_paint_source_facet_index_buffer", 2);
    ui("gpu_paint_source_facet_normal_buffer", 3);
    for (const char* name : {"gpu_paint_root_display_buffer", "gpu_paint_committed_active_root_buffer",
            "persistent_hierarchy_cow_override_buffer", "persistent_hierarchy_cow_parent_override_buffer",
            "persistent_hierarchy_root_buffer", "persistent_hierarchy_child_buffer", "persistent_hierarchy_slot_buffer",
            "facet_state_buffer", "domain_facet_desc_buffer", "domain_cell_state_buffer"})
        ui(name, 2); // Active uint samplers must not alias the float input unit.
    // Many source triangles are narrower than one MSAA pixel, as on the
    // cylinder sides. Shared edges must not leave old material samples behind.
    std::vector<float> positions, normal;
    std::vector<uint32_t> indices;
    for (uint32_t i = 0; i < 720u; ++i) {
        const float left = -1.f + 2.f * float(i) / 720.f;
        const float right = -1.f + 2.f * float(i + 1u) / 720.f;
        positions.insert(positions.end(), {left,-1,0, right,-1,0, right,1,0, left,1,0});
        const uint32_t first = i * 4u;
        indices.insert(indices.end(), {first,first+1u,first+2u, first,first+2u,first+3u});
        normal.insert(normal.end(), {0,0,1, 0,0,1});
    }
    const GLsizei front_vertices = GLsizei(indices.size());
    // A steep rear face lies entirely behind the visible source surface, but
    // its slope offset (-1,-1) can move its leftmost depth samples in front.
    // It faces away from the circle and must never become the visible owner
    // just because height paint made it an explicit root (culling is off).
    const uint32_t rear = uint32_t(positions.size() / 3u);
    positions.insert(positions.end(), {-1,-1,.01f, 1,-1,.81f, 1,1,.81f, -1,1,.01f});
    indices.insert(indices.end(), {rear,rear+2u,rear+1u, rear,rear+3u,rear+2u});
    normal.insert(normal.end(), {.4f,0,-1, .4f,0,-1});
    // Frozen circle covers the front; no derivative-based normal. Keep the
    // edge far away so this probes depth ownership, not brush-boundary AA.
    const std::array<float,64> initial_circle_words{0,0,0,4.f, 0,0,0,0, 0,0,-1,1, 0,0,0,1,
                    1,0,0,0, 0,1,0,0, 0,0,1,-1, -1,0,0,-1,
                    -.5f,-1,-10,1, .75f,1,10,0, 0,0,0,3, 0,0,0,0,
                    1,0,0,0, 0,1,0,0, 0,0,1,0, -1,0,0,-1};
    float words[64]{};
    std::copy(initial_circle_words.begin(), initial_circle_words.end(), words);
    // Spatial chunk order need not match source IDs. Reverse the entire map
    // so a missing remap cannot silently pass a contiguous-facet fixture.
    std::vector<uint32_t> chunk_facets(indices.size()/3u);
    for (size_t i = 0; i < chunk_facets.size(); ++i)
        chunk_facets[i] = uint32_t(chunk_facets.size()-1u-i);
    ui("gpu_paint_committed_active_root_buffer", 4);
    GLuint buffers[5]{}, textures[5]{};
    glGenBuffers(5, buffers); glGenTextures(5, textures);
    const void* data[5]{words, positions.data(), indices.data(), normal.data(), chunk_facets.data()};
    const GLsizeiptr sizes[5]{sizeof(words), GLsizeiptr(positions.size()*sizeof(float)),
        GLsizeiptr(indices.size()*sizeof(uint32_t)), GLsizeiptr(normal.size()*sizeof(float)),
        GLsizeiptr(chunk_facets.size()*sizeof(uint32_t))};
    const GLenum formats[5]{GL_RGBA32F, GL_R32F, GL_R32UI, GL_RGB32F, GL_R32UI};
    for (int i = 0; i < 5; ++i) {
        glActiveTexture(GL_TEXTURE0 + i); glBindTexture(GL_TEXTURE_BUFFER, textures[i]);
        glBindBuffer(GL_TEXTURE_BUFFER, buffers[i]);
        glBufferData(GL_TEXTURE_BUFFER, sizes[i], data[i], GL_STATIC_DRAW);
        glTexBuffer(GL_TEXTURE_BUFFER, formats[i], buffers[i]);
    }
    GLint max_samples = 0, viewport[4]{};
    glGetIntegerv(GL_MAX_SAMPLES, &max_samples); glGetIntegerv(GL_VIEWPORT, viewport);
    glDisable(GL_BLEND); glEnable(GL_DEPTH_TEST); glDepthMask(GL_TRUE); glEnable(GL_MULTISAMPLE);
    glDisable(GL_CULL_FACE); glDisable(GL_POLYGON_OFFSET_FILL);
    for (int samples : {1, std::min(4, std::max(1, max_samples))}) {
        // Height/miss cases mutate the records; each sample count starts from the frozen circle.
        std::copy(initial_circle_words.begin(), initial_circle_words.end(), words);
        GLuint fbos[3]{}, colors[3]{}, depths[3]{};
        glGenFramebuffers(3, fbos); glGenRenderbuffers(3, colors); glGenRenderbuffers(3, depths);
        for (int i = 0; i < 3; ++i) {
            glBindFramebuffer(GL_FRAMEBUFFER, fbos[i]);
            glBindRenderbuffer(GL_RENDERBUFFER, colors[i]);
            if (i < 2 && samples > 1) glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_RGBA32F, 16, 16);
            else glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA32F, 16, 16);
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, colors[i]);
            glBindRenderbuffer(GL_RENDERBUFFER, depths[i]);
            if (i < 2 && samples > 1) glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_DEPTH_COMPONENT24, 16, 16);
            else glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, 16, 16);
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depths[i]);
            check(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "source pending MSAA framebuffer");
        }
        glViewport(0,0,16,16);
        const auto blit = [&](int from, int to, GLbitfield mask = GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT) {
            glBindFramebuffer(GL_READ_FRAMEBUFFER, fbos[from]); glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbos[to]);
            glBlitFramebuffer(0,0,16,16,0,0,16,16,mask,GL_NEAREST);
        };
        for (bool cached : {false, true}) {
            for (bool surface_depth : {false, true}) {
                for (int target : {2, 0, -1}) {
                    glBindFramebuffer(GL_FRAMEBUFFER, fbos[0]);
                    glDisable(GL_POLYGON_OFFSET_FILL); glDepthMask(GL_TRUE);
                    glClearColor(.8f,0.f,.8f,1.f); glClearDepth(1.);
                    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
                    ui("gpu_pending_paint_count", 0); ui("gpu_paint_pending_only_draw", 0);
                    glUniform4f(glGetUniformLocation(program, "uniform_color"), .25f,.5f,.75f,1.f);
                    // The entire source mesh establishes depth, independent of
                    // which facets happen to have committed material records.
                    glDepthFunc(GL_LESS); glDrawArrays(GL_TRIANGLES,0,GLsizei(indices.size()));
                    // Foreground geometry belonging to the surrounding scene
                    // must survive both the cache and the material passes.
                    glEnable(GL_SCISSOR_TEST); glScissor(12,0,4,16);
                    glClearColor(.5f,.5f,.5f,1.f); glClearDepth(.25);
                    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
                    glDisable(GL_SCISSOR_TEST);
                    glDepthFunc(surface_depth ? GL_EQUAL : GL_LESS);
                    glDepthMask(surface_depth ? GL_FALSE : GL_TRUE);
                    if (!surface_depth) {
                        glEnable(GL_POLYGON_OFFSET_FILL); glPolygonOffset(-1.f,-1.f);
                    }
                    // Several independent material draws stand for sparse
                    // committed roots / paged ranges over the same surface.
                    glDrawArrays(GL_TRIANGLES,0,front_vertices);
                    glUniform4f(glGetUniformLocation(program, "uniform_color"), 1.f,0.f,0.f,1.f);
                    glDrawArrays(GL_TRIANGLES,front_vertices,6);
                    if (cached) { blit(0,1); blit(1,0); }
                    glBindFramebuffer(GL_FRAMEBUFFER, fbos[0]);
                    words[0] = words[4] = target < 0 ? 8.f : 0.f;
                    words[7] = float(std::max(0,target));
                    glBindBuffer(GL_TEXTURE_BUFFER, buffers[0]); glBufferSubData(GL_TEXTURE_BUFFER,0,sizeof(words),words);
                    ui("gpu_pending_paint_count", 1); ui("gpu_paint_pending_only_draw", 1);
                    glDepthFunc(surface_depth ? GL_EQUAL : GL_LEQUAL);
                    glDrawArrays(GL_TRIANGLES,0,GLsizei(indices.size()));
                    blit(0,2); glBindFramebuffer(GL_READ_FRAMEBUFFER,fbos[2]);
                    float colors_read[16*16*4]{}, depths_read[16*16]{};
                    glReadPixels(0,0,16,16,GL_RGBA,GL_FLOAT,colors_read);
                    glReadPixels(0,0,16,16,GL_DEPTH_COMPONENT,GL_FLOAT,depths_read);
                    if (!surface_depth) {
                        // Positive counterexample: the old cached material
                        // depth keeps a rear red sample in a front-face erase.
                        const float* left = colors_read + (8*16)*4;
                        check(left[0] > (target < 0 ? .26f : .01f),
                            "slope-offset reference did not expose the occluded material");
                    } else {
                        const float base[4]{.25f,.5f,.75f,1.f}, occluder[4]{.5f,.5f,.5f,1.f};
                        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
                            const float* expected = x >= 12 ? occluder : (target < 0 ? base : palette + target*4);
                            const float* actual = colors_read + (y*16+x)*4;
                            if (!std::equal(actual, actual + 4, expected)) {
                                std::cerr << "source_pending_msaa samples=" << samples << " cached=" << cached
                                    << " surface_depth=" << surface_depth << " target=" << target
                                    << " x=" << x << " y=" << y << std::hexfloat
                                    << " actual=" << actual[0] << ',' << actual[1] << ',' << actual[2] << ',' << actual[3]
                                    << " expected=" << expected[0] << ',' << expected[1] << ',' << expected[2] << ',' << expected[3]
                                    << " depth=" << depths_read[y*16+x] << std::defaultfloat << '\n';
                                const GLenum draw_error = glGetError();
                                const GLint root_sampler = glGetUniformLocation(program, "gpu_paint_root_display_buffer");
                                const GLint pending_sampler = glGetUniformLocation(program, "gpu_pending_paint_buffer");
                                GLint root_unit = -1, pending_unit = -1, valid = GL_FALSE;
                                if (root_sampler >= 0) glGetUniformiv(program, root_sampler, &root_unit);
                                if (pending_sampler >= 0) glGetUniformiv(program, pending_sampler, &pending_unit);
                                glValidateProgram(program);
                                glGetProgramiv(program, GL_VALIDATE_STATUS, &valid);
                                char info[1024]{};
                                glGetProgramInfoLog(program, sizeof(info), nullptr, info);
                                std::cerr << "source_pending_msaa draw_error=" << draw_error
                                    << " validate=" << valid << " root_sampler=" << root_sampler
                                    << " root_unit=" << root_unit << " pending_unit=" << pending_unit
                                    << " program_info=" << info << '\n';
                            }
                            check(std::equal(actual,actual+4,expected),
                                "direct/cached paint or erase left old samples or painted the occluder");
                            check(std::abs(depths_read[y*16+x] - (x >= 12 ? .25f : .5f)) < 1e-6f,
                                "a material pass changed source/occluder depth");
                        }
                    }
                }
            }
        }
        // Cached depth is deliberately unequal in either direction. This is
        // the contract failure measured on the boat, not an emulation of a
        // particular driver's depth transfer. Current-frame depth must work
        // even when loosening EQUAL to LEQUAL would still reject the fragment.
        check(glGetUniformLocation(program, "gpu_paint_source_depth_only") >= 0,
              "source depth-only shader contract missing");
        check(glGetUniformLocation(program, "gpu_paint_indexed_source_depth") >= 0 &&
              glGetUniformLocation(program, "gpu_paint_chunk_source_draw") >= 0,
              "indexed/chunk source shader contract missing");
        for (int depth_mode : {0,1,2}) { // full reference, indexed, regional chunk map
        for (int primitive : {0,1,2}) { // circle, sphere, height
            for (float cached_depth : {.49999f, .50001f}) {
                for (int target : {2, 0, -1}) {
                    glBindFramebuffer(GL_FRAMEBUFFER, fbos[0]);
                    glDepthMask(GL_TRUE); glDepthFunc(GL_LESS);
                    glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);
                    glDisable(GL_POLYGON_OFFSET_FILL); glDisable(GL_SCISSOR_TEST);
                    glClearColor(.8f,0.f,.8f,1.f); glClearDepth(1.);
                    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
                    ui("gpu_pending_paint_count",0); ui("gpu_paint_pending_only_draw",0);
                    glUniform4f(glGetUniformLocation(program, "uniform_color"),1.f,0.f,0.f,1.f);
                    glDrawArrays(GL_TRIANGLES,0,GLsizei(indices.size()));
                    glEnable(GL_SCISSOR_TEST); glScissor(12,0,4,16);
                    glClearColor(.5f,.5f,.5f,1.f); glClearDepth(.25);
                    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
                    glDisable(GL_SCISSOR_TEST);
                    blit(0,1);
                    glBindFramebuffer(GL_FRAMEBUFFER,fbos[1]);
                    glEnable(GL_SCISSOR_TEST); glScissor(0,0,12,16);
                    glClearDepth(cached_depth); glClear(GL_DEPTH_BUFFER_BIT);
                    glDisable(GL_SCISSOR_TEST);
                    words[0] = words[4] = target < 0 ? 8.f : 0.f;
                    words[2] = primitive == 2 ? (target < 0 ? 8.f : -1.f) : 0.f;
                    words[3] = primitive == 2 ? 2.f : 4.f;
                    words[11] = primitive == 2 ? 2.f : (primitive == 1 ? 0.f : 1.f);
                    words[7] = float(std::max(0,target));
                    glBindBuffer(GL_TEXTURE_BUFFER,buffers[0]); glBufferSubData(GL_TEXTURE_BUFFER,0,sizeof(words),words);
                    ui("gpu_pending_paint_count",depth_mode == 2 ? 2 : 1); ui("gpu_paint_pending_only_draw",1);
                    // Reference: copying unequal depth then using EQUAL retains red.
                    blit(1,0); glBindFramebuffer(GL_FRAMEBUFFER,fbos[0]);
                    glDepthMask(GL_FALSE); glDepthFunc(GL_EQUAL);
                    glDrawArrays(GL_TRIANGLES,0,GLsizei(indices.size()));
                    blit(0,2); glBindFramebuffer(GL_READ_FRAMEBUFFER,fbos[2]);
                    float reference[4]{}; glReadPixels(8,8,1,1,GL_RGBA,GL_FLOAT,reference);
                    check(reference[0]==1.f && reference[1]==0.f && reference[2]==0.f,
                          "unequal cached depth did not expose an old-color reference");

                    // New frame: surrounding scene depth is kept; only cache COLOR
                    // is restored. No clearing/repairing of cached model depth.
                    glBindFramebuffer(GL_FRAMEBUFFER,fbos[0]); glDepthMask(GL_TRUE);
                    glClearDepth(1.); glClear(GL_DEPTH_BUFFER_BIT);
                    glEnable(GL_SCISSOR_TEST); glScissor(12,0,4,16);
                    glClearDepth(.25); glClear(GL_DEPTH_BUFFER_BIT);
                    glDisable(GL_SCISSOR_TEST);
                    blit(1,0,GL_COLOR_BUFFER_BIT); glBindFramebuffer(GL_FRAMEBUFFER,fbos[0]);
                    if (depth_mode == 2) {
                        glBindFramebuffer(GL_READ_FRAMEBUFFER,fbos[1]);
                        glBlitFramebuffer(0,0,4,16,0,0,4,16,GL_DEPTH_BUFFER_BIT,GL_NEAREST);
                        glBlitFramebuffer(14,0,16,16,14,0,16,16,GL_DEPTH_BUFFER_BIT,GL_NEAREST);
                        glBindFramebuffer(GL_FRAMEBUFFER,fbos[0]);
                        glEnable(GL_SCISSOR_TEST); glScissor(4,0,10,16);
                    }
                    glDepthFunc(GL_LESS); glColorMask(GL_FALSE,GL_FALSE,GL_FALSE,GL_FALSE);
                    glEnable(GL_SAMPLE_ALPHA_TO_COVERAGE);
                    ui("gpu_paint_source_depth_only",1);
                    // Leave pending-only/missing input set: the early return must
                    // still establish the entire clipped source surface.
                    const GLint regional_first[2]{0, (2+(720-630)*2)*3};
                    const GLsizei regional_count[2]{6, (630-180)*6};
                    if (depth_mode == 1) {
                        ui("gpu_paint_indexed_source_depth",1);
                        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER,buffers[2]);
                        glDrawElements(GL_TRIANGLES,GLsizei(indices.size()),GL_UNSIGNED_INT,nullptr);
                        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER,0);
                        ui("gpu_paint_indexed_source_depth",0);
                    } else if (depth_mode == 2) {
                        ui("gpu_paint_chunk_source_draw",1);
                        glMultiDrawArrays(GL_TRIANGLES,regional_first,regional_count,2);
                    } else glDrawArrays(GL_TRIANGLES,0,GLsizei(indices.size()));
                    ui("gpu_paint_source_depth_only",0);
                    glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
                    glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);
                    glDepthMask(GL_FALSE); glDepthFunc(GL_EQUAL);
                    if (depth_mode == 2)
                        glMultiDrawArrays(GL_TRIANGLES,regional_first,regional_count,2);
                    else glDrawArrays(GL_TRIANGLES,0,GLsizei(indices.size()));
                    ui("gpu_paint_chunk_source_draw",0);
                    glDisable(GL_SCISSOR_TEST);
                    blit(0,2); glBindFramebuffer(GL_READ_FRAMEBUFFER,fbos[2]);
                    float colors_read[16*16*4]{}, depths_read[16*16]{};
                    glReadPixels(0,0,16,16,GL_RGBA,GL_FLOAT,colors_read);
                    glReadPixels(0,0,16,16,GL_DEPTH_COMPONENT,GL_FLOAT,depths_read);
                    for (int y=0;y<16;++y) for (int x=0;x<16;++x) {
                        const float old_color[4]{1,0,0,1}, occluder[4]{.5f,.5f,.5f,1.f};
                        const bool outside_region = depth_mode == 2 && (x < 4 || x >= 14);
                        const float* expected=x>=12 ? occluder : target<0 || outside_region ? old_color : palette+target*4;
                        check(std::equal(colors_read+(y*16+x)*4,colors_read+(y*16+x+1)*4,expected),
                              "fresh source depth lost paint/erase/miss/scene visibility");
                        check(std::abs(depths_read[y*16+x]-(x>=12 ? .25f : outside_region ? cached_depth : .5f))<1e-6f,
                              "source refresh did not preserve scene/source depth");
                    }
                }
            }
        }
        }
        if (samples > 1) {
            glBindFramebuffer(GL_FRAMEBUFFER, fbos[0]);
            GLint actual_samples = 0; glGetIntegerv(GL_SAMPLES, &actual_samples);
            std::vector<float> sample_x;
            for (int s = 0; s < actual_samples; ++s) {
                float xy[2]{}; glGetMultisamplefv(GL_SAMPLE_POSITION, GLuint(s), xy);
                sample_x.push_back(xy[0]);
            }
            // Cover actual MSAA sample locations with steep, narrow columns,
            // leaving the pixel centre outside every column. At the covered
            // points z is in [-.5,.5]; smooth centre interpolation extrapolates
            // far beyond the mesh bounds. The prior planar/sliver fixture never
            // exercised this because its depth was constant across each face.
            positions.clear(); indices.clear(); normal.clear();
            std::vector<float> columns;
            int covered_samples = 0;
            for (float sx : sample_x) {
                if (std::abs(sx - .5f) < 1e-6f) continue;
                ++covered_samples;
                if (std::any_of(columns.begin(), columns.end(),
                        [&](float other) { return std::abs(sx-other) < 1e-6f; })) continue;
                columns.push_back(sx);
                float half_width = std::min(.01f, std::abs(sx-.5f) / 16.f);
                for (float other : sample_x)
                    if (std::abs(other-sx) > 1e-6f)
                        half_width = std::min(half_width, std::abs(other-sx) / 4.f);
                const float left = 2.f*(8.f+sx-half_width)/16.f - 1.f;
                const float right = 2.f*(8.f+sx+half_width)/16.f - 1.f;
                const uint32_t first = uint32_t(positions.size()/3u);
                positions.insert(positions.end(), {left,-1,-.5f, right,-1,.5f,
                    right,1,.5f, left,1,-.5f});
                indices.insert(indices.end(), {first,first+1u,first+2u, first,first+2u,first+3u});
                normal.insert(normal.end(), {-1,0,right-left, -1,0,right-left});
            }
            check(covered_samples > 0, "MSAA pattern lacks a non-centre sliver sample");
            const void* geometry[3]{positions.data(),indices.data(),normal.data()};
            const GLsizeiptr geometry_bytes[3]{GLsizeiptr(positions.size()*sizeof(float)),
                GLsizeiptr(indices.size()*sizeof(uint32_t)), GLsizeiptr(normal.size()*sizeof(float))};
            for (int i = 0; i < 3; ++i) {
                glBindBuffer(GL_TEXTURE_BUFFER,buffers[i+1]);
                glBufferData(GL_TEXTURE_BUFFER,geometry_bytes[i],geometry[i],GL_STATIC_DRAW);
            }
            // One brush followed by its conservative group header. The group
            // depth bound is valid for every covered source point, but not for
            // an extrapolated pixel-centre point outside the source triangle.
            float bounded_words[64]{0,0,0,4, 0,0,0,0, 0,0,-1,1, 0,0,0,1,
                1,0,0,0, 0,1,0,0, 0,0,1,-1, -1,0,0,-1,
                -1,-1,-1,1, 1,1,1,0, 0,0,0,3, 0,0,0,0,
                1,0,0,0, 0,1,0,0, 0,0,1,0, -1,0,0,-1};
            for (int primitive : {0,1,2,3}) { // grouped circle, sphere, height, clipped circle
                for (int target : {2,0}) {
                    glBindFramebuffer(GL_FRAMEBUFFER,fbos[0]);
                    glDisable(GL_POLYGON_OFFSET_FILL); glDepthMask(GL_TRUE);
                    glClearColor(1,0,0,1); glClearDepth(1.);
                    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
                    ui("gpu_paint_centroid_surface_position",1);
                    ui("gpu_pending_paint_count",0); ui("gpu_paint_pending_only_draw",0);
                    glUniform4f(glGetUniformLocation(program,"uniform_color"),1,0,0,1);
                    glUniform2f(glGetUniformLocation(program,"z_range"),
                        primitive == 3 ? -1.f : -1e6f, primitive == 3 ? 1.f : 1e6f);
                    glDepthFunc(GL_LESS); glDrawArrays(GL_TRIANGLES,0,GLsizei(indices.size()));
                    blit(0,1);
                    bounded_words[2] = primitive == 2 ? -1.f : 0.f;
                    bounded_words[3] = primitive == 2 ? 2.f : 4.f;
                    bounded_words[7] = float(target);
                    bounded_words[11] = primitive == 2 ? 2.f : (primitive == 1 ? 0.f : 1.f);
                    glBindBuffer(GL_TEXTURE_BUFFER,buffers[0]);
                    glBufferData(GL_TEXTURE_BUFFER,sizeof(bounded_words),bounded_words,GL_STREAM_DRAW);
                    for (int covered : {0,1}) {
                        blit(1,0); glBindFramebuffer(GL_FRAMEBUFFER,fbos[0]);
                        ui("gpu_paint_centroid_surface_position",covered);
                        ui("gpu_pending_paint_count",primitive == 0 ? 2 : 1);
                        ui("gpu_paint_pending_only_draw",1);
                        // Both comparisons retain v4's identical read-only
                        // geometric depth. Only the interpolation policy differs.
                        glDepthFunc(GL_EQUAL); glDepthMask(GL_FALSE);
                        glDrawArrays(GL_TRIANGLES,0,GLsizei(indices.size()));
                        blit(0,2); glBindFramebuffer(GL_READ_FRAMEBUFFER,fbos[2]);
                        float pixel[4]{}; glReadPixels(8,8,1,1,GL_RGBA,GL_FLOAT,pixel);
                        const float fraction = float(covered_samples)/float(actual_samples);
                        const float expected[4]{1.f-fraction,target == 0 ? fraction : 0.f,
                            target == 2 ? fraction : 0.f,1.f};
                        if (!covered) {
                            // Some drivers already choose an in-primitive
                            // interpolation location without centroid. Record
                            // the old-path counterexample where it manifests;
                            // only the covered-point contract is mandatory.
                            std::cout << "MSAA centre reference primitive=" << primitive
                                << " target=" << target << " retained_red=" << pixel[0]
                                << " covered_expected_red=" << expected[0] << '\n';
                        } else {
                            for (int c = 0; c < 4; ++c)
                                check(std::abs(pixel[c]-expected[c]) < 1e-5f,
                                    "covered-point preview lost samples to bounds/shape/clipping rejection");
                        }
                    }
                }
            }
            ui("gpu_paint_centroid_surface_position",1);
        }
        glDepthMask(GL_TRUE); glDisable(GL_POLYGON_OFFSET_FILL); glPolygonOffset(0.f,0.f);
        glBindFramebuffer(GL_FRAMEBUFFER,0);
        glDeleteFramebuffers(3,fbos); glDeleteRenderbuffers(3,colors); glDeleteRenderbuffers(3,depths);
    }
    glViewport(viewport[0],viewport[1],viewport[2],viewport[3]);
    glDisable(GL_DEPTH_TEST); glDepthFunc(GL_LESS); glClearDepth(1.); glClearColor(0,0,0,0);
    glUseProgram(0); glActiveTexture(GL_TEXTURE0);
    glDeleteTextures(5,textures); glDeleteBuffers(5,buffers); glDeleteProgram(program);
    check(glGetError() == GL_NO_ERROR, "source pending MSAA GL error");
}

#ifdef GPU_PAINT_TEST_WORKING_RUNTIME
void test_sealed_brush_residency(GLuint program, GLuint publish_program);
void test_cow_admission_floor(GLuint program, GLuint publish_program);
void test_working_archive_runtime(GLuint program, GLuint publish_program);
void test_frozen_brush_input_runtime(GLuint program, GLuint publish_program);
void test_brush_work_suspend(GLuint program, GLuint publish_program);
void test_brush_tail_work_guards(GLuint program, GLuint publish_program);
void test_archive_worker_recovery(GLuint program, GLuint publish_program);
void test_page_fill_session_implicit_default(GLuint program, GLuint publish_program);
void test_paged_store_runtime(GLuint program, GLuint publish_program);
void test_height_mesh_runtime(GLuint program, GLuint publish_program, const char* stl, double fraction, const char* drag = nullptr);
void test_cone_penup_mesh_runtime(GLuint program, GLuint publish_program, const char* output);
void test_brush_page_fill_runtime(GLuint program, GLuint publish_program, const char* output);
void test_height_triangle_runtime(GLuint program, GLuint publish_program, const char* output, const char* resources);
void test_height_private_scratch_runtime(GLuint work, GLuint publish, const char* output);
void test_clipped_fill_runtime(GLuint work, GLuint publish, const char* output, const char* resources);
void test_imported_origin_history_runtime(GLuint work, GLuint publish, const char* output, const char* resources);
void test_actual_source_camera_runtime(GLuint work, GLuint publish, const char* output, const char* resources);
void test_region_span_performance_runtime(GLuint program, GLuint publish_program, const char* output);
void test_large_brush_performance_runtime(GLuint work, GLuint publish, const char* metrics, bool red_only);
void test_current_page_large_cost_runtime(GLuint work, GLuint publish, const char* config);
void test_actual_large_brush_runtime(GLuint work, GLuint publish, const char* model_path, const char* metrics);
void test_actual_large_brush_geometry_runtime(GLuint work, GLuint publish, const char* model_path, const char* metrics);
void test_actual_large_height_erase_runtime(GLuint work, GLuint publish, const char* asset_path, const char* metrics);
void test_height_work_schedule_invariance(GLuint program, GLuint publish_program);
void test_height_replay_public_lifetime(GLuint program, GLuint publish_program);
void test_height_retired_history_invariance(GLuint program, GLuint publish_program);
void test_height_retired_uniform_origin_invariance(GLuint program, GLuint publish_program);
void test_height_retired_mixed_origin_invariance(GLuint program, GLuint publish_program);
void test_height_replay_program_replacement(GLuint program, GLuint replacement_program, GLuint publish_program);
void test_height_replay_post_seed_quota_recovery(GLuint program, GLuint publish_program);
void test_adaptive_height(GLuint work, GLuint red, GLuint publish);
void test_adaptive_stroke_replacement(GLuint work, GLuint publish);
void test_ordered_precision_rejection(GLuint work, GLuint publish);
void test_height_bound_real_work_three_cases(GLuint work, GLuint publish);
void test_adaptive_ordered_brush(GLuint work, GLuint publish);
void test_height_assignment_precision(GLuint program, GLuint reference, GLuint publish_program);
#endif
// Exercise the actual indexed body shader: guides must not change geometry,
// depth or distant colors, and hiding a guide must restore the exact baseline.
static void check_indexed_height_hover(const std::string& vertex, const std::string& fragment,
    const std::string& mixed_vertex, const std::string& mixed_fragment)
{
    const GLuint program = link({compile(GL_VERTEX_SHADER, vertex), compile(GL_FRAGMENT_SHADER, fragment)});
    GLint old_fbo = 0, old_viewport[4]{};
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &old_fbo);
    glGetIntegerv(GL_VIEWPORT, old_viewport);
    GLuint fbo = 0, color = 0, depth = 0, buffers[3]{}, normal_texture = 0;
    glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenTextures(1, &color); glBindTexture(GL_TEXTURE_2D, color);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, 32, 32, 0, GL_RGBA, GL_FLOAT, nullptr);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
    glGenRenderbuffers(1, &depth); glBindRenderbuffer(GL_RENDERBUFFER, depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, 32, 32);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
    glDrawBuffer(GL_COLOR_ATTACHMENT0); glReadBuffer(GL_COLOR_ATTACHMENT0);
    check(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "height body framebuffer");
    glViewport(0, 0, 32, 32); glDisable(GL_BLEND); glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST); glDisable(GL_POLYGON_OFFSET_FILL);
    glDisable(GL_STENCIL_TEST); glDepthRange(0.0, 1.0);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LESS); glDepthMask(GL_TRUE);
    glUseProgram(program);
    const float identity[16]{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    // The screen-space Y coordinate becomes world Z (an ordinary X rotation).
    const float world[16]{1,0,0,0, 0,0,1,0, 0,-1,0,0, 0,0,0,1};
    const float normal_matrix[9]{1,0,0, 0,1,0, 0,0,1};
    const auto loc = [&](const char* name) { return glGetUniformLocation(program, name); };
    glUniformMatrix4fv(loc("view_model_matrix"), 1, GL_FALSE, identity);
    glUniformMatrix4fv(loc("projection_matrix"), 1, GL_FALSE, identity);
    glUniformMatrix4fv(loc("volume_world_matrix"), 1, GL_FALSE, world);
    glUniformMatrix3fv(loc("view_normal_matrix"), 1, GL_FALSE, normal_matrix);
    glUniformMatrix3fv(loc("slope.volume_world_normal_matrix"), 1, GL_FALSE, normal_matrix);
    glUniform1i(loc("slope.actived"), 0);
    glUniform1i(loc("volume_mirrored"), 0);
    glUniform1i(loc("gpu_paint_root_display_enabled"), 0);
    glUniform1i(loc("gpu_paint_flat_body_diagnostic"), 0);
    glUniform1i(loc("gpu_paint_source_facet_normal_buffer"), 0);
    // Distinct sampler types cannot alias the same active texture unit.
    glUniform1i(loc("gpu_paint_root_display_buffer"), 1);
    glUniform2f(loc("z_range"), -2.0f, 2.0f);
    glUniform4f(loc("clipping_plane"), 0, 0, 0, 1);
    glUniform4f(loc("uniform_color"), .4f, 0, 0, 1);
    check(loc("gpu_height_preview_enabled") >= 0 && loc("gpu_height_preview_z") >= 0,
        "indexed height guide interface");
    const float positions[]{-1,-1,0, 1,-1,0, 1,1,0, -1,1,0};
    const unsigned indices[]{0,1,2, 0,2,3};
    const float normals[]{0,0,1, 0,0,1};
    glGenBuffers(3, buffers);
    glBindBuffer(GL_ARRAY_BUFFER, buffers[0]);
    glBufferData(GL_ARRAY_BUFFER, sizeof(positions), positions, GL_STATIC_DRAW);
    const GLint position = glGetAttribLocation(program, "v_position");
    check(position >= 0, "indexed height positions");
    glEnableVertexAttribArray(position);
    glVertexAttribPointer(position, 3, GL_FLOAT, GL_FALSE, 0, nullptr);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buffers[1]);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(indices), indices, GL_STATIC_DRAW);
    glBindBuffer(GL_TEXTURE_BUFFER, buffers[2]);
    glBufferData(GL_TEXTURE_BUFFER, sizeof(normals), normals, GL_STATIC_DRAW);
    glGenTextures(1, &normal_texture); glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_BUFFER, normal_texture); glTexBuffer(GL_TEXTURE_BUFFER, GL_RGB32F, buffers[2]);
    const auto draw = [&](bool guide, float lower, float upper) {
        glUniform1i(loc("gpu_height_preview_enabled"), guide);
        glUniform2f(loc("gpu_height_preview_z"), lower, upper);
        glClearColor(0,0,0,0); glClearDepth(1.0);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_INT, nullptr);
        std::vector<float> pixels(32u * 32u * 4u);
        glReadPixels(0, 0, 32, 32, GL_RGBA, GL_FLOAT, pixels.data());
        float surface_depth = 1.0f;
        glReadPixels(16, 16, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &surface_depth);
        check(std::abs(surface_depth - .5f) < .00001f, "height body must establish source depth");
        check(glGetError() == GL_NO_ERROR, "indexed height draw GL error");
        return pixels;
    };
    const auto baseline = draw(false, .03125f, .53125f);
    const auto guided = draw(true, .03125f, .53125f);
    const auto moved = draw(true, -.46875f, -.21875f);
    const auto hidden = draw(false, -.46875f, -.21875f);
    for (size_t i = 0; i < baseline.size(); ++i)
        check(std::abs(baseline[i] - hidden[i]) < .00001f, "hiding height guide left stale pixels");
    const auto green = [](const auto& pixels, size_t y) { return pixels[(y * 32u + 16u) * 4u + 1u]; };
    check(green(guided, 16u) > .99f && green(guided, 24u) > .99f &&
        green(moved, 8u) > .99f && green(moved, 12u) > .99f,
        "both height guide boundaries must follow world Z");
    check(std::abs(green(guided, 4u) - green(baseline, 4u)) < .00001f &&
        std::abs(green(moved, 16u) - green(baseline, 16u)) < .00001f,
        "height guide modified distant paint or retained its previous position");

    GLuint bands_buffer = 0, bands_texture = 0;
    const float bands[]{-.71875f, -.4f, .25f, .59375f};
    glGenBuffers(1, &bands_buffer); glGenTextures(1, &bands_texture);
    glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_BUFFER, bands_texture);
    glBindBuffer(GL_TEXTURE_BUFFER, bands_buffer);
    glBufferData(GL_TEXTURE_BUFFER, sizeof(bands), bands, GL_STATIC_DRAW);
    glTexBuffer(GL_TEXTURE_BUFFER, GL_RG32F, bands_buffer);
    check(loc("gpu_height_paint_enabled") >= 0 && loc("gpu_height_paint_bands") >= 0 &&
        loc("gpu_height_paint_band_count") >= 0 && loc("gpu_height_paint_z_row") >= 0 &&
        loc("gpu_height_paint_color") >= 0, "indexed frozen height union interface");
    glUniform1i(loc("gpu_height_paint_bands"), 2);
    glUniform1i(loc("gpu_height_paint_band_count"), 2);
    glUniform3f(loc("gpu_height_paint_z_row"), 0, 1, 0);
    glUniform4f(loc("gpu_height_paint_color"), 0, 0, .8f, 1);
    glUniform1i(loc("gpu_height_paint_enabled"), 1);
    const auto painted = draw(false, 0, 0);
    const auto component = [](const auto& pixels, size_t y, size_t channel) {
        return pixels[(y * 32u + 16u) * 4u + channel];
    };
    for (size_t y : {4u, 8u, 22u, 25u})
        check(component(painted, y, 2u) > component(baseline, y, 2u) + .2f,
            "both accepted bands and inclusive boundaries must color the source body");
    for (size_t y : {2u, 16u, 30u})
        for (size_t channel = 0; channel != 4u; ++channel)
            check(std::abs(component(painted, y, channel) - component(baseline, y, channel)) < .00001f,
                "frozen height union must preserve the gap and outside paint");
    glUniform4f(loc("gpu_height_paint_color"), .2f, .2f, .2f, 1);
    const auto erased = draw(false, 0, 0);
    check(std::abs(component(erased, 8u, 0u) - component(erased, 8u, 1u)) < .00001f &&
        std::abs(component(erased, 8u, 1u) - component(erased, 8u, 2u)) < .00001f,
        "height erase must restore the supplied default material color");
    glUniform2f(loc("z_range"), -.2f, .2f);
    const auto clipped = draw(false, 0, 0);
    check(component(clipped, 8u, 3u) == 0.f && component(clipped, 22u, 3u) == 0.f,
        "accepted height union must not bypass source clipping");
    glUniform2f(loc("z_range"), -2.f, 2.f);
    glUniform1i(loc("gpu_height_paint_enabled"), 0);
    const auto reset = draw(false, 0, 0);
    for (size_t i = 0; i != baseline.size(); ++i)
        check(std::abs(reset[i] - baseline[i]) < .00001f,
            "retiring frozen height input must restore the exact source body");

    // Link both untouched production pairs. The body establishes source depth;
    // the sparse compact pass must replace mixed materials at exactly GL_EQUAL.
    const GLuint mixed_program = link({compile(GL_VERTEX_SHADER, mixed_vertex),
        compile(GL_FRAGMENT_SHADER, mixed_fragment)});
    const uint32_t root_states[]{255u, 255u};
    const uint32_t active_roots[]{0u, 0x80000000u, 0u, 0u, 1u, 0x80000001u, 0u, 0u};
    const uint32_t head_groups[]{1u, 2u, 1u, 2u};
    const uint32_t tail_groups[]{2u, 1u, 2u, 1u};
    GLuint compact_buffers[4]{}, compact_textures[6]{};
    glGenBuffers(4, compact_buffers); glGenTextures(6, compact_textures);
    for (int i = 0; i < 2; ++i) {
        glActiveTexture(GL_TEXTURE1 + i);
        glBindTexture(GL_TEXTURE_BUFFER, compact_textures[i]);
        glTexBuffer(GL_TEXTURE_BUFFER, i == 0 ? GL_R32F : GL_R32UI, buffers[i]);
    }
    const void* compact_data[]{root_states, active_roots, head_groups, tail_groups};
    const GLsizeiptr compact_sizes[]{sizeof(root_states), sizeof(active_roots),
        sizeof(head_groups), sizeof(tail_groups)};
    const GLenum compact_formats[]{GL_R32UI, GL_RGBA32UI, GL_R32UI, GL_R32UI};
    const int compact_units[]{3, 4, 5, 7};
    for (int i = 0; i < 4; ++i) {
        glBindBuffer(GL_TEXTURE_BUFFER, compact_buffers[i]);
        glBufferData(GL_TEXTURE_BUFFER, compact_sizes[i], compact_data[i], GL_STATIC_DRAW);
        glActiveTexture(GL_TEXTURE0 + compact_units[i]);
        glBindTexture(GL_TEXTURE_BUFFER, compact_textures[i + 2]);
        glTexBuffer(GL_TEXTURE_BUFFER, compact_formats[i], compact_buffers[i]);
    }
    glActiveTexture(GL_TEXTURE6); glBindTexture(GL_TEXTURE_BUFFER, bands_texture);
    const float compact_palette[]{.2f,.2f,.2f,1, .8f,0,0,1, 0,.8f,0,1};
    for (GLuint draw_program : {program, mixed_program}) {
        glUseProgram(draw_program);
        const auto draw_loc = [&](const char* name) { return glGetUniformLocation(draw_program, name); };
        // Every active sampler needs a type-compatible unit even when its
        // branch is disabled. Actual source/compact bindings follow below.
        GLint uniform_count = 0;
        glGetProgramiv(draw_program, GL_ACTIVE_UNIFORMS, &uniform_count);
        for (GLint i = 0; i < uniform_count; ++i) {
            char name[128]{}; GLsizei length = 0; GLint size = 0; GLenum type = 0;
            glGetActiveUniform(draw_program, GLuint(i), sizeof(name), &length, &size, &type, name);
            if (type == GL_SAMPLER_BUFFER || type == GL_UNSIGNED_INT_SAMPLER_BUFFER)
                glUniform1i(draw_loc(name), type == GL_SAMPLER_BUFFER ? 0 : 2);
        }
        glUniformMatrix4fv(draw_loc("view_model_matrix"), 1, GL_FALSE, identity);
        glUniformMatrix4fv(draw_loc("projection_matrix"), 1, GL_FALSE, identity);
        glUniformMatrix4fv(draw_loc("volume_world_matrix"), 1, GL_FALSE, world);
        glUniformMatrix3fv(draw_loc("view_normal_matrix"), 1, GL_FALSE, normal_matrix);
        glUniformMatrix3fv(draw_loc("slope.volume_world_normal_matrix"), 1, GL_FALSE, normal_matrix);
        glUniform2f(draw_loc("z_range"), -2.f, 2.f);
        glUniform4f(draw_loc("clipping_plane"), 0, 0, 0, 1);
        glUniform4f(draw_loc("uniform_color"), .2f, .2f, .2f, 1);
        glUniform1i(draw_loc("facet_state_color_count"), 3);
        glUniform4fv(draw_loc("facet_state_colors[0]"), 3, compact_palette);
        glUniform1i(draw_loc("gpu_paint_source_position_buffer"), 1);
        glUniform1i(draw_loc("gpu_paint_source_facet_index_buffer"), 2);
        glUniform1i(draw_loc("gpu_paint_source_facet_normal_buffer"), 0);
        glUniform1i(draw_loc("gpu_paint_root_display_buffer"), 3);
        glUniform1i(draw_loc("gpu_height_paint_bands"), 6);
        glUniform1i(draw_loc("gpu_height_paint_band_count"), 2);
        glUniform3f(draw_loc("gpu_height_paint_z_row"), 0, 1, 0);
        glUniform1i(draw_loc("gpu_height_preview_enabled"), 0);
        glUniform1i(draw_loc("slope.actived"), 0);
        glUniform1i(draw_loc("volume_mirrored"), 0);
        check(draw_loc("gpu_height_paint_enabled") >= 0,
            "production body/compact frozen height contract missing");
    }
    glUseProgram(program); glUniform1i(loc("gpu_paint_root_display_enabled"), 1);
    glUseProgram(mixed_program);
    const auto mixed_loc = [&](const char* name) { return glGetUniformLocation(mixed_program, name); };
    glUniform1i(mixed_loc("gpu_paint_use_source_mesh_buffer"), 1);
    glUniform1i(mixed_loc("gpu_paint_centroid_surface_position"), 1);
    glUniform1i(mixed_loc("gpu_paint_committed_sparse_draw"), 1);
    glUniform1i(mixed_loc("gpu_paint_compact_mixed_draw"), 1);
    glUniform1i(mixed_loc("persistent_hierarchy_preview_enabled"), 1);
    glUniform1i(mixed_loc("gpu_paint_committed_active_root_buffer"), 4);
    glUniform1i(mixed_loc("gpu_paint_compact_group_buffer"), 5);
    glUniform1i(mixed_loc("gpu_paint_compact_group_tail_buffer"), 7);
    glUniform1i(mixed_loc("gpu_paint_compact_group_count"), 2);
    glUniform1i(mixed_loc("gpu_paint_compact_group_split_words"), 4);
    glDisable(GL_MULTISAMPLE); glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
    struct HeightFrame { std::vector<float> colors, depths; };
    struct HeightComposite { HeightFrame body, mixed; };
    const auto read_frame = [&] {
        HeightFrame frame{std::vector<float>(32u * 32u * 4u), std::vector<float>(32u * 32u)};
        glReadPixels(0, 0, 32, 32, GL_RGBA, GL_FLOAT, frame.colors.data());
        glReadPixels(0, 0, 32, 32, GL_DEPTH_COMPONENT, GL_FLOAT, frame.depths.data());
        return frame;
    };
    const float paint_color[]{0, 0, .8f, 1};
    const float occluder_color[]{.25f, .4f, .65f, 1};
    const auto compose = [&](bool enabled, const float* paint, bool occluder = false) {
        glDepthMask(GL_TRUE); glDepthFunc(GL_LESS);
        glClearColor(0,0,0,0); glClearDepth(1.);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        if (occluder) {
            glEnable(GL_SCISSOR_TEST); glScissor(24, 0, 8, 32);
            glClearColor(occluder_color[0], occluder_color[1], occluder_color[2], occluder_color[3]);
            glClearDepth(.25); glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            glDisable(GL_SCISSOR_TEST);
        }
        glUseProgram(program); glEnableVertexAttribArray(position);
        glUniform1i(loc("gpu_height_paint_enabled"), enabled);
        glUniform4fv(loc("gpu_height_paint_color"), 1, paint);
        glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_INT, nullptr);
        auto body = read_frame();
        glUseProgram(mixed_program); glDisableVertexAttribArray(position);
        glUniform1i(mixed_loc("gpu_height_paint_enabled"), enabled);
        glUniform4fv(mixed_loc("gpu_height_paint_color"), 1, paint);
        glDepthFunc(GL_EQUAL); glDepthMask(GL_FALSE);
        glDrawArrays(GL_TRIANGLES, 0, 6);
        auto mixed = read_frame();
        glDepthMask(GL_TRUE); glDepthFunc(GL_LESS);
        check(glGetError() == GL_NO_ERROR, "production compact height composition GL error");
        return HeightComposite{std::move(body), std::move(mixed)};
    };
    const auto compact_baseline = compose(false, paint_color);
    const auto pixel = [](const HeightFrame& frame, size_t x, size_t y) {
        return frame.colors.data() + (y * 32u + x) * 4u;
    };
    const auto* first_red = pixel(compact_baseline.mixed, 6u, 2u);
    const auto* first_green = pixel(compact_baseline.mixed, 28u, 2u);
    const auto* second_green = pixel(compact_baseline.mixed, 2u, 6u);
    const auto* second_red = pixel(compact_baseline.mixed, 26u, 29u);
    check(first_red[0] > first_red[1] + .2f && first_green[1] > first_green[0] + .2f &&
        second_green[1] > second_green[0] + .2f && second_red[0] > second_red[1] + .2f,
        "both mixed roots must resolve their own production head/tail compact groups");
    const auto compact_painted = compose(true, paint_color);
    const auto compact_erased = compose(true, compact_palette);
    for (size_t y = 0; y != 32u; ++y) for (size_t x = 0; x != 32u; ++x) {
        const bool inside = (y >= 4u && y <= 9u) || (y >= 20u && y <= 25u);
        const size_t index = y * 32u + x;
        for (const auto* frame : {&compact_painted, &compact_erased}) {
            const auto* actual = pixel(frame->mixed, x, y);
            const auto* expected = pixel(inside ? frame->body : compact_baseline.mixed, x, y);
            for (size_t channel = 0; channel != 4u; ++channel)
                check(std::abs(actual[channel] - expected[channel]) < .00001f,
                    "compact paint/erase must match source shading inside bands and baseline outside");
            check(std::abs(frame->mixed.depths[index] - .5f) < .00001f &&
                frame->mixed.depths[index] == frame->body.depths[index],
                "GL_EQUAL compact paint/erase changed source depth or coverage");
        }
        if (inside) {
            const auto* actual = pixel(compact_painted.mixed, x, y);
            check(actual[2] > actual[0] + .2f && actual[2] > actual[1] + .2f,
                "both mixed roots and inclusive frozen boundaries must receive height paint");
            const auto* erased_pixel = pixel(compact_erased.mixed, x, y);
            check(std::abs(erased_pixel[0] - erased_pixel[1]) < .00001f &&
                std::abs(erased_pixel[1] - erased_pixel[2]) < .00001f,
                "compact height erase must restore default material on both mixed roots");
        }
    }
    const auto covered = compose(true, paint_color, true);
    for (size_t y = 0; y != 32u; ++y) for (size_t x = 0; x != 32u; ++x) {
        const auto* actual = pixel(covered.mixed, x, y);
        const auto* expected = x >= 24u ? occluder_color : pixel(compact_painted.mixed, x, y);
        for (size_t channel = 0; channel != 4u; ++channel)
            check(std::abs(actual[channel] - expected[channel]) < .00001f,
                "source/compact height composition changed the foreground or adjacent paint");
        check(std::abs(covered.mixed.depths[y * 32u + x] - (x >= 24u ? .25f : .5f)) < .00001f,
            "compact height composition changed foreground/source depth");
    }
    for (GLuint draw_program : {program, mixed_program}) {
        glUseProgram(draw_program);
        glUniform2f(glGetUniformLocation(draw_program, "z_range"), -.2f, .2f);
    }
    const auto compact_clipped = compose(true, paint_color);
    check(pixel(compact_clipped.mixed, 16u, 8u)[3] == 0.f &&
        pixel(compact_clipped.mixed, 16u, 22u)[3] == 0.f &&
        compact_clipped.mixed.depths[8u * 32u + 16u] == 1.f,
        "compact frozen height union bypassed source clipping");
    for (GLuint draw_program : {program, mixed_program}) {
        glUseProgram(draw_program);
        glUniform2f(glGetUniformLocation(draw_program, "z_range"), -2.f, 2.f);
    }
    const auto compact_hidden = compose(false, paint_color);
    for (size_t i = 0; i != compact_baseline.mixed.colors.size(); ++i)
        check(std::abs(compact_hidden.mixed.colors[i] - compact_baseline.mixed.colors[i]) < .00001f,
            "retiring frozen height input left stale compact material pixels");
    check(compact_hidden.mixed.depths == compact_baseline.mixed.depths,
        "retiring frozen height input changed compact source depth");
    glDeleteTextures(6, compact_textures); glDeleteBuffers(4, compact_buffers);
    glUseProgram(0); glDeleteProgram(mixed_program);
    glDeleteTextures(1, &bands_texture); glDeleteBuffers(1, &bands_buffer);
    glActiveTexture(GL_TEXTURE0);
    glDisableVertexAttribArray(position); glUseProgram(0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0); glBindBuffer(GL_ARRAY_BUFFER, 0);
    glDeleteTextures(1, &normal_texture); glDeleteBuffers(3, buffers);
    glBindFramebuffer(GL_FRAMEBUFFER, GLuint(old_fbo));
    glViewport(old_viewport[0], old_viewport[1], old_viewport[2], old_viewport[3]);
    glDeleteRenderbuffers(1, &depth); glDeleteTextures(1, &color);
    glDeleteFramebuffers(1, &fbo); glDeleteProgram(program);
}

// Replay exact binary32 edge witnesses from the 8.46M-facet and Benchy projects.
// The production repair, quantizer, parent loader and fault recorder are used;
// deterministic interpolants make this independent of a driver's sample grid.
static void check_hierarchy_center_edges(const std::string& vertex, const std::string& fragment)
{
    GLint old_fbo = 0, old_viewport[4]{};
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &old_fbo);
    glGetIntegerv(GL_VIEWPORT, old_viewport);
    GLuint fbo = 0, color = 0, parent_buffer = 0, parent_texture = 0, details = 0, query = 0;
    glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenTextures(1, &color); glBindTexture(GL_TEXTURE_2D, color);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, 1, 1, 0, GL_RGBA, GL_FLOAT, nullptr);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
    glDrawBuffer(GL_COLOR_ATTACHMENT0); glReadBuffer(GL_COLOR_ATTACHMENT0);
    check(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "hierarchy edge FBO");
    glViewport(0, 0, 1, 1); glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE); glDisable(GL_SCISSOR_TEST); glDisable(GL_STENCIL_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    // One mixed parent root, one page, four distinct terminal labels.
    std::array<uint32_t, 26> parent{};
    parent[2] = 255; parent[3] = 3; parent[4] = 1; parent[5] = 7;
    for (unsigned child = 0; child < 4; ++child) {
        parent[6 + child*4] = child + 1;
        parent[7 + child*4] = 1;
        parent[8 + child*4] = UINT32_MAX;
    }
    parent[22] = UINT32_MAX; parent[23] = 7; parent[24] = 3;
    glGenBuffers(1, &parent_buffer); glBindBuffer(GL_TEXTURE_BUFFER, parent_buffer);
    glBufferData(GL_TEXTURE_BUFFER, sizeof(parent), parent.data(), GL_DYNAMIC_DRAW);
    glGenTextures(1, &parent_texture); glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_BUFFER, parent_texture);
    glTexBuffer(GL_TEXTURE_BUFFER, GL_R32UI, parent_buffer);
    glGenBuffers(1, &details); glBindBuffer(GL_SHADER_STORAGE_BUFFER, details);
    glBufferData(GL_SHADER_STORAGE_BUFFER, 128, nullptr, GL_DYNAMIC_COPY);
    glGenQueries(1, &query);
    const auto from_bits = [](uint32_t bits) { float value; std::memcpy(&value, &bits, 4); return value; };
    using V = std::array<float, 3>;
    const V witness_a{from_bits(1039321064u), from_bits(1063367009u), from_bits(3106267136u)};
    const V witness_b{from_bits(1057859033u), from_bits(3118549835u), from_bits(1055190178u)};
    // #19214: 4x MSAA, facet 166356, pixel (496,406). The same weights
    // failed the root lookup on three revisions. Gradients are controlled below.
    const V triangle_witness{from_bits(3130714174u), from_bits(1061974608u), from_bits(1045392528u)};
    for (bool diagnostic : {false, true}) {
        const auto variant = [&](std::string source) {
            if (diagnostic) {
                check(source.find("#version 140") == 0, "edge fixture shader version");
                source.replace(0, 12, "#version 430\n#define GPU_PAINT_ENABLE_FAULT_DETAILS 1");
            }
            return source;
        };
        // Also link the untouched production pair, including the new varying.
        glDeleteProgram(link({compile(GL_VERTEX_SHADER, variant(vertex)),
            compile(GL_FRAGMENT_SHADER, variant(fragment))}));
        auto probe = fragment;
        const auto main_pos = probe.find("void main()");
        check(main_pos != std::string::npos, "edge fixture production main");
        probe.resize(main_pos);
        probe += R"(
uniform vec3 probe_bary, probe_plane, probe_dx, probe_dy;
uniform int probe_mode;
void main() {
    vec3 bary = persistent_center_lookup_barycentric(probe_bary, probe_plane, probe_dx, probe_dy);
    if (probe_mode == 1) {
        uvec3 q = uvec3(0u);
        bool valid = quantize_persistent_hierarchy_barycentric(bary, q);
        out_color = vec4(vec3(q), valid ? 1.0 : 0.0); return;
    }
    if (probe_mode == 2) { out_color = vec4(bary, 1.0); return; }
    if (probe_mode == 3) {
        out_color = vec4(persistent_hierarchy_aa_tap_is_local(probe_bary) ? 1.0 : 0.0); return;
    }
    if (probe_mode == 4) {
        out_color = vec4(float(pending_paint_state(vec3(0.0), vec3(0,0,1), bary))); return;
    }
    if (probe_mode == 5) {
        out_color = vec4(float(gap_preview_state(0, bary))); return;
    }
    uint state, depth;
    vec3 leaf;
    if (probe_mode == 6) {
        bool valid = lookup_compact_display_leaf(bary, state, depth, leaf);
        out_color = vec4(valid ? float(state) : -1.0); return;
    }
    bool valid = lookup_persistent_hierarchy_leaf(0, bary, state, depth, leaf);
    if (persistent_hierarchy_fault_probe_only && valid) discard;
    out_color = vec4(valid ? float(state) : -1.0, float(depth), 0.0, 1.0);
})";
        const auto probe_vertex = variant(R"(#version 140
flat out int cow_override_index;
flat out uint gpu_paint_compact_root_token;
flat out int source_facet_index;
void main() {
    cow_override_index = 0; source_facet_index = 0; gpu_paint_compact_root_token = 0x80000000u;
    gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, 0.0, 1.0);
})");
        const GLuint program = link({compile(GL_VERTEX_SHADER, probe_vertex),
            compile(GL_FRAGMENT_SHADER, variant(probe))});
        glUseProgram(program);
        const auto loc = [&](const char* name) { return glGetUniformLocation(program, name); };
        const auto ui = [&](const char* name, int value) { glUniform1i(loc(name), value); };
        const auto uv = [&](const char* name, const V& value) { glUniform3fv(loc(name), 1, value.data()); };
        GLuint probe_buffer = 0, probe_texture = 0, pending_buffer = 0, pending_texture = 0;
        glGenBuffers(1, &probe_buffer); glGenTextures(1, &probe_texture);
        glGenBuffers(1, &pending_buffer); glGenTextures(1, &pending_texture);
        glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_BUFFER, probe_texture);
        glActiveTexture(GL_TEXTURE3); glBindTexture(GL_TEXTURE_BUFFER, pending_texture);
        glActiveTexture(GL_TEXTURE0);
        ui("gpu_pending_paint_buffer", 3);
        ui("gpu_gap_preview_buffer", 2);
        ui("gpu_paint_compact_group_buffer", 2);
        ui("gpu_paint_compact_group_tail_buffer", 2);
        ui("gpu_paint_compact_group_split_words", 4);
        ui("gpu_paint_compact_group_count", 1);
        ui("persistent_hierarchy_preview_enabled", 1);
        ui("persistent_hierarchy_root_count", 1);
        ui("persistent_hierarchy_page_capacity", 2);
        ui("persistent_hierarchy_cow_parent_override_enabled", 1);
        ui("gpu_paint_cow_parent_sparse_draw", 1);
        ui("persistent_hierarchy_cow_parent_root_count", 1);
        ui("persistent_hierarchy_cow_parent_root_capacity", 1);
        ui("persistent_hierarchy_cow_parent_page_count", 1);
        ui("persistent_hierarchy_cow_parent_page_capacity", 1);
        ui("persistent_hierarchy_cow_parent_base_page_capacity", 1);
        ui("persistent_hierarchy_cow_base_page_capacity", 2);
        ui("persistent_hierarchy_cow_parent_override_buffer", 0);
        if (diagnostic) {
            const GLuint block = glGetProgramResourceIndex(program, GL_SHADER_STORAGE_BLOCK, "PaintLookupFaultDetails");
            check(block != GL_INVALID_INDEX, "edge diagnostic block missing");
            glShaderStorageBlockBinding(program, block, 0);
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, details);
            ui("gpu_paint_fault_details_enabled", 1);
        }
        const auto draw = [&](int mode, bool fault_probe = false) {
            ui("probe_mode", mode); ui("persistent_hierarchy_fault_probe_only", fault_probe);
            std::array<uint32_t, 32> zero{};
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, details);
            glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(zero), zero.data());
            glClearColor(0,0,0,0); glClear(GL_COLOR_BUFFER_BIT);
            glBeginQuery(GL_SAMPLES_PASSED, query);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glEndQuery(GL_SAMPLES_PASSED);
            if (diagnostic) glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
            GLuint samples = 0; glGetQueryObjectuiv(query, GL_QUERY_RESULT, &samples);
            std::array<float, 4> pixel{};
            glReadPixels(0,0,1,1,GL_RGBA,GL_FLOAT,pixel.data());
            if (fault_probe) check(samples == GLuint(pixel[3] > 0.0f), "fault gate and visible sample disagree");
            check(glGetError() == GL_NO_ERROR, "hierarchy edge GL error");
            return pixel;
        };
        const auto gradients = [&](float scale) {
            uv("probe_plane", V{.25f,.25f,.5f});
            uv("probe_dx", V{-scale,scale,0}); uv("probe_dy", V{-scale,0,scale});
        };
        gradients(1.0f);
        // The BC midpoint tie belongs to child 0 for every rotated bisect.
        for (unsigned rotation = 0; rotation < 3; ++rotation) {
            parent[3] = 3u | ((1u + rotation) << 3u);
            glBindBuffer(GL_TEXTURE_BUFFER, parent_buffer);
            glBufferSubData(GL_TEXTURE_BUFFER, 0, sizeof(parent), parent.data());
            for (const V& local : {V{0,1,0}, V{0,0,1}, V{0,.5f,.5f}}) {
                V bary{};
                for (unsigned i = 0; i < 3; ++i) bary[(rotation + i) % 3] = local[i];
                uv("probe_bary", bary);
                check(draw(0)[0] == (local[1] >= local[2] ? 1.f : 2.f),
                    "adaptive Page draw selected wrong bisect child");
            }
        }
        using namespace Slic3r::GUI::PageFill::cpu_sparse;
        for (uint32_t split = 1; split <= 6; ++split) {
            const std::array<uint32_t, 4> row{1u, 2u, split < 4u ? 0u : 3u, 0x40000000u | split};
            glBindBuffer(GL_TEXTURE_BUFFER, probe_buffer);
            glBufferData(GL_TEXTURE_BUFFER, sizeof(row), row.data(), GL_STREAM_DRAW);
            glActiveTexture(GL_TEXTURE2); glTexBuffer(GL_TEXTURE_BUFFER, GL_R32UI, probe_buffer);
            for (const V& bary : {V{1,0,0}, V{0,1,0}, V{0,0,1}, V{.5f,.25f,.25f}, V{.25f,.5f,.25f}}) {
                auto local = quantized_page_barycentric(bary);
                const auto expected = descend_page_barycentric(local, Slic3r::SurfacePaintSubdivision(split));
                uv("probe_bary", bary);
                check(draw(6)[0] == float(expected+1), "adaptive compact row pixel");
            }
        }
        const V point{.125f,.375f,.5f};
        uv("probe_bary", point);
        for (uint32_t depth : {1u, 11u, 22u, 31u}) {
            auto local = quantized_page_barycentric(point);
            SplitTrail trail;
            Key key{0,0,0,depth};
            for (uint32_t level = 0; level < depth; ++level) {
                const auto split = Slic3r::SurfacePaintSubdivision(1u + (level % 6u));
                trail.set(level, split);
                const auto child = descend_page_barycentric(local, split);
                key[1u + level / 16u] |= child << (2u * (level % 16u));
            }
            for (uint32_t target : {2u, 0u}) {
                const auto upload = [&](const Key& member) {
                    const auto record = gpu_paint_pending_triangle(member, trail.bits, target);
                    glBindBuffer(GL_TEXTURE_BUFFER, pending_buffer);
                    glBufferData(GL_TEXTURE_BUFFER, sizeof(record), record.data(), GL_STREAM_DRAW);
                    glActiveTexture(GL_TEXTURE3); glTexBuffer(GL_TEXTURE_BUFFER, GL_RGBA32F, pending_buffer);
                    ui("gpu_pending_paint_count", 1);
                };
                upload(key);
                check(draw(4)[0] == float(target), "adaptive staged Triangle paint/erase did not reach its pixel");
                auto miss = key; miss[1u+(depth-1u)/16u] ^= 1u << (2u*((depth-1u)%16u));
                upload(miss);
                check(draw(4)[0] == -1.f, "staged Triangle colored a different adaptive leaf");
            }
        }
        // Two sorted members share a bisected root. The second parent's own
        // template differs, so comparison must stop at the first divergence.
        const GpuPaintGapPreviewRow rows[] = {{0u,0u,0x3fffffffu,2u,1u,0u,0u,1u},
            {0u,0x50000000u,0x5fffffffu,3u,1u | (4u<<3u),0u,0u,2u}};
        static_assert(gpu_paint_gap_preview_fits(1u<<20,2u<<20) &&
                      !gpu_paint_gap_preview_fits((1u<<20)+1u,UINT32_MAX) &&
                      !gpu_paint_gap_preview_fits(2u,3u));
        glBindBuffer(GL_TEXTURE_BUFFER, probe_buffer);
        glBufferData(GL_TEXTURE_BUFFER, sizeof(rows), rows, GL_STREAM_DRAW);
        GLint64 allocated=0;
        glGetBufferParameteri64v(GL_TEXTURE_BUFFER,GL_BUFFER_SIZE,&allocated);
        check(allocated == 2 * sizeof(GpuPaintGapPreviewRow), "Gap member host/GPU byte accounting");
        glActiveTexture(GL_TEXTURE2); glTexBuffer(GL_TEXTURE_BUFFER, GL_RGBA32UI, probe_buffer);
        ui("gpu_gap_preview_count", 2);
        for (const V& bary : {V{0,1,0},V{0,0,1},V{.125f,.125f,.75f},V{0,.5f,.5f}}) {
            auto local = quantized_page_barycentric(bary);
            int target = 2;
            if (descend_page_barycentric(local, Slic3r::SurfacePaintSubdivision::Bisect0) != 0u)
                target = descend_page_barycentric(local, Slic3r::SurfacePaintSubdivision::Trisect0) == 1u ? 3 : -1;
            uv("probe_bary", bary);
            check(draw(5)[0] == float(target), "Gap preview read wrong revision-bound ordinal interval");
        }
        glActiveTexture(GL_TEXTURE0);
        glBindBuffer(GL_TEXTURE_BUFFER, parent_buffer);
        parent[3] = 3u;
        glBufferSubData(GL_TEXTURE_BUFFER, 0, sizeof(parent), parent.data());
        // Interior and accepted near-edge coordinates retain every input bit,
        // including nextafter values at the frozen integer child boundaries.
        for (V bary : {V{.25f,.25f,.5f}, V{.125f, .375f, .5f},
                       V{.5f,std::nextafter(.5f,0.0f),0.0f}, V{.5f,.50005f,-.00005f}, V{.25f,.25f,.5005f}}) {
            uv("probe_bary", bary);
            const auto unchanged = draw(2);
            check(std::memcmp(unchanged.data(), bary.data(), sizeof(bary)) == 0, "valid barycentric input was changed");
            const auto quantized = draw(1);
            constexpr uint32_t denominator = 1u << 24;
            const auto q1 = uint32_t(std::floor(std::clamp(bary[1],0.0f,1.0f) * float(denominator)));
            const auto q2 = std::min(uint32_t(std::floor(std::clamp(bary[2],0.0f,1.0f) * float(denominator))), denominator-q1);
            check(quantized[3] == 1.0f && quantized[0] == float(denominator-q1-q2) &&
                quantized[1] == float(q1) && quantized[2] == float(q2), "binary32 hierarchy quantization changed");
        }

        // Bug 9 binary32 witnesses (facets 327/495). The log has no projected
        // geometry: use controlled planes, not a claim of driver reproduction.
        const std::array<V, 3> sum_witnesses{{
            V{from_bits(1045893765u),from_bits(1059317858u),from_bits(1041987798u)},
            V{from_bits(1051928269u),from_bits(1044027879u),from_bits(1055922124u)},
            V{.2f,.6f,.198f}}}; // Also exercise a sum below one.
        for (size_t witness = 0; witness < sum_witnesses.size(); ++witness) {
            const auto& bary = sum_witnesses[witness];
            uv("probe_bary", bary);
            for (int geometry = 0; geometry < 3; ++geometry) {
                gradients(1.f);
                if (geometry == 1) {
                    uv("probe_dx", V{-1.f,.8f,.3f}); uv("probe_dy", V{-.9f,.1f,1.2f});
                } else if (geometry == 2) {
                    constexpr float c = .70710678118f;
                    uv("probe_dx", V{-30.3f*c,.3f*c,30.f*c});
                    uv("probe_dy", V{-29.7f*c,-.3f*c,30.f*c});
                }
                const auto fixed = draw(2);
                check(std::abs(fixed[0]+fixed[1]+fixed[2]-1.f) < 1e-6f &&
                    fixed[1] == bary[1] && fixed[2] == bary[2],
                    "bounded sum witness must retain frozen Y/Z lookup coordinates");
                check(draw(0)[0] == (witness == 1 ? 4.f : 2.f) && draw(0,true)[3] == 0.f,
                    "bounded sum witness has wrong Page colour or false fault");
            }
            gradients(1e-5f);
            check(draw(1)[3] == 0.f && draw(0,true)[3] == 1.f,
                "sum-only correction moved far along a long facet");
            gradients(1.f);
            uv("probe_dy", V{-1.f,1.f,0.f});
            check(draw(1)[3] == 0.f, "sum repair accepted singular screen gradients");
            uv("probe_dy", V{from_bits(0x7fc00000u),0.f,1.f});
            check(draw(1)[3] == 0.f, "sum repair accepted nonfinite screen gradients");
        }
        for (const V& bary : {witness_a, witness_b, triangle_witness}) {
            uv("probe_bary", bary);
            for (int geometry = 0; geometry < 3; ++geometry) {
                gradients(1.0f);
                if (geometry == 1) {
                    uv("probe_dx", V{-1.0f,.8f,.3f}); uv("probe_dy", V{-.9f,.1f,1.2f});
                } else if (geometry == 2) {
                    // A rotated, 100:1 screen-space sliver. Its two gradients
                    // must remain independent even though their axes are close.
                    constexpr float c = .70710678118f;
                    uv("probe_dx", V{-3.03f*c,.03f*c,3.0f*c});
                    uv("probe_dy", V{-2.97f*c,-.03f*c,3.0f*c});
                }
                const auto fixed = draw(2);
                if (!(fixed[0] >= 0 && fixed[1] >= 0 && fixed[2] >= 0 &&
                        std::abs(fixed[0]+fixed[1]+fixed[2]-1.0f) < 1e-6f)) {
                    std::cerr << "edge witness diagnostic=" << diagnostic << " geometry=" << geometry
                        << std::hexfloat << " bary=" << bary[0] << ',' << bary[1] << ',' << bary[2]
                        << " fixed=" << fixed[0] << ',' << fixed[1] << ',' << fixed[2] << ',' << fixed[3] << '\n';
                    for (const char* name : {"probe_bary", "probe_plane", "probe_dx", "probe_dy"}) {
                        std::array<float, 3> actual{};
                        glGetUniformfv(program, loc(name), actual.data());
                        std::cerr << name << '=' << actual[0] << ',' << actual[1] << ',' << actual[2] << '\n';
                    }
                    std::cerr << std::defaultfloat;
                }
                check(fixed[0] >= 0 && fixed[1] >= 0 && fixed[2] >= 0 &&
                    std::abs(fixed[0]+fixed[1]+fixed[2]-1.0f) < 1e-6f, "logged edge witness not repaired");
                const float expected = bary[1] > .5f ? 2.0f : 1.0f;
                check(draw(0)[0] == expected && draw(0, true)[3] == 0.0f, "parent Page colour/fault gate at repaired edge");
                check(draw(3)[0] == 0.0f, "out-of-facet AA tap was repaired like the centre");
            }
            // The identical simplex error can mean a distant point on a long
            // facet. It must keep failing when the screen displacement is large.
            gradients(1e-5f);
            check(draw(0)[0] == -1.0f && draw(0,true)[3] == 1.0f, "remote edge projection accepted");
            if (diagnostic) {
                std::array<uint32_t,32> words{};
                glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
                glGetBufferSubData(GL_SHADER_STORAGE_BUFFER,0,sizeof(words),words.data());
                check(words[0] == 1 && words[1] == 3, "invalid barycentric diagnostic lost");
            }
        }
        // Reconstruct bary/clip.w at pixel center (496.5,406.5) from the
        // captured rear view and projected facet vertices (466.2280,790.5358),
        // (504.2864,309.2612), (466.2277,790.5139). This sliver has a projected
        // altitude of just 0.00203 px. Even the non-centroid plane matters here.
        uv("probe_bary", triangle_witness);
        uv("probe_plane", V{-.047836969f,.00080257948f,.048043108f});
        uv("probe_dx", V{.49559129f,.000022534597f,-.49561434f});
        uv("probe_dy", V{.039192683f,-.00000031354341f,-.039192409f});
        check(draw(0)[0] == 2.0f && draw(0,true)[3] == 0.0f,
            "Benchy facet 166356 must retain its Page color without a lookup fault");
        // With these affine gradients the closest edge is |x|/(sqrt(2)*scale)
        // pixels away. The same observed weight must fail beyond 1/32 pixel.
        gradients(.030f); // 0.0279 px
        check(draw(0)[0] == 2.0f && draw(0,true)[3] == 0.0f, "near Triangle edge still faults");
        gradients(.025f); // 0.0334 px
        check(draw(1)[3] == 0.0f && draw(0,true)[3] == 1.0f, "Triangle correction exceeded pixel bound");
        gradients(1.0f);
        for (const V& bary : {V{1.0004f,-.0002f,-.0002f}, V{-.0002f,1.0004f,-.0002f}, V{-.0002f,-.0002f,1.0004f}}) {
            uv("probe_bary",bary);
            check(draw(1)[3] == 1.0f && draw(0,true)[3] == 0.0f, "near-corner edge intersection failed");
        }
        // Even subpixel projections outside either side of the simplex guard must fail.
        for (const V& bary : {V{-.002f,.8f,.202f}, V{1.002f,-.001f,-.001f},
                V{.6f,.525f,-.125f}, V{.1f,.1f,-.0002f}, V{.3f,.3f,.41f}, V{-.0002f,.5f,.502f},
                V{from_bits(0x7fc00000u),.5f,.5f}, V{from_bits(0x7f800000u),.5f,.5f}}) {
            uv("probe_bary",bary);
            check(draw(1)[3] == 0.0f && draw(0,true)[3] == 1.0f, "malformed interpolant hidden");
        }
        uv("probe_bary",witness_b); gradients(0.0f);
        check(draw(1)[3] == 0.0f, "degenerate screen plane accepted");
        gradients(1.0f);
        // A successful coordinate repair does not excuse stale Page ownership.
        parent[23] = 8;
        glBindBuffer(GL_TEXTURE_BUFFER,parent_buffer);
        glBufferSubData(GL_TEXTURE_BUFFER,0,sizeof(parent),parent.data());
        check(draw(0)[0] == -1.0f && draw(0,true)[3] == 1.0f, "generation mismatch hidden by edge repair");
        if (diagnostic) {
            std::array<uint32_t,32> words{};
            glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
            glGetBufferSubData(GL_SHADER_STORAGE_BUFFER,0,sizeof(words),words.data());
            check(words[0] == 1 && words[1] == 6 && words[5] == 7 && words[6] == 8,
                "generation fault evidence lost");
        }
        parent[23] = 7;
        glBindBuffer(GL_TEXTURE_BUFFER,parent_buffer);
        glBufferSubData(GL_TEXTURE_BUFFER,0,sizeof(parent),parent.data());
        check(draw(0)[0] == 1.0f && draw(0,true)[3] == 0.0f, "restored parent Page retained a false fault");
        glDeleteTextures(1,&probe_texture); glDeleteBuffers(1,&probe_buffer);
        glDeleteTextures(1,&pending_texture); glDeleteBuffers(1,&pending_buffer);
        glUseProgram(0); glDeleteProgram(program);
    }
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER,0,0);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER,0); glBindBuffer(GL_TEXTURE_BUFFER,0);
    glBindTexture(GL_TEXTURE_BUFFER,0);
    glDeleteQueries(1,&query); glDeleteBuffers(1,&details); glDeleteBuffers(1,&parent_buffer);
    glDeleteTextures(1,&parent_texture);
    glBindFramebuffer(GL_FRAMEBUFFER,GLuint(old_fbo));
    glViewport(old_viewport[0],old_viewport[1],old_viewport[2],old_viewport[3]);
    glDeleteTextures(1,&color); glDeleteFramebuffers(1,&fbo);
}

// A virtual Page address is not a texture-buffer texel. Keep this production
// cache/loader regression sparse: the high address owns only eight real pages.
static void check_high_virtual_parent_pages(const std::string& work_source,
    const std::string& fragment, GLuint work)
{
    auto compute_source = work_source;
    const auto main_pos = compute_source.find("void main()");
    check(main_pos != std::string::npos, "high Page compute main");
    compute_source.replace(main_pos, 11, "void production_main()");
    compute_source += R"(
uniform uint probe_slot, probe_child;
void main() {
    if (gl_GlobalInvocationID.x != 0u) return;
    Node n = read_child_node(probe_slot, probe_child);
    write_cow_node(0u, n);
    n.state = 9u; write_cow_node(4u, n);
    PoolSlot p = read_pool_slot(probe_slot);
    cow_words[8] = p.next_free; cow_words[9] = p.generation;
    cow_words[10] = p.state; cow_words[11] = p.reserved;
    write_cow_node(12u, read_checkpoint_child_node(probe_slot, probe_child));
    FrontierNode f;
    f.node_kind = PARENT_CHILD_NODE; f.node_index = probe_slot * 4u + probe_child;
    f.node_generation = 7u; f.facet_id = 0u;
    Node checked_node = Node(STATE_INVALID, 0u, uvec2(SLOT_INVALID, 0u));
    cow_words[16] = read_node(f, checked_node) ? 1u : 0u;
    write_cow_node(17u, checked_node);
})";
    const GLuint compute = link({compile(GL_COMPUTE_SHADER, compute_source)});
    auto fragment_source = fragment;
    fragment_source.resize(fragment_source.find("void main()"));
    fragment_source += R"(
uniform vec3 probe_bary;
void main() {
    uint state, depth; vec3 leaf;
    if (!lookup_persistent_hierarchy_leaf(0, probe_bary, state, depth, leaf)) discard;
    out_color = vec4(float(state) / 16.0, float(depth) / 16.0, leaf.x, 1.0);
})";
    check(fragment_source.find("#version 140") == 0, "high Page fragment version");
    fragment_source.replace(0, 12, "#version 430\n#define GPU_PAINT_ENABLE_FAULT_DETAILS 1");
    const GLuint pixel = link({compile(GL_VERTEX_SHADER, R"(#version 430
flat out int cow_override_index;
flat out uint gpu_paint_compact_root_token;
void main() {
    cow_override_index = 0; gpu_paint_compact_root_token = 0u;
    gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, 0.0, 1.0);
})"), compile(GL_FRAGMENT_SHADER, fragment_source)});
    GLint old_fbo = 0, old_viewport[4]{};
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &old_fbo); glGetIntegerv(GL_VIEWPORT, old_viewport);
    GLuint fbo = 0, textures[2]{}, buffers[4]{};
    glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenTextures(2, textures); glBindTexture(GL_TEXTURE_2D, textures[0]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, 1, 1, 0, GL_RGBA, GL_FLOAT, nullptr);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, textures[0], 0);
    glBindTexture(GL_TEXTURE_2D, textures[1]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, 1, 1, 0, GL_DEPTH_COMPONENT, GL_FLOAT, nullptr);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, textures[1], 0);
    glDrawBuffer(GL_COLOR_ATTACHMENT0); glReadBuffer(GL_COLOR_ATTACHMENT0);
    check(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "high Page FBO");
    glViewport(0,0,1,1); glDisable(GL_BLEND); glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST); glDisable(GL_STENCIL_TEST);
    glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LESS); glDepthMask(GL_TRUE);
    glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE); glClearDepth(1.0);
    glGenBuffers(4, buffers);
    const size_t bytes[]{24u*4u, 32u*4u, 128u, 512u};
    for (unsigned i=0; i<4; ++i) {
        glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffers[i]);
        glBufferData(GL_SHADER_STORAGE_BUFFER,bytes[i],nullptr,GL_DYNAMIC_COPY);
    }
    using Pixel = std::array<float,5>;
    std::array<Pixel,4> low_pixels{};
    const std::array<std::array<float,3>,4> bary{{
        {{.75f,.125f,.125f}}, {{.125f,.75f,.125f}},
        {{.125f,.125f,.75f}}, {{.25f,.375f,.375f}}}};
    for (const uint32_t virtual_block : {0u,30000u}) {
        auto archive = std::make_shared<GpuPaintWorkingPageArchive>();
        archive->source_root_count=1u; archive->source_page_capacity=1u; archive->revision=1u;
        archive->blocks.resize(size_t(virtual_block)+1u);
        auto payload = std::make_shared<GpuPaintWorkingPageArchive::Block>(8u);
        auto& page = (*payload)[7];
        for (uint32_t c=0;c<4;++c) { page[c*4]=c+1u; page[c*4+1]=1u; page[c*4+2]=UINT32_MAX; }
        page[16]=UINT32_MAX; page[17]=7u; page[18]=3u;
        archive->blocks[virtual_block]=payload; archive->host_bytes=payload->size()*sizeof(GpuPaintArchivePage);
        const uint32_t slot=1u+virtual_block*kGpuPaintArchivePagesPerBlock+7u;
        auto references=std::make_shared<GpuPaintArchiveBlockReferences>();
        references->push_back({virtual_block,1u});
        GpuPaintArchiveRoot root; root.facet=0u; root.node={255u,3u,slot,7u}; root.blocks=references;
        archive->roots.push_back(root); archive->max_root_block_references=1u;
        uint32_t header[24]{}; header[3]=1u; header[4]=1u+archive->page_capacity();
        glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffers[0]);
        glBufferSubData(GL_SHADER_STORAGE_BUFFER,0,sizeof(header),header);
        GpuPaintWorkingPageCache cache;
        check(cache.create(archive,work,buffers[0],2u) && cache.prepare_draw(0u,1u)==1u,
            "high virtual Page sparse cache preparation");
        check(cache.resident_bytes < (2u<<20u) && archive->host_bytes==8u*sizeof(GpuPaintArchivePage),
            "virtual Page test accidentally flattened its archive");
        const uint32_t map_offset=1u+cache.root_capacity*5u;
        const uint32_t directory_word=map_offset+virtual_block;
        uint32_t resident_slot=UINT32_MAX;
        glBindBuffer(GL_COPY_READ_BUFFER,cache.buffer);
        glGetBufferSubData(GL_COPY_READ_BUFFER,GLintptr(directory_word)*4,4,&resident_slot);
        check(resident_slot < cache.cached_block_capacity,"high Page was not resident");
        const uint32_t payload_word=map_offset+uint32_t(archive->blocks.size())+
            resident_slot*kGpuPaintArchiveBlockWords+7u*kGpuPaintArchivePageWords;
        const auto set_directory = [&](uint32_t value) {
            glBindBuffer(GL_COPY_WRITE_BUFFER,cache.buffer);
            glBufferSubData(GL_COPY_WRITE_BUFFER,GLintptr(directory_word)*4,4,&value);
        };
        const auto dispatch = [&](uint32_t child, bool valid, bool stale=false) {
            std::array<uint32_t,128> zero{};
            for (unsigned b : {1u,3u}) {
                glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffers[b]);
                glBufferSubData(GL_SHADER_STORAGE_BUFFER,0,bytes[b],zero.data());
            }
            glUseProgram(compute);
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER,0,buffers[0]);
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER,1,buffers[1]);
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER,8,buffers[3]);
            glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_BUFFER,cache.texture);
            glUniform1i(glGetUniformLocation(compute,"u_parent_cow_buffer"),0);
            const auto ui = [&](const char* name,uint32_t value) { glUniform1ui(glGetUniformLocation(compute,name),value); };
            ui("u_parent_enabled",1u); ui("u_source_page_capacity",1u);
            ui("u_base_page_capacity",1u+archive->page_capacity());
            ui("u_checkpoint_base_page_capacity",1u+archive->page_capacity());
            ui("u_parent_override_page_count",archive->page_capacity());
            ui("u_parent_root_override_capacity",cache.root_capacity);
            ui("u_parent_archive_block_count",uint32_t(archive->blocks.size()));
            ui("probe_slot",slot); ui("probe_child",child);
            glDispatchCompute(1,1,1); glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
            std::array<uint32_t,32> result{}; std::array<uint32_t,128> control{};
            glBindBuffer(GL_COPY_READ_BUFFER,buffers[1]); glGetBufferSubData(GL_COPY_READ_BUFFER,0,sizeof(result),result.data());
            glBindBuffer(GL_COPY_READ_BUFFER,buffers[3]); glGetBufferSubData(GL_COPY_READ_BUFFER,0,sizeof(control),control.data());
            if (valid) {
                check(result[0]==child+1u && result[1]==1u && result[2]==UINT32_MAX &&
                    result[4]==9u && result[5]==1u && result[6]==UINT32_MAX &&
                    result[8]==UINT32_MAX && result[9]==7u && result[10]==3u &&
                    result[12]==child+1u && result[13]==1u && result[14]==UINT32_MAX &&
                    result[16]==1u && result[17]==child+1u && control[10]==0u,
                    "high virtual Page production compute read/COW/generation mismatch");
            } else {
                check(result[16]==0u && (stale || control[10]!=0u),
                    "invalid high Page compute address/generation was accepted");
            }
            check(glGetError()==GL_NO_ERROR,"high Page compute GL error");
        };
        const auto draw = [&](unsigned child, bool valid, bool flat=false) {
            std::array<uint32_t,32> zero{};
            glBindBuffer(GL_SHADER_STORAGE_BUFFER,buffers[2]); glBufferSubData(GL_SHADER_STORAGE_BUFFER,0,sizeof(zero),zero.data());
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER,0,buffers[2]);
            glUseProgram(pixel);
            const auto ui = [&](const char* name,int value) { glUniform1i(glGetUniformLocation(pixel,name),value); };
            ui("persistent_hierarchy_preview_enabled",1); ui("persistent_hierarchy_root_count",1);
            ui("persistent_hierarchy_page_capacity",1u+archive->page_capacity());
            ui("persistent_hierarchy_cow_parent_override_enabled",1); ui("gpu_paint_cow_parent_sparse_draw",1);
            ui("persistent_hierarchy_cow_parent_root_count",1); ui("persistent_hierarchy_cow_parent_root_capacity",cache.root_capacity);
            ui("persistent_hierarchy_cow_parent_page_count",archive->page_capacity());
            ui("persistent_hierarchy_cow_parent_page_capacity",archive->page_capacity());
            ui("persistent_hierarchy_cow_parent_base_page_capacity",1);
            ui("persistent_hierarchy_cow_base_page_capacity",1u+archive->page_capacity());
            ui("persistent_hierarchy_cow_parent_archive_block_count",flat?0:int(archive->blocks.size()));
            ui("persistent_hierarchy_cow_parent_override_buffer",0); ui("gpu_paint_fault_details_enabled",1);
            ui("persistent_hierarchy_fault_probe_only",1); // Production diagnostics require the fault-probe pass.
            const GLuint block=glGetProgramResourceIndex(pixel,GL_SHADER_STORAGE_BLOCK,"PaintLookupFaultDetails");
            check(block!=GL_INVALID_INDEX,"high Page fault block"); glShaderStorageBlockBinding(pixel,block,0);
            glUniform3fv(glGetUniformLocation(pixel,"probe_bary"),1,bary[child].data());
            glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_BUFFER,cache.texture);
            glClearColor(0,0,0,0); glClear(GL_COLOR_BUFFER_BIT|GL_DEPTH_BUFFER_BIT);
            glDrawArrays(GL_TRIANGLES,0,3); glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
            Pixel result{}; glReadPixels(0,0,1,1,GL_RGBA,GL_FLOAT,result.data());
            glReadPixels(0,0,1,1,GL_DEPTH_COMPONENT,GL_FLOAT,&result[4]);
            std::array<uint32_t,32> details{};
            glBindBuffer(GL_COPY_READ_BUFFER,buffers[2]); glGetBufferSubData(GL_COPY_READ_BUFFER,0,sizeof(details),details.data());
            std::cout << "high_virtual_page block=" << virtual_block << " virtual_words=" << uint64_t(slot-1u)*20u
                << " child=" << child << " rgba=" << result[0] << ',' << result[1] << ',' << result[2] << ',' << result[3]
                << " depth=" << result[4] << " lookup_faults=" << details[0]
                << " fault_reason=" << details[1] << " resident_bytes=" << cache.resident_bytes << '\n';
            check(glGetError()==GL_NO_ERROR,"high Page fragment GL error");
            if (valid) check(result[3]==1.f && result[4]==.5f && details[0]==0u,
                "high virtual parent Page must preserve complete production RGBA/depth");
            else check(result[3]==0.f && result[4]==1.f && details[0]==1u,
                "invalid high virtual parent Page must retain strict lookup fault/depth rejection");
            return result;
        };
        for (unsigned c=0;c<4;++c) {
            dispatch(c,true);
            const auto sample=draw(c,true);
            if (virtual_block==0u) low_pixels[c]=sample;
            else check(sample==low_pixels[c],"high Page colour/depth differs from low-address oracle");
        }
        uint32_t unchanged[4]{}; glBindBuffer(GL_COPY_READ_BUFFER,cache.buffer);
        glGetBufferSubData(GL_COPY_READ_BUFFER,GLintptr(payload_word)*4,sizeof(unchanged),unchanged);
        check(unchanged[0]==1u && unchanged[1]==1u && unchanged[2]==UINT32_MAX,
            "production COW probe modified immutable parent payload");
        if (virtual_block!=0u) {
            for (uint32_t invalid : {UINT32_MAX,cache.cached_block_capacity,UINT32_MAX-1u}) {
                set_directory(invalid); dispatch(0u,false); draw(0u,false);
            }
            set_directory(resident_slot);
            uint32_t generation=8u;
            glBindBuffer(GL_COPY_WRITE_BUFFER,cache.buffer); glBufferSubData(GL_COPY_WRITE_BUFFER,GLintptr(payload_word+17u)*4,4,&generation);
            dispatch(0u,false,true); draw(0u,false);
            generation=7u; glBufferSubData(GL_COPY_WRITE_BUFFER,GLintptr(payload_word+17u)*4,4,&generation);
            // The same high address is never valid as an unpaged flat texel.
            draw(0u,false,true);
            dispatch(0u,true); check(draw(0u,true)==low_pixels[0],"high Page recovery lost original data");
        }
        cache.release();
    }
    glUseProgram(0); glDisable(GL_DEPTH_TEST);
    for (unsigned binding : {0u,1u,8u}) glBindBufferBase(GL_SHADER_STORAGE_BUFFER,binding,0);
    glBindTexture(GL_TEXTURE_BUFFER,0); glBindBuffer(GL_SHADER_STORAGE_BUFFER,0);
    glDeleteBuffers(4,buffers); glDeleteProgram(pixel); glDeleteProgram(compute);
    glBindFramebuffer(GL_FRAMEBUFFER,GLuint(old_fbo));
    glViewport(old_viewport[0],old_viewport[1],old_viewport[2],old_viewport[3]);
    glDeleteTextures(2,textures); glDeleteFramebuffers(1,&fbo);
}

// Observe the external GL boundary while forwarding every production upload.
struct PageUploadObserver {
    struct Call { GLuint buffer; GLintptr offset; GLsizeiptr bytes; };
    std::array<Call, 256u> calls{};
    size_t count = 0u;
    bool overflow = false;
    decltype(glad_glBufferSubData) saved = nullptr;
    static PageUploadObserver* active;
    PageUploadObserver() : saved(glad_glBufferSubData) {
        check(active == nullptr, "nested Page upload observer");
        active = this; glad_glBufferSubData = &forward;
    }
    ~PageUploadObserver() { glad_glBufferSubData = saved; active = nullptr; }
    static void APIENTRY forward(GLenum target, GLintptr offset, GLsizeiptr bytes, const void* data) {
        auto& observer = *active;
        if (target == GL_COPY_WRITE_BUFFER) {
            GLint buffer = 0; glGetIntegerv(GL_COPY_WRITE_BUFFER_BINDING, &buffer);
            if (observer.count < observer.calls.size())
                observer.calls[observer.count++] = {GLuint(buffer), offset, bytes};
            else observer.overflow = true;
        }
        observer.saved(target, offset, bytes, data);
    }
    size_t payload_calls(GLuint buffer, uint64_t first_byte) const {
        size_t result = 0u;
        for (size_t i = 0u; i < count; ++i)
            result += calls[i].buffer == buffer && uint64_t(calls[i].offset) >= first_byte;
        return result;
    }
};
PageUploadObserver* PageUploadObserver::active = nullptr;

static void check_display_upload_batches(GLuint work)
{
    const char* enabled = std::getenv("CREALITY_GPU_PAINT_PAGE_UPLOAD_BATCH");
    check(!enabled || std::strcmp(enabled, "0") != 0,
        "display upload regression requires PAGE_UPLOAD_BATCH enabled");
    constexpr uint32_t roots = 62u, primary_roots = 13u;
    std::shared_ptr<const GpuPaintWorkingPageArchive> source;
    for (uint32_t facet = 0u; facet < roots; ++facet) {
        const uint32_t base = 32u + (source ? source->page_capacity() : 0u);
        GpuPaintArchivePage page{};
        for (uint32_t child = 0u; child < 4u; ++child) {
            page[child * 4u] = facet % 6u; page[child * 4u + 1u] = 1u;
            page[child * 4u + 2u] = UINT32_MAX;
        }
        page[16] = UINT32_MAX; page[17] = 7u; page[18] = 3u;
        source = GpuPaintWorkingPageArchive::prepare(source, 64u, 32u,
            {{base, {facet}, {{255u, 3u, base, 7u}}, {page}}});
        check(bool(source), "display upload archive preparation");
    }
    auto archive = std::make_shared<GpuPaintWorkingPageArchive>(*source);
    archive->host_bytes = 0u;
    for (uint32_t block = 0u; block < roots; ++block) {
        auto pages = std::make_shared<GpuPaintWorkingPageArchive::Block>();
        pages->assign(block + 1u == roots ? 3u : kGpuPaintArchivePagesPerBlock,
            (*source->blocks[block])[0]);
        for (size_t page = 0u; page < pages->size(); ++page)
            (*pages)[page][19] = block * 5003u + uint32_t(page);
        archive->host_bytes += pages->size() * sizeof(GpuPaintArchivePage);
        archive->blocks[block] = std::move(pages);
    }
    GLuint header = 0u; uint32_t words[24]{}; words[3] = 64u;
    glGenBuffers(1, &header); glBindBuffer(GL_SHADER_STORAGE_BUFFER, header);
    glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(words), words, GL_STATIC_DRAW);
    const GpuPaintWorkingPageArchive& expected_archive = *archive;
    const auto verify = [&](const GpuPaintWorkingPageCache& cache, GLuint buffer,
                            uint32_t first, uint32_t end) {
        glBindBuffer(GL_COPY_READ_BUFFER, buffer);
        std::array<uint32_t, 64u> source_directory{};
        glGetBufferSubData(GL_COPY_READ_BUFFER, 0, sizeof(source_directory), source_directory.data());
        for (uint32_t facet = 0u; facet < source_directory.size(); ++facet)
            check(source_directory[facet] == (facet < roots ? facet : UINT32_MAX),
                "display upload changed a source-facet directory entry");
        std::vector<GpuPaintArchiveNode> root_nodes(roots);
        glGetBufferSubData(GL_COPY_READ_BUFFER,
            GLintptr(64u + cache.root_capacity) * 4u,
            GLsizeiptr(root_nodes.size() * sizeof(GpuPaintArchiveNode)), root_nodes.data());
        for (uint32_t root = 0u; root < roots; ++root)
            check(root_nodes[root] == expected_archive.roots[root].node,
                "display upload changed an immutable root value");
        const uint64_t map = 64u + uint64_t(cache.root_capacity) * 5u;
        std::array<uint32_t, 62u> directory{};
        glGetBufferSubData(GL_COPY_READ_BUFFER, GLintptr(map * 4u), sizeof(directory), directory.data());
        std::vector<GpuPaintArchivePage> observed(kGpuPaintArchivePagesPerBlock);
        for (uint32_t block = 0u; block < roots; ++block) {
            if (block < first || block >= end) {
                check(directory[block] == UINT32_MAX, "display upload mapped a different range's block");
                continue;
            }
            check(directory[block] < end - first, "display upload lost a resident block slot");
            const auto& expected = *archive->blocks[block];
            const uint64_t payload = map + cache.block_directory_capacity +
                uint64_t(directory[block]) * kGpuPaintArchiveBlockWords;
            glGetBufferSubData(GL_COPY_READ_BUFFER, GLintptr(payload * 4u),
                GLsizeiptr(expected.size() * sizeof(GpuPaintArchivePage)), observed.data());
            check(std::equal(expected.begin(), expected.end(), observed.begin()),
                "display upload or low-memory fallback changed payload bytes");
        }
        check(glGetError() == GL_NO_ERROR, "display upload verification GL error");
    };
    // 0: normal; 1: legacy scratch only; 2: neither; 3: private producer quota.
    for (unsigned pressure = 0u; pressure < 4u; ++pressure) {
        const uint64_t before = Slic3r::surface_paint_host_memory().stats().used_bytes;
        GpuPaintWorkingPageCache cache;
        check(cache.create(archive, work, header, primary_roots) &&
            cache.build_display_segments(49u, 128ull << 20u) &&
            cache.display_segment_count() == 2u, "display upload segmented fixture");
        PageUploadObserver observer;
        check(cache.prepare_draw(0u) == primary_roots, "display upload primary range");
        const uint64_t payload_byte = (64u + uint64_t(cache.root_capacity) * 5u +
            cache.block_directory_capacity) * 4u;
        check(observer.count != 0u && !observer.overflow,
            "GL forwarding observer did not see production cache uploads");
        check(observer.payload_calls(cache.buffer, payload_byte) == 2u,
            "primary cache must retain its original bounded upload batches");
        struct RestoreBudget {
            uint64_t limit = Slic3r::surface_paint_host_memory().stats().limit_bytes;
            uint64_t rejections = Slic3r::surface_paint_host_memory_thread_rejections();
            ~RestoreBudget() {
                Slic3r::surface_paint_host_memory().set_limit(limit);
                Slic3r::surface_paint_host_memory_thread_rejections() = rejections;
            }
        } restore;
        if (pressure == 0u) {
            RestoreBudget restore_clone;
            auto& memory = Slic3r::surface_paint_host_memory();
            const auto before_clone = memory.stats().used_bytes;
            const auto original_buffer = cache.buffer;
            const auto original_pins = cache.pinned_block_count();
            GpuPaintWorkingPageCache clone;
            memory.set_limit(before_clone);
            check(!clone.create(archive, work, header, primary_roots),
                "page cache create bypassed exhausted host ledger");
            check(!clone.archive && !clone.buffer && !clone.texture && memory.stats().used_bytes == before_clone,
                "page cache host refusal retained private owners or GL names");
            memory.set_limit(restore_clone.limit);
            check(clone.create(archive, work, header, primary_roots) && memory.stats().used_bytes > before_clone,
                "page cache persistent directories escaped host accounting");
            const auto charged_clone = memory.stats().used_bytes;
            memory.set_limit(charged_clone);
            bool probe_refused = false, pin_refused = false;
            try { (void)clone.required_pin_blocks({0u}); }
            catch (const std::bad_alloc&) { probe_refused = true; }
            try { (void)clone.pin_roots({0u}); }
            catch (const std::bad_alloc&) { pin_refused = true; }
            check(probe_refused && pin_refused && clone.pinned_block_count() == 0u &&
                clone.last_pin_required_blocks == 0u && memory.stats().used_bytes == charged_clone &&
                clone.buffer && clone.texture && glIsBuffer(clone.buffer),
                "page cache host refusal invented a pin count or changed empty ownership");
            clone.clear_pins();
            check(memory.stats().used_bytes == charged_clone,
                "clearing empty pins released retained directory charges");
            memory.set_limit(restore_clone.limit);
            check(clone.pin_roots({0u}) && clone.pinned_block_count() == 1u &&
                clone.last_pin_required_blocks == 1u, "page cache retained-pin host fixture");
            const auto charged_pins = memory.stats().used_bytes;
            memory.set_limit(charged_pins);
            probe_refused = pin_refused = false;
            try { (void)clone.required_pin_blocks({1u}); }
            catch (const std::bad_alloc&) { probe_refused = true; }
            try { (void)clone.pin_roots({1u}); }
            catch (const std::bad_alloc&) { pin_refused = true; }
            check(probe_refused && pin_refused && clone.pinned_block_count() == 1u &&
                clone.last_pin_required_blocks == 1u && memory.stats().used_bytes == charged_pins &&
                clone.archive == archive && glIsBuffer(clone.buffer),
                "page cache host refusal changed retained pins, true count or GL ownership");
            clone.clear_pins();
            check(clone.pinned_block_count() == 0u && memory.stats().used_bytes >= charged_clone &&
                memory.stats().used_bytes < charged_pins,
                "clearing pins must retire nodes and retain charged directory capacity");
            memory.set_limit(memory.stats().used_bytes);
            clone.release();
            check(memory.stats().used_bytes == before_clone && !clone.buffer && !clone.texture &&
                !clone.archive && clone.pinned_block_count() == 0u && cache.buffer == original_buffer &&
                cache.archive == archive && cache.pinned_block_count() == original_pins &&
                glIsBuffer(original_buffer),
                "page cache exhausted-quota cleanup retained bytes or changed original cache");
        }
        const uint64_t used = Slic3r::surface_paint_host_memory().stats().used_bytes;
        const uint64_t legacy_bytes = 12u * kGpuPaintArchivePagesPerBlock * sizeof(GpuPaintArchivePage);
        if (pressure == 1u || pressure == 2u) {
            Slic3r::surface_paint_host_memory().set_limit(used + (pressure == 1u ? legacy_bytes + 32u : 0u));
            Slic3r::surface_paint_host_memory_thread_rejections() += 7u;
        }
        std::unique_ptr<Slic3r::SurfacePaintHostMemoryScope> private_scope;
        if (pressure == 3u) {
            private_scope = std::make_unique<Slic3r::SurfacePaintHostMemoryScope>(legacy_bytes + 32u);
            private_scope->rejected_bytes = 73u;
        }
        const auto rejections = Slic3r::surface_paint_host_memory_thread_rejections();
        check(cache.prepare_draw(primary_roots) == roots - primary_roots,
            "display upload failed under scratch pressure");
        GLuint child_buffer = 0u;
        for (size_t call = 0u; call < observer.count; ++call)
            if (observer.calls[call].buffer != cache.buffer &&
                uint64_t(observer.calls[call].offset) >= payload_byte)
                child_buffer = observer.calls[call].buffer;
        check(child_buffer != 0u && !observer.overflow, "display upload did not use a real child buffer");
        const size_t uploads = observer.payload_calls(child_buffer, payload_byte);
        verify(cache, cache.buffer, 0u, primary_roots);
        verify(cache, child_buffer, primary_roots, roots);
        const size_t calls_before = observer.count;
        check(cache.prepare_draw(primary_roots) == roots - primary_roots &&
            observer.count == calls_before, "resident display range reuploaded immutable pages");
        if (pressure == 0u)
            check(uploads > 0u && uploads <= 2u,
                "display child exceeded two bounded payload uploads for 48 full blocks and a short tail");
        else if (pressure == 1u || pressure == 3u) {
            check(uploads > 1u && uploads <= 5u,
                "display child did not retry the original upload batch under memory pressure");
            check(Slic3r::surface_paint_host_memory_thread_rejections() == rejections,
                "failed optional display scratch poisoned the successful legacy fallback");
            check(Slic3r::surface_paint_host_memory().stats().used_bytes <= used + legacy_bytes + 32u,
                "display scratch exceeded its hard host budget");
        } else {
            check(uploads == 49u, "display child lost the original unbatched low-memory fallback");
            check(Slic3r::surface_paint_host_memory().stats().used_bytes == used,
                "rejected display scratch retained host memory");
        }
        if (private_scope) {
            check(private_scope->valid && private_scope->used_bytes == legacy_bytes + 32u &&
                private_scope->rejected_bytes == 73u,
                "optional display scratch changed the private producer quota or rejection evidence");
            private_scope->close();
        }
        std::cout << "DisplayUpload pressure=" << pressure << " primary_payload_calls=2 child_payload_calls="
                  << uploads << " exact_blocks=" << roots << " exact_short_tail_pages=3\n";
        cache.release();
        std::cout << "DisplayUploadRelease before_bytes=" << before << " after_bytes="
            << Slic3r::surface_paint_host_memory().stats().used_bytes << " primary_staging_bytes="
            << cache.upload_staging_bytes() << '\n';
        check(Slic3r::surface_paint_host_memory().stats().used_bytes == before,
            "display upload retained scratch after cache release");
    }
    glDeleteBuffers(1, &header);
}

void test_cpu_sparse_page_runtime(GLuint work, GLuint publish, const char* output,const char* resources);
std::string test_large_regional_oracle_cpu_runtime();
std::string test_original_page_predicate_cpu_runtime(const char* config);
std::string test_original_page_reuse_self_test_runtime();

static void test_pending_fill_hover_motion()
{
    PageFill::PageFillSession hover;
    hover.move(0, 1070u, Slic3r::Vec3f(1.f, 2.f, 3.f));
    const auto first = hover.observation();
    check(first.status == PageFill::HoverStatus::Pending, "first hover must start a request");
    for (int i = 1; i <= 7; ++i)
        hover.move(0, 1070u, Slic3r::Vec3f(1.f + i * .001f, 2.f, 3.f));
    check(hover.observation().request == first.request,
        "same-facet motion before the first render restarted the pending hover");
    hover.move(0, 1071u, Slic3r::Vec3f(2.f, 3.f, 4.f));
    const auto latest = hover.observation();
    check(latest.status == PageFill::HoverStatus::Pending && latest.request == first.request && latest.facet == 1071u,
        "pending connected hover must coalesce motion and retain the latest facet before render");
    hover.move(1, 1071u, Slic3r::Vec3f(2.f, 3.f, 4.f));
    check(hover.observation().request > first.request && hover.observation().mesh == 1,
        "moving to another mesh must replace the pending hover");
    hover.move(-1, UINT32_MAX, Slic3r::Vec3f::Zero());
    check(hover.observation().status == PageFill::HoverStatus::Inactive, "leaving mesh must cancel hover");
}

void test_clipped_brush_runtime(GLuint program, GLuint publish);
void test_large_root_checkpoint(GLuint program, GLuint publish);
void test_cow_root_recovery(GLuint program, GLuint publish, GLuint fault_program, GLuint pressure_program);

int main(int argc, char** argv) try
{
    std::cout << std::unitbuf;
    if (argc == 2 && std::string(argv[1]) == "--page-fill-motion-cpu") {
        test_pending_fill_hover_motion();
        std::cout << "pending fill hover motion passed\n";
        return 0;
    }
    if(argc==2&&std::string(argv[1])=="--original-page-reuse-self-test") {
        std::cout<<test_original_page_reuse_self_test_runtime()<<'\n';return 0;
    }
    if(argc==3&&std::string(argv[1])=="--original-page-predicate-cpu") {
        std::cout<<test_original_page_predicate_cpu_runtime(argv[2])<<'\n';return 0;
    }
    if(argc==2&&std::string(argv[1])=="--large-regional-oracle-cpu-only") {
        const auto result=test_large_regional_oracle_cpu_runtime();
        std::cout<<result<<'\n';return 0;
    }
    {
        // A CPU-only/private selector may release before GL entry points load.
        GpuPaintFillComponents no_context;
        no_context.release_gpu_resources();
        no_context.release_gpu_resources();
        check(no_context.retained_gpu_bytes() == 0u && no_context.pending_host_bytes() == 0u,
            "empty fill release requires a GL context");
    }
    const bool height_bound_only = argc == 3 && std::string(argv[2]) == "--height-bound-work-only";
    const bool ordered_precision_only = argc == 3 && std::string(argv[2]) == "--ordered-precision-only";
    const bool adaptive_only = argc == 3 && std::string(argv[2]) == "--adaptive-only";
    const bool fill_layout_only = argc == 3 && std::string(argv[2]) == "--fill-layout-only";
    const bool page_fill_session_only = argc == 3 && std::string(argv[2]) == "--page-fill-session-only";
    if (page_fill_session_only || argc == 2) {
        test_pending_fill_hover_motion();
        // Keep the new adjacency regression on the registered full-gate entry
        // as well as the focused native replay. No visible GUI FPS claim here.
        Slic3r::SurfacePaintHostMemoryScope scope(128ull<<20);
        namespace replay=Slic3r::GUI::PageHoverTest::cpu_sparse::region_graph_replay;
        replay::edge_index_guards();replay::canonical_order();
        replay::indexed_contacts();replay::indexed_depth31();replay::dense_contacts();
        check(scope.valid&&scope.used_bytes==0u,"indexed fill regression Host ownership");
        std::cout<<"Indexed fill exactness, depth31, cancellation, bounded scratch and linear child reads passed\n";
    }
    const bool sealed_residency_only = argc == 3 && std::string(argv[2]) == "--sealed-residency-only";
    const bool cow_admission_floor_only = argc == 3 && std::string(argv[2]) == "--cow-admission-floor-only";
    const bool archive_worker_recovery_only = argc == 3 && std::string(argv[2]) == "--archive-worker-recovery-only";
    const bool brush_tail_guards_only = argc == 3 && std::string(argv[2]) == "--brush-tail-guards-only";
    const bool brush_work_suspend_only = argc == 3 && std::string(argv[2]) == "--brush-work-suspend-only";
    const bool frozen_brush_input_only = argc == 3 && std::string(argv[2]) == "--frozen-brush-input-only";
    const bool height_drag_only = argc == 5 && std::string(argv[2]) == "--height-drag-only";
    const bool height_work_schedule_only = argc == 3 && std::string(argv[2]) == "--height-work-schedule-only";
    const bool height_replay_lifetime_only = argc == 3 && std::string(argv[2]) == "--height-replay-lifetime-only";
    const bool height_retired_history_only = argc == 3 && std::string(argv[2]) == "--height-retired-history-only";
    const bool height_retired_uniform_only = argc == 3 && std::string(argv[2]) == "--height-retired-uniform-origin-only";
    const bool height_retired_mixed_only = argc == 3 && std::string(argv[2]) == "--height-retired-mixed-origin-only";
    const bool height_replay_program_only = argc == 3 && std::string(argv[2]) == "--height-replay-program-binding-only";
    const bool height_replay_quota_only = argc == 3 && std::string(argv[2]) == "--height-replay-post-seed-quota-only";
    const bool cow_root_recovery_only = argc == 3 && std::string(argv[2]) == "--cow-root-recovery-only";
    const bool large_root_only = argc == 3 && std::string(argv[2]) == "--large-root-checkpoint-only";
    const bool clipped_brush_only = argc == 3 && std::string(argv[2]) == "--clipped-brush-only";
    const bool barycentric_only = argc == 3 && std::string(argv[2]) == "--barycentric-only";
    const bool pending_preview_only = argc == 3 && std::string(argv[2]) == "--pending-preview-only";
    const bool display_upload_only = argc == 3 && std::string(argv[2]) == "--display-upload-only";
    const bool cone_only = (argc == 3 || argc == 5) && std::string(argv[2]) == "--cone-penup-only";
    const bool cpu_sparse_page_only = (argc == 3 || argc == 5) && std::string(argv[2]) == "--cpu-sparse-page-only";
    const bool fill_only = (argc == 3 || argc == 5) && std::string(argv[2]) == "--brush-page-fill-only";
    const bool height_triangle_only = (argc == 3 || argc == 5) && std::string(argv[2]) == "--height-triangle-only";
    const bool height_private_only = (argc == 3 || argc == 5) && std::string(argv[2]) == "--height-private-scratch-only";
    const bool clipped_fill_only = (argc == 3 || argc == 5) && std::string(argv[2]) == "--clipped-fill-only";
    const bool imported_origin_only = (argc == 3 || argc == 5) && std::string(argv[2]) == "--imported-origin-history-only";
    const bool actual_source_camera_only = (argc == 3 || argc == 5) && std::string(argv[2]) == "--actual-source-camera-only";
    const bool span_only = (argc == 3 || argc == 5) && std::string(argv[2]) == "--region-span-performance-only";
    const bool large_brush = (argc == 3 || argc == 5) && std::string(argv[2]) == "--large-brush-performance-only";
    const bool large_brush_red = (argc == 3 || argc == 5) && std::string(argv[2]) == "--large-brush-red-only";
    const bool large_page_cost = argc == 4 && std::string(argv[2]) == "--current-page-large-cost";
    const bool actual_large = (argc == 4 || argc == 6) && std::string(argv[2]) == "--actual-large-brush";
    const bool actual_large_geometry = (argc == 4 || argc == 6) && std::string(argv[2]) == "--actual-large-brush-stl-geometry";
    const bool actual_height_erase = (argc == 4 || argc == 6) && std::string(argv[2]) == "--actual-large-height-erase-only";
    check(argc == 2 || height_drag_only || sealed_residency_only || ordered_precision_only || height_bound_only || adaptive_only || fill_layout_only || cow_admission_floor_only || archive_worker_recovery_only || brush_tail_guards_only || brush_work_suspend_only || frozen_brush_input_only || large_root_only || cow_root_recovery_only || barycentric_only || pending_preview_only || clipped_brush_only || large_page_cost || display_upload_only || page_fill_session_only || height_work_schedule_only || height_replay_lifetime_only || height_retired_history_only ||
        height_retired_uniform_only || height_retired_mixed_only || height_replay_quota_only || height_replay_program_only || (argc == 4 && !large_page_cost && !actual_large && !actual_large_geometry && !actual_height_erase) ||
        ((cpu_sparse_page_only || cone_only || fill_only || height_triangle_only || height_private_only || clipped_fill_only || imported_origin_only || actual_source_camera_only || span_only || large_brush || large_brush_red) &&
         (argc == 3 || (argc == 5 && std::string(argv[3]) == "--metrics"))) ||
        ((actual_large || actual_large_geometry || actual_height_erase) && (argc == 4 || std::string(argv[4]) == "--metrics")),
        "pass shaders directory [real STL path fraction | focused replay [--metrics path.json] | --actual-large-brush[-stl-geometry] model.3mf [--metrics path.json] | --actual-large-height-erase-only model.3mf [--metrics path.json]]");
    WNDCLASSA klass{}; klass.style = CS_OWNDC; klass.lpfnWndProc = DefWindowProcA;
    klass.hInstance = GetModuleHandleA(nullptr); klass.lpszClassName = "PaintArchiveValidation";
    check(RegisterClassA(&klass) != 0, "window class");
    HWND window = CreateWindowA(klass.lpszClassName, "", WS_OVERLAPPED, 0, 0, 32, 32, nullptr, nullptr, klass.hInstance, nullptr);
    check(window != nullptr, "hidden window");
    HDC dc = GetDC(window);
    PIXELFORMATDESCRIPTOR format{}; format.nSize = sizeof(format); format.nVersion = 1;
    format.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL; format.iPixelType = PFD_TYPE_RGBA; format.cColorBits = 24;
    check(SetPixelFormat(dc, ChoosePixelFormat(dc, &format), &format) != 0, "pixel format");
    HGLRC context = wglCreateContext(dc); check(context && wglMakeCurrent(dc, context), "GL context");
    check(gladLoadGL(load_gl) && GLAD_GL_VERSION_4_3, "hardware OpenGL 4.3 required");
    std::cout << "GL: " << glGetString(GL_VERSION) << ", " << glGetString(GL_RENDERER) << '\n';
    const std::string root = argv[1];
    if (barycentric_only) {
        check_hierarchy_center_edges(read(root + "/surface_paint/gpu_paint_gouraud.vs"),
            read(root + "/surface_paint/gpu_paint_gouraud.fs"));
        wglMakeCurrent(nullptr, nullptr); wglDeleteContext(context);
        ReleaseDC(window, dc); DestroyWindow(window);
        std::cout << "Focused barycentric GL 1.40/4.30 regression complete; hidden context closed\n";
        return 0;
    }
    if (ordered_precision_only || height_bound_only || adaptive_only || fill_layout_only || large_root_only || cow_root_recovery_only || page_fill_session_only || argc == 2)
        Slic3r::set_resources_dir(std::filesystem::path(root).parent_path().parent_path().string());
    if (pending_preview_only) {
        check_cached_pending_overlay(read(root + "/surface_paint/gpu_paint_gouraud.fs"));
        check_source_pending_msaa(read(root + "/surface_paint/gpu_paint_gouraud.vs"), read(root + "/surface_paint/gpu_paint_gouraud.fs"));
        wglMakeCurrent(nullptr, nullptr); wglDeleteContext(context);
        ReleaseDC(window, dc); DestroyWindow(window);
        std::cout << "Focused pending preview GL regression complete; hidden context closed\n";
        return 0;
    }
    const auto work_source = read(root + "/surface_paint/gpu_surface_paint_persistent_hierarchy_work.cs");
    GLuint work = link({compile(GL_COMPUTE_SHADER, work_source)});
    if (fill_layout_only) {
        GLuint publish = link({compile(GL_COMPUTE_SHADER, read(root + "/surface_paint/gpu_surface_paint_persistent_hierarchy_publish.cs"))});
        fill_page_layout_regression::run_gl(work, publish);
        glDeleteProgram(publish); glDeleteProgram(work);
        wglMakeCurrent(nullptr, nullptr); wglDeleteContext(context);
        ReleaseDC(window, dc); DestroyWindow(window);
        return 0;
    }
    if (cow_root_recovery_only || large_root_only) {
        GLuint publish = link({compile(GL_COMPUTE_SHADER, read(root + "/surface_paint/gpu_surface_paint_persistent_hierarchy_publish.cs"))});
        if (cow_root_recovery_only) {
            auto fault_source = work_source;
            const std::string marker = "if (override_index >= u_root_override_capacity) {";
            const auto offset = fault_source.find(marker);
            check(offset != std::string::npos, "root overflow fault injection site");
            fault_source.insert(offset + marker.size(), "\natomicOr(control.error_flags, ERROR_WDIAG_CHILDREN_CAS);\n");
            const GLuint fault = link({compile(GL_COMPUTE_SHADER, fault_source)});
            auto pressure_source = work_source;
            pressure_source.insert(offset + marker.size(), "\natomicOr(control.overflow_flags, OVERFLOW_WORK | OVERFLOW_FRONTIER);\n");
            const GLuint pressure = link({compile(GL_COMPUTE_SHADER, pressure_source)});
            test_cow_root_recovery(work, publish, fault, pressure);
            glDeleteProgram(pressure);
            glDeleteProgram(fault);
        }
        else test_large_root_checkpoint(work, publish);
        glDeleteProgram(publish); glDeleteProgram(work);
        wglMakeCurrent(nullptr, nullptr); wglDeleteContext(context);
        ReleaseDC(window, dc); DestroyWindow(window);
        return 0;
    }
    if (clipped_brush_only) {
        check_work_relation_boundaries(work_source);
        GLuint publish = link({compile(GL_COMPUTE_SHADER, read(root + "/surface_paint/gpu_surface_paint_persistent_hierarchy_publish.cs"))});
        test_clipped_brush_runtime(work, publish);
        glDeleteProgram(publish); glDeleteProgram(work);
        wglMakeCurrent(nullptr, nullptr); wglDeleteContext(context);
        ReleaseDC(window, dc); DestroyWindow(window);
        return 0;
    }
    if (display_upload_only) {
        check_display_upload_batches(work);
        glDeleteProgram(work);
        wglMakeCurrent(nullptr, nullptr); wglDeleteContext(context);
        ReleaseDC(window, dc); DestroyWindow(window);
        std::cout << "Focused display upload GL regression complete; hidden context closed\n";
        return 0;
    }
    const GLint height_history_complete = glGetUniformLocation(work, "u_height_history_complete");
    check(height_history_complete >= 0, "retained height history proof uniform missing");
    GLuint height_history_default = 1u;
    glGetUniformuiv(work, height_history_complete, &height_history_default);
    check(height_history_default == 0u, "unproven height history must reject the shortcut by default");
#ifdef GPU_PAINT_TEST_WORKING_RUNTIME
    if (height_bound_only) {
        GLuint publish = link({compile(GL_COMPUTE_SHADER,
            read(root + "/surface_paint/gpu_surface_paint_persistent_hierarchy_publish.cs"))});
        test_height_bound_real_work_three_cases(work, publish);
        glDeleteProgram(publish); glDeleteProgram(work);
        wglMakeCurrent(nullptr, nullptr); wglDeleteContext(context);
        ReleaseDC(window, dc); DestroyWindow(window);
        return 0;
    }
    if (ordered_precision_only || adaptive_only) {
        GLuint publish = link({compile(GL_COMPUTE_SHADER,
            read(root + "/surface_paint/gpu_surface_paint_persistent_hierarchy_publish.cs"))});
        test_ordered_precision_rejection(work, publish);
        glDeleteProgram(publish);
        if (ordered_precision_only) {
            glDeleteProgram(work);
            wglMakeCurrent(nullptr, nullptr); wglDeleteContext(context);
            ReleaseDC(window, dc); DestroyWindow(window);
            return 0;
        }
    }
    if (adaptive_only) {
        auto red = work_source;
        const auto chooser = red.find("uint choose_subdivision(");
        check(chooser != std::string::npos, "production adaptive split chooser absent");
        red.insert(red.find('{', chooser) + 1u, "\n    return 0u;\n");
        GLuint reference = link({compile(GL_COMPUTE_SHADER, red)});
        GLuint publish = link({compile(GL_COMPUTE_SHADER,
            read(root + "/surface_paint/gpu_surface_paint_persistent_hierarchy_publish.cs"))});
        test_adaptive_height(work, reference, publish);
        test_adaptive_stroke_replacement(work, publish);
        test_adaptive_ordered_brush(work, publish);
        glDeleteProgram(publish); glDeleteProgram(reference); glDeleteProgram(work);
        wglMakeCurrent(nullptr, nullptr); wglDeleteContext(context);
        ReleaseDC(window, dc); DestroyWindow(window);
        return 0;
    }
    if (height_drag_only || sealed_residency_only || cow_admission_floor_only || archive_worker_recovery_only || brush_tail_guards_only || brush_work_suspend_only || frozen_brush_input_only || large_page_cost || cpu_sparse_page_only || page_fill_session_only || height_work_schedule_only || height_replay_lifetime_only || height_retired_history_only || height_retired_uniform_only || height_retired_mixed_only || height_replay_quota_only || height_replay_program_only || cone_only || fill_only || height_triangle_only || height_private_only || clipped_fill_only || imported_origin_only || actual_source_camera_only || span_only || large_brush || large_brush_red || actual_large || actual_large_geometry || actual_height_erase) {
        GLuint publish = link({compile(GL_COMPUTE_SHADER,
            read(root + "/surface_paint/gpu_surface_paint_persistent_hierarchy_publish.cs"))});
        if (sealed_residency_only) test_sealed_brush_residency(work, publish);
        else if (cow_admission_floor_only) test_cow_admission_floor(work, publish);
        else if (archive_worker_recovery_only) test_archive_worker_recovery(work, publish);
        else if (brush_tail_guards_only) test_brush_tail_work_guards(work, publish);
        else if (brush_work_suspend_only) test_brush_work_suspend(work, publish);
        else if (frozen_brush_input_only) test_frozen_brush_input_runtime(work, publish);
        else if (page_fill_session_only) test_page_fill_session_implicit_default(work, publish);
        else if (height_drag_only) test_height_mesh_runtime(work, publish, argv[3], 0., argv[4]);
        else if (height_work_schedule_only) test_height_work_schedule_invariance(work, publish);
        else if (height_replay_lifetime_only) test_height_replay_public_lifetime(work, publish);
        else if (height_retired_history_only) test_height_retired_history_invariance(work, publish);
        else if (height_retired_uniform_only) test_height_retired_uniform_origin_invariance(work, publish);
        else if (height_retired_mixed_only) test_height_retired_mixed_origin_invariance(work, publish);
        else if (height_replay_program_only) {
            const GLuint compatible_work = link({compile(GL_COMPUTE_SHADER, work_source)});
            check(compatible_work != 0u && compatible_work != work, "Height replay needs two distinct compatible linked WORK handles");
            test_height_replay_program_replacement(work, compatible_work, publish);
            glDeleteProgram(compatible_work);
        }
        else if (height_replay_quota_only) test_height_replay_post_seed_quota_recovery(work, publish);
        else if (cone_only) test_cone_penup_mesh_runtime(work, publish, argc == 5 ? argv[4] : nullptr);
        else if (cpu_sparse_page_only) {
            const auto resources=std::filesystem::path(root).parent_path().parent_path().string();
            test_cpu_sparse_page_runtime(work,publish,argc==5?argv[4]:nullptr,resources.c_str());
        }
        else if (fill_only) test_brush_page_fill_runtime(work, publish, argc == 5 ? argv[4] : nullptr);
        else if (height_triangle_only) {
            const auto resources = std::filesystem::path(root).parent_path().parent_path().string();
            test_height_triangle_runtime(work,publish,argc==5?argv[4]:nullptr,resources.c_str());
        }
        else if (height_private_only) test_height_private_scratch_runtime(work,publish,argc==5?argv[4]:nullptr);
        else if (clipped_fill_only) {
            const auto resources=std::filesystem::path(root).parent_path().parent_path().string();
            test_clipped_fill_runtime(work,publish,argc==5?argv[4]:nullptr,resources.c_str());
        }
        else if (imported_origin_only) {
            const auto resources=std::filesystem::path(root).parent_path().parent_path().string();
            test_imported_origin_history_runtime(work,publish,argc==5?argv[4]:nullptr,resources.c_str());
        }
        else if (actual_source_camera_only) {
            const auto resources = std::filesystem::path(root).parent_path().parent_path().string();
            test_actual_source_camera_runtime(work, publish, argc == 5 ? argv[4] : nullptr, resources.c_str());
        }
        else if (span_only) test_region_span_performance_runtime(work, publish, argc == 5 ? argv[4] : nullptr);
        else if (large_page_cost) test_current_page_large_cost_runtime(work,publish,argv[3]);
        else if (actual_large) test_actual_large_brush_runtime(work, publish, argv[3], argc == 6 ? argv[5] : nullptr);
        else if (actual_large_geometry) test_actual_large_brush_geometry_runtime(work, publish, argv[3], argc == 6 ? argv[5] : nullptr);
        else if (actual_height_erase) test_actual_large_height_erase_runtime(work, publish, argv[3], argc == 6 ? argv[5] : nullptr);
        else test_large_brush_performance_runtime(work, publish, argc == 5 ? argv[4] : nullptr, large_brush_red);
        glDeleteProgram(publish); glDeleteProgram(work);
        wglMakeCurrent(nullptr, nullptr); wglDeleteContext(context);
        ReleaseDC(window, dc); DestroyWindow(window);
        std::cout << "Focused replay GL resources released; hidden context closed\n";
        return 0;
    }
#endif
    check_display_upload_batches(work);
    GLuint render = link({compile(GL_VERTEX_SHADER, read(root + "/surface_paint/gpu_paint_gouraud.vs")), compile(GL_FRAGMENT_SHADER, read(root + "/surface_paint/gpu_paint_gouraud.fs"))});
    check_parent_only_vertex_ownership(read(root + "/surface_paint/gpu_paint_gouraud.vs"));
#ifndef GPU_PAINT_TEST_PAGE_RESIDENCY_ONLY
    check_hierarchy_center_edges(read(root + "/surface_paint/gpu_paint_gouraud.vs"),
        read(root + "/surface_paint/gpu_paint_gouraud.fs"));
    check_fill_components(read(root + "/surface_paint/gpu_surface_paint_fill_components.cs"), root);
    check_cached_pending_overlay(read(root + "/surface_paint/gpu_paint_gouraud.fs"));
    check_source_pending_msaa(read(root + "/surface_paint/gpu_paint_gouraud.vs"), read(root + "/surface_paint/gpu_paint_gouraud.fs"));
    check_indexed_height_hover(read(root + "/surface_paint/gpu_paint_source_body.vs"),
        read(root + "/surface_paint/gpu_paint_source_body.fs"),
        read(root + "/surface_paint/gpu_paint_gouraud.vs"),
        read(root + "/surface_paint/gpu_paint_gouraud.fs"));
#endif
    check_high_virtual_parent_pages(work_source,
        read(root + "/surface_paint/gpu_paint_gouraud.fs"), work);
    // Exercise the production parent-page loader, not a duplicate translation.
    auto probe_source = work_source;
    const auto main_pos = probe_source.find("void main()"); check(main_pos != std::string::npos, "compute main missing");
    probe_source.replace(main_pos, 11, "void production_main()");
    probe_source += R"(
uniform uint probe_local_page;
void main() {
    if (gl_GlobalInvocationID.x != 0u) return;
    Node n = read_child_node(u_source_page_capacity + probe_local_page, 0u);
    cow_words[0] = n.state; cow_words[1] = n.tag;
    cow_words[2] = n.child.x; cow_words[3] = n.child.y;
})";
    GLuint probe = link({compile(GL_COMPUTE_SHADER, probe_source)});
    auto fragment_probe = read(root + "/surface_paint/gpu_paint_gouraud.fs");
    fragment_probe.replace(fragment_probe.find("void main()"), 11, "void production_main()");
    fragment_probe += R"(
uniform uint probe_slot;
void main() {
    uvec4 n = persistent_hierarchy_child_record(probe_slot, 0u);
    uvec2 p = persistent_hierarchy_slot_generation_state(probe_slot);
    out_color = vec4(float(n.x), float(p.x), float(p.y), 1.0);
})";
    GLuint pixel_probe = link({compile(GL_VERTEX_SHADER, R"(#version 140
void main() { gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, 0.0, 1.0); })"),
        compile(GL_FRAGMENT_SHADER, fragment_probe)});
    std::shared_ptr<const GpuPaintWorkingPageArchive> archive;
    for (uint32_t i = 0; i < 239; ++i) {
        const uint32_t base = 32 + (archive ? archive->page_capacity() : 0);
        GpuPaintArchivePage p{};
        for (uint32_t c = 0; c < 4; ++c) { p[c*4] = i % 6; p[c*4+1] = 1; p[c*4+2] = UINT32_MAX; }
        p[16] = UINT32_MAX; p[17] = 7; p[18] = 3;
        archive = GpuPaintWorkingPageArchive::prepare(archive, 1000, 32, {{base, {i}, {{255, 3, base, 7}}, {p}}});
        check(bool(archive), "archive preparation");
    }
    GLuint header = 0, result = 0; uint32_t header_words[24]{}; header_words[3] = 1000;
    glGenBuffers(1, &header); glBindBuffer(GL_SHADER_STORAGE_BUFFER, header);
    glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(header_words), header_words, GL_STATIC_DRAW);
    GpuPaintWorkingPageCache cache; check(cache.create(archive, work, header), "GPU cache creation");
    check(cache.prepare_draw(0u, 1u) == 1u && cache.prepare_draw(1u, 1u) == 0u,
        "bounded draw range crossed a cached baseline root");
    std::vector<uint32_t> directory(1000);
    glBindBuffer(GL_COPY_READ_BUFFER, cache.buffer);
    glGetBufferSubData(GL_COPY_READ_BUFFER, 0, directory.size() * 4, directory.data());
    for (uint32_t i = 0; i < 1000; ++i)
        check(directory[i] == (i < 239 ? i : UINT32_MAX), "GPU root directory disagrees with archive");
    const uint64_t fixed_residency = cache.resident_bytes;
    check(cache.cached_block_capacity == 192 && archive->blocks.size() > 192, "test did not exceed GPU cache");
    check(cache.draw_reserve_blocks == 1u && cache.pin_limit_blocks() == 191u, "draw reserve must follow actual root dependencies");
    // A single wide brush used to dead-end even after reducing the dispatch
    // to one segment. This archive gives each source root its own block.
    std::vector<uint32_t> wide_facets;
    GpuPaintPersistentHierarchyWorkingSegment wide_brush;
    for (uint32_t i = 0; i < 197u; ++i) {
        wide_facets.push_back(i);
        GpuPaintSparseFixedPointRootGpuRecord root;
        root.facet_id = i; wide_brush.roots.push_back(root);
    }
    check(!cache.pin_roots(wide_facets) && !cache.failed, "wide brush must exercise cache backpressure");
    const uint64_t admission_uploads = cache.uploaded_bytes, admission_evictions = cache.eviction_count;
    check(cache.required_pin_blocks(wide_facets) == 197u &&
        cache.required_pin_blocks({0u}) == 1u &&
        cache.uploaded_bytes == admission_uploads && cache.eviction_count == admission_evictions,
        "lookahead must not pin, upload or evict a rejected future unit");
    check(cache.pin_roots({0u, 1u}) && cache.required_pin_blocks({1u, 2u}) == 3u,
        "lookahead must include retained pins and deduplicate shared dependencies");
    check(cache.required_pin_blocks({1u, 2u}, false) == 2u && cache.pinned_block_count() == 2u,
        "isolated demand must exclude retained pins without mutating them");
    cache.clear_pins();
    check(cache.pinned_block_count() == 0u && cache.required_pin_blocks({1u, 2u}) == 2u,
        "read-only window retirement must clear retained demand");
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> root_batches;
    check(gpu_paint_partition_working_segment_roots(std::move(wide_brush), 1u, root_batches), "wide brush partition");
    uint32_t sealed_windows = 0;
    for (const auto& batch : root_batches) {
        const auto facet = batch.roots.front().facet_id;
        if (!cache.pin_roots({facet})) {
            cache.clear_pins(); // The runtime seals a checkpoint before doing this.
            ++sealed_windows;
            check(cache.pin_roots({facet}), "one source root must progress after checkpoint");
        }
    }
    check(sealed_windows == (197u - 1u) / cache.pin_limit_blocks() && cache.resident_bytes == fixed_residency,
        "root batches must progress within the existing cache allocation");
    cache.clear_pins();
    check(cache.pin_roots({0,1,2,3,4,5,6,7}), "active roots pin");
    glGenBuffers(1, &result); glBindBuffer(GL_SHADER_STORAGE_BUFFER, result);
    glBufferData(GL_SHADER_STORAGE_BUFFER, 16, nullptr, GL_STREAM_READ);
    GLuint fbo = 0, color = 0;
    glGenTextures(1, &color); glBindTexture(GL_TEXTURE_2D, color);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, 1, 1, 0, GL_RGBA, GL_FLOAT, nullptr);
    glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
    check(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "pixel probe framebuffer");
    glViewport(0,0,1,1);
    const auto verify = [&](uint32_t facet, const GpuPaintWorkingPageCache* selected = nullptr) {
        const auto& parent_cache = selected ? *selected : cache;
        glUseProgram(probe); glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, header);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, result);
        glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_BUFFER, parent_cache.active_display_texture());
        glUniform1i(glGetUniformLocation(probe, "u_parent_cow_buffer"), 0);
        glUniform1ui(glGetUniformLocation(probe, "u_parent_root_override_capacity"), parent_cache.root_capacity);
        glUniform1ui(glGetUniformLocation(probe, "u_parent_archive_block_count"), static_cast<GLuint>(archive->blocks.size()));
        glUniform1ui(glGetUniformLocation(probe, "u_parent_enabled"), 1u);
        glUniform1ui(glGetUniformLocation(probe, "u_source_page_capacity"), 32u);
        glUniform1ui(glGetUniformLocation(probe, "u_base_page_capacity"), 32u + archive->page_capacity());
        glUniform1ui(glGetUniformLocation(probe, "u_parent_override_page_count"), archive->page_capacity());
        glUniform1ui(glGetUniformLocation(probe, "probe_local_page"), archive->root(facet)->node[2] - 32);
        glDispatchCompute(1,1,1); glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
        uint32_t got[4]{}; glBindBuffer(GL_COPY_READ_BUFFER, result); glGetBufferSubData(GL_COPY_READ_BUFFER, 0, 16, got);
        check(got[0] == facet % 6 && got[1] == 1 && got[2] == UINT32_MAX && got[3] == 0, "paged shader lookup corrupted");
        glUseProgram(pixel_probe);
        const auto ui = [&](const char* name, GLint value) { glUniform1i(glGetUniformLocation(pixel_probe, name), value); };
        ui("persistent_hierarchy_cow_parent_override_buffer", 0);
        ui("persistent_hierarchy_cow_parent_override_enabled", 1);
        ui("persistent_hierarchy_cow_override_enabled", 1);
        ui("persistent_hierarchy_root_count", 1000);
        ui("persistent_hierarchy_cow_parent_root_capacity", parent_cache.root_capacity);
        ui("persistent_hierarchy_cow_parent_archive_block_count", static_cast<GLint>(archive->blocks.size()));
        ui("persistent_hierarchy_cow_parent_base_page_capacity", 32);
        ui("persistent_hierarchy_cow_base_page_capacity", 32 + archive->page_capacity());
        ui("persistent_hierarchy_cow_parent_page_count", archive->page_capacity());
        ui("persistent_hierarchy_cow_parent_page_capacity", archive->page_capacity());
        glUniform1ui(glGetUniformLocation(pixel_probe, "probe_slot"), archive->root(facet)->node[2]);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        float pixel[4]{}; glReadPixels(0,0,1,1,GL_RGBA,GL_FLOAT,pixel);
        check(pixel[0] == float(facet % 6) && pixel[1] == 1.f && pixel[2] == 3.f, "fragment page/slot fetch corrupted");
    };
    // Reproduce the cold live-stroke parent sweep with a deliberately small
    // window. Both ends are pinned COW dependencies; neither planning nor the
    // paired probe/display order may lose them. Count actual upload traffic,
    // not just plan hits, against the previous two-sweep order.
    const auto parent_sweep_uploads = [&](bool paired) {
        GpuPaintWorkingPageCache window;
        check(window.create(archive, work, header, 16u) &&
            window.pin_roots({0u, 238u}), "paired sweep pinned fixture");
        const auto bytes = window.resident_bytes;
        const auto uploads = window.uploaded_bytes;
        const auto evictions = window.eviction_count;
        const uint32_t batches = window.plan_batch_count(64u);
        check(batches > 1u && batches <= 64u &&
            window.plan_batch_count(1u) == 0u &&
            window.pinned_block_count() == 2u &&
            window.uploaded_bytes == uploads && window.eviction_count == evictions,
            "active-pin preflight changed residency or accepted an incomplete sweep");
        // Budget pressure may discard optional plans between frames. The next
        // plan must still cover the same value and preserve all active pins.
        window.release_optional_host_memory();
        check(window.plan_batch_count(64u) == batches &&
            window.uploaded_bytes == uploads, "replanned pinned sweep changed coverage");
        for (unsigned pass = 0u; pass < (paired ? 1u : 2u); ++pass) {
            uint32_t first = 0u, submitted = 0u;
            while (first < archive->roots.size()) {
                const uint32_t count = window.prepare_draw(first);
                check(count != 0u, "paired parent sweep stalled");
                const auto resident_uploads = window.uploaded_bytes;
                const auto resident_evictions = window.eviction_count;
                for (unsigned consumer = 0u; consumer < (paired ? 2u : 1u); ++consumer) {
                    verify(first, &window); verify(first + count - 1u, &window);
                    verify(0u, &window); verify(238u, &window);
                }
                check(window.uploaded_bytes == resident_uploads &&
                    window.eviction_count == resident_evictions,
                    "second resident consumer reloaded or evicted a Page");
                first += count; ++submitted;
            }
            check(submitted == batches && window.prepare_active(), "preflight/actual batch mismatch");
        }
        check(window.resident_bytes == bytes && window.pinned_block_count() == 2u &&
            glGetError() == GL_NO_ERROR, "paired sweep changed memory budget or active pins");
        return window.uploaded_bytes - uploads;
    };
    const auto separate_uploads = parent_sweep_uploads(false);
    const auto paired_uploads = parent_sweep_uploads(true);
    check(paired_uploads > 0u && paired_uploads < separate_uploads,
        "paired parent sweep did not reduce cold upload traffic");

    // The 176 compute pins retain ownership while a parent-only range borrows
    // all 192 slots. Preflight must key the access mode, and subsequent current
    // fragment/compute consumers must remap evicted virtual pages correctly.
    {
        GpuPaintWorkingPageCache borrowed;
        check(borrowed.create(archive, work, header), "borrowed parent fixture");
        std::vector<uint32_t> pins(176u);
        for (uint32_t i = 0u; i < pins.size(); ++i) pins[i] = i;
        check(borrowed.pin_roots(pins), "176 compute pins fixture");
        const auto bytes = borrowed.resident_bytes;
        const auto uploads = borrowed.uploaded_bytes;
        check(borrowed.plan_draw(176u, 239u) == 16u &&
            borrowed.plan_draw(176u, 239u, GpuPaintPageDrawAccess::ParentOnly) == 63u &&
            borrowed.plan_draw(176u, 239u) == 16u &&
            borrowed.uploaded_bytes == uploads && borrowed.pinned_block_count() == 176u,
            "draw access memoization reused a plan with the wrong pin policy");
        for (unsigned pass = 0u; pass < 3u; ++pass) {
            check(borrowed.prepare_draw(176u, 239u, GpuPaintPageDrawAccess::ParentOnly) == 63u,
                "parent range did not borrow the complete working window");
            uint32_t slot = 0u;
            const uint64_t directory_word = archive->source_root_count +
                uint64_t(borrowed.root_capacity) * 5u;
            glBindBuffer(GL_COPY_READ_BUFFER, borrowed.buffer);
            glGetBufferSubData(GL_COPY_READ_BUFFER, directory_word * 4u, sizeof(slot), &slot);
            check(slot == UINT32_MAX, "borrow fixture did not evict a compute pin");
            verify(176u, &borrowed); verify(238u, &borrowed);
            borrowed.note_draw_submitted();
            const auto restored_before = borrowed.timing.active_restore_blocks;
            check(borrowed.prepare_active() &&
                borrowed.active_display_texture() == borrowed.texture &&
                borrowed.timing.active_restore_blocks > restored_before,
                "same-texture active preparation did not restore evicted pins");
            for (uint32_t facet : pins) verify(facet, &borrowed);
            check(borrowed.resident_bytes == bytes && borrowed.pinned_block_count() == 176u,
                "borrowed display changed GPU budget or pin ownership");
        }
        check(borrowed.timing.parent_only_draw_batches == 3u && !borrowed.failed &&
            glGetError() == GL_NO_ERROR, "borrowed parent draw accounting/error");
        std::cout << "176 pins / 192 slots borrowed parent draw + fragment/compute restore passed\n";
        borrowed.release();
    }

    for (uint32_t pass = 0; pass < 3; ++pass) {
        uint32_t first = 0;
        while (first < archive->roots.size()) {
            const uint32_t count = cache.prepare_draw(first); check(count != 0, "draw range stalled");
            for (uint32_t i = first; i < first + count; ++i) verify(i);
            first += count;
        }
        check(cache.prepare_active(), "active roots reload"); verify(0);
        check(cache.resident_bytes == fixed_residency && glGetError() == GL_NO_ERROR, "cache grew or GL error");
    }
    check(cache.eviction_count > 0, "test did not exercise eviction");
    check(cache.draw_plan_hits > 0u, "repeat sweeps did not reuse a draw plan");
    const uint64_t full_display_bytes = GpuPaintWorkingPageCache::estimate_resident_bytes(*archive, 239u);
    const GLuint bounded_buffer = cache.buffer, bounded_texture = cache.texture;
    check(!cache.grow_display(239u, full_display_bytes), "growth must not replace a pinned working cache");
    cache.clear_pins();
    const uint64_t misses = cache.draw_plan_misses;
    const uint64_t uploads_before_plan = cache.uploaded_bytes;
    check(cache.plan_batch_count(1u) == 0u && cache.plan_batch_count(64u) == 2u &&
        cache.uploaded_bytes == uploads_before_plan && cache.draw_plan_misses > misses,
        "bounded planning must invalidate pins, cover the archive and perform no uploads");
    check(!cache.grow_display(239u, full_display_bytes - 1u) &&
        cache.buffer == bounded_buffer && cache.texture == bounded_texture &&
        cache.resident_bytes == fixed_residency && !cache.failed,
        "optional growth budget rejection changed the live cache");
    check(cache.grow_display(239u, full_display_bytes) &&
        cache.cached_block_capacity == 239u && cache.resident_bytes == full_display_bytes,
        "budgeted display growth failed");
    verify(0u); // An existing pinned block survived the GPU-to-GPU copy.
    glBindBuffer(GL_COPY_READ_BUFFER, cache.buffer);
    std::vector<uint32_t> grown_directory(1000u);
    glGetBufferSubData(GL_COPY_READ_BUFFER, 0, grown_directory.size() * 4u, grown_directory.data());
    check(grown_directory == directory, "display growth changed root identity/directory");
    check(cache.plan_batch_count(64u) == 1u && cache.prepare_draw(0u) == 239u,
        "capacity change did not invalidate the old two-batch plan");
    verify(0u); verify(120u); verify(238u);
    const uint64_t warm_uploads = cache.uploaded_bytes, warm_evictions = cache.eviction_count;
    const uint64_t warm_hits = cache.draw_plan_hits;
    check(cache.prepare_draw(0u) == 239u && cache.uploaded_bytes == warm_uploads &&
        cache.eviction_count == warm_evictions && cache.draw_plan_hits > warm_hits,
        "warm committed draw reuploaded pages or rebuilt its plan");
    std::cout << "239 blocks / bounded sweeps + full-resident growth passed; GPU bytes=" << cache.resident_bytes
              << " evictions=" << cache.eviction_count << " uploaded=" << cache.uploaded_bytes << '\n';
    // A working COW root may reference parent blocks from several display
    // ranges. prepare_active() must undo the previous range selection AND the
    // renderer must rebind it, for every probe/visible pass. Reproduce the
    // missing-map witness through the production fragment lookup first.
    {
        GpuPaintWorkingPageCache segmented;
        check(segmented.create(archive, work, header) &&
            segmented.build_display_segments(192u, full_display_bytes) &&
            segmented.display_segment_count() == 2u, "segmented parent cache fixture");
        check(segmented.pin_roots({0u, 238u}), "COW dependencies across display ranges");
        const auto pinned = segmented.pinned_block_count();
        const auto bytes = segmented.resident_bytes;
        const auto original_root = archive->root(0u)->node;
        for (unsigned pass = 0u; pass < 3u; ++pass) {
            check(segmented.prepare_draw(0u) == 192u, "primary parent range");
            verify(0u, &segmented);
            check(segmented.prepare_draw(192u) == 47u &&
                segmented.active_display_texture() != segmented.texture,
                "display sweep must leave a non-primary segment selected");
            verify(238u, &segmented);
            glUniform1ui(glGetUniformLocation(pixel_probe, "probe_slot"), archive->root(0u)->node[2]);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            float missing[4]{};
            glReadPixels(0, 0, 1, 1, GL_RGBA, GL_FLOAT, missing);
            check(missing[1] == float(UINT32_MAX) && missing[2] == float(UINT32_MAX),
                "fixture must reproduce an unmapped parent page in the stale display segment");
            check(segmented.prepare_active() &&
                segmented.active_display_texture() == segmented.texture,
                "active COW draw retained the previous display segment");
            verify(0u, &segmented); verify(238u, &segmented);
            segmented.note_draw_submitted();
            check(segmented.pinned_block_count() == pinned &&
                segmented.resident_bytes == bytes && archive->root(0u)->node == original_root &&
                glGetError() == GL_NO_ERROR,
                "switching parent bindings changed pins, allocation or immutable paint");
        }
        check(segmented.prepare_draw(0u) == 192u && segmented.prepare_draw(192u) == 47u,
            "warm every display segment before physical migration");
        const auto tail_texture = segmented.active_display_texture();
        const auto buffer_before = segmented.buffer, texture_before = segmented.texture;
        const auto uploads_before = segmented.uploaded_bytes, evictions_before = segmented.eviction_count;
        std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> cold_archives;
        check(GpuPaintWorkingPageArchive::prepare_cold_history({archive}, {}, cold_archives) &&
            cold_archives.size() == 1u, "segmented cache cold fixture");
        auto unrelated = std::make_shared<GpuPaintWorkingPageArchive>(*cold_archives.front());
        unrelated->cold_origin.reset();
        check(!segmented.can_rebind_cold_archive(unrelated) && !segmented.rebind_cold_archive(unrelated) &&
            segmented.archive == archive && segmented.buffer == buffer_before &&
            segmented.active_display_texture() == tail_texture,
            "equal-looking cold data without verified physical origin changed a live cache");
        check(segmented.can_rebind_cold_archive(cold_archives.front()) &&
            segmented.rebind_cold_archive(cold_archives.front()) &&
            segmented.archive == cold_archives.front() && segmented.has_cold_page_backing() &&
            segmented.buffer == buffer_before && segmented.texture == texture_before &&
            segmented.active_display_texture() == tail_texture &&
            segmented.pinned_block_count() == pinned && segmented.resident_bytes == bytes &&
            segmented.uploaded_bytes == uploads_before && segmented.eviction_count == evictions_before,
            "cold rebind must preserve every live segment, GL name, pin and resident slot");
        verify(238u, &segmented);
        check(segmented.prepare_draw(0u) == 192u, "cold primary display range");
        verify(0u, &segmented);
        check(segmented.prepare_draw(192u) == 47u && segmented.active_display_texture() == tail_texture,
            "cold secondary display range");
        verify(238u, &segmented);
        check(segmented.uploaded_bytes == uploads_before && segmented.eviction_count == evictions_before &&
            glGetError() == GL_NO_ERROR, "same-value cold display reuploaded or changed physical paint");
        segmented.release();
    }
    // Compact display may retire a seed owner before a cold Page range is
    // reached. Page fallback must still load and verify the complete archive.
    {
        auto predecessor = std::make_unique<GpuPaintWorkingPageCache>();
        check(predecessor->create(archive, work, header, 239u) &&
            predecessor->prepare_draw(0u) == 239u, "seed predecessor fixture");
        GpuPaintWorkingPageCache successor;
        check(successor.create(archive, work, header) &&
            successor.build_display_segments(192u, full_display_bytes, predecessor.get()) &&
            !successor.display_reuse_complete(), "lazy seed successor fixture");
        check(successor.prepare_draw(0u) == 192u &&
            !successor.display_reuse_complete(), "partial seed must retain predecessor");
        verify(0u, &successor); verify(191u, &successor);
        const auto bytes = successor.resident_bytes;
        const auto buffer = successor.buffer, texture = successor.texture;
        const auto root = archive->root(238u)->node;
        check(successor.retire_display_seed_source() && successor.display_reuse_complete(),
            "optional predecessor seed was not retired");
        predecessor.reset();
        check(successor.prepare_draw(192u) == 47u,
            "cold Page fallback stalled after predecessor retirement");
        verify(192u, &successor); verify(238u, &successor);
        check(successor.prepare_draw(0u) == 192u,
            "seeded Page range lost its exact lookup after retirement");
        verify(0u, &successor); verify(191u, &successor);
        check(successor.resident_bytes == bytes && successor.buffer == buffer &&
            successor.texture == texture && archive->root(238u)->node == root &&
            glGetError() == GL_NO_ERROR,
            "retirement changed cache capacity, GL names or Page authority");
    }
    // Several CPU packets above one GPU directory must patch their complete
    // union. An immediate-predecessor-only test would silently miss packet 1.
    GpuPaintArchivePrepareOptions prepare_options;
    prepare_options.stable_page_addresses = true;
    const uint32_t suffix_base = 32u + archive->page_capacity();
    auto packet1 = GpuPaintWorkingPageArchive::prepare(archive, 1000u, 32u,
        {{suffix_base, {0u}, {{2u, 1u, UINT32_MAX, 0u}}, {}}}, prepare_options);
    prepare_options.accumulate_changed_roots = true;
    auto packet2 = GpuPaintWorkingPageArchive::prepare(packet1, 1000u, 32u,
        {{suffix_base, {238u}, {{5u, 1u, UINT32_MAX, 0u}}, {}}}, prepare_options);
    check(bool(packet2), "merged packet fixture must exist before patch admission");
    const uint64_t patch_bytes = GpuPaintWorkingPageCache::incremental_scratch_bytes(*packet2);
    const uint64_t persistent_cache_peak = cache.resident_bytes +
        GpuPaintWorkingPageCache::estimate_resident_bytes(*packet2, cache.cached_block_capacity);
    GLint64 patch_driver_limit = 0;
    glGetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &patch_driver_limit);
    uint64_t construction_peak = 0u;
    check(patch_bytes == 1'572'864u && patch_driver_limit > 0 &&
        gpu_paint_working_cache_incremental_peak_fits(persistent_cache_peak, patch_bytes,
            persistent_cache_peak + patch_bytes, uint64_t(patch_driver_limit), construction_peak) &&
        construction_peak == persistent_cache_peak + patch_bytes,
        "actual packet incremental factory must fit its complete old/new/patch construction peak");
    GpuPaintWorkingPageCache merged_cache;
    check(packet2 && packet2->checkpoint_base.lock() == archive &&
        merged_cache.create_incremental(packet2, cache, work, header),
        "multiple archive packets cannot incrementally replace the original GPU directory");
    glBindBuffer(GL_COPY_READ_BUFFER, merged_cache.buffer);
    std::vector<uint32_t> merged_directory(1000u);
    glGetBufferSubData(GL_COPY_READ_BUFFER, 0, merged_directory.size() * 4u, merged_directory.data());
    check(merged_directory == directory, "incremental packet merge changed untouched facet indices");
    for (uint32_t facet : {0u, 1u, 238u}) {
        GpuPaintArchiveNode node{};
        const size_t offset = (size_t(1000u) + merged_cache.root_capacity + size_t(facet) * 4u) * 4u;
        glGetBufferSubData(GL_COPY_READ_BUFFER, GLintptr(offset), sizeof(node), node.data());
        check(node == packet2->root(facet)->node, "GPU root patch omitted an earlier CPU packet");
    }
    check(archive->root(0u)->node != packet2->root(0u)->node &&
        glGetError() == GL_NO_ERROR, "packet merge mutated its GPU-directory ancestor");
    merged_cache.release();
    // Exercise the actual fresh factory after optional incremental admission
    // misses by one byte. This tests the scoped helper/factory fallback;
    // checkpoint and paged-store caller routing is separately profiled.
    const uint64_t gap_budget = persistent_cache_peak + patch_bytes - 1u;
    check(!gpu_paint_working_cache_incremental_peak_fits(persistent_cache_peak, patch_bytes,
        gap_budget, uint64_t(patch_driver_limit), construction_peak) &&
        persistent_cache_peak <= gap_budget && construction_peak > gap_budget,
        "patch-only budget gap must reject incremental, while the same-capacity fresh image still fits");
    GpuPaintWorkingPageCache fresh_fallback;
    check(fresh_fallback.create(packet2, work, header, cache.cached_block_capacity) &&
        fresh_fallback.cached_block_capacity == cache.cached_block_capacity &&
        fresh_fallback.resident_bytes == GpuPaintWorkingPageCache::estimate_resident_bytes(
            *packet2, cache.cached_block_capacity) && glIsBuffer(cache.buffer),
        "fresh fallback must retain admitted capacity and the live previous GPU cache owner");
    glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
    glBindBuffer(GL_COPY_READ_BUFFER, fresh_fallback.buffer);
    std::vector<uint32_t> fresh_directory(1000u);
    glGetBufferSubData(GL_COPY_READ_BUFFER, 0, fresh_directory.size() * sizeof(uint32_t), fresh_directory.data());
    std::vector<GpuPaintArchiveNode> fresh_roots(packet2->roots.size());
    glGetBufferSubData(GL_COPY_READ_BUFFER, (1000u + size_t(fresh_fallback.root_capacity)) * sizeof(uint32_t),
        fresh_roots.size() * sizeof(GpuPaintArchiveNode), fresh_roots.data());
    check(fresh_directory == merged_directory, "fresh fallback changed exact source-facet root lookup");
    for (size_t i = 0u; i < fresh_roots.size(); ++i)
        check(fresh_roots[i] == packet2->roots[i].node,
            "fresh fallback must contain every exact changed and unchanged archive root");
    glBindBuffer(GL_COPY_READ_BUFFER, cache.buffer);
    GpuPaintArchiveNode retained_root{};
    glGetBufferSubData(GL_COPY_READ_BUFFER, (1000u + size_t(cache.root_capacity)) * sizeof(uint32_t),
        sizeof(retained_root), retained_root.data());
    check(archive->roots.size() != 0u && retained_root == archive->roots[0u].node && glGetError() == GL_NO_ERROR,
        "fallback construction must not mutate the previous GPU root image");
    std::cout << "CachePatchPeak patch_bytes=" << patch_bytes << " persistent_old_new_peak_bytes="
        << persistent_cache_peak << " incremental_peak_bytes=" << construction_peak
        << " gap_budget_bytes=" << gap_budget << " fresh_selected_blocks="
        << fresh_fallback.cached_block_capacity << " exact_roots=" << fresh_roots.size() << '\n';
    fresh_fallback.release();
    cache.release();
    // Full contiguous blocks plus a short tail exercise one staged upload;
    // repeated eviction must keep BOTH the payload and GPU block map exact.
    {
        auto packed = std::make_shared<GpuPaintWorkingPageArchive>(*archive);
        for (uint32_t b = 0u; b < 2u; ++b) {
            auto block = std::make_shared<GpuPaintWorkingPageArchive::Block>();
            block->assign(kGpuPaintArchivePagesPerBlock, (*archive->blocks[b])[0]);
            packed->blocks[b] = block;
            packed->host_bytes += (kGpuPaintArchivePagesPerBlock - 1u) * sizeof(GpuPaintArchivePage);
        }
        GpuPaintWorkingPageCache staged;
        check(staged.create(packed, work, header, 3u), "staged cache create");
        const uint64_t calls = staged.timing.payload_calls;
        check(staged.prepare_draw(0u, 3u) == 3u, "staged full/tail upload");
        const char* flag = std::getenv("CREALITY_GPU_PAINT_PAGE_UPLOAD_BATCH");
        if (!flag || std::strcmp(flag, "0") != 0)
            check(staged.timing.payload_calls - calls == 1u && staged.timing.directory_calls == 1u,
                "contiguous full/tail payload or directory was not coalesced");
        for (uint32_t first : {0u, 3u, 0u}) {
            check(staged.prepare_draw(first, first + 3u) == 3u, "staged eviction stalled");
            glBindBuffer(GL_COPY_READ_BUFFER, staged.buffer);
            const uint64_t map = packed->source_root_count + uint64_t(staged.root_capacity) * 5u;
            for (uint32_t b = first; b < first + 3u; ++b) {
                uint32_t slot = UINT32_MAX;
                glGetBufferSubData(GL_COPY_READ_BUFFER, GLintptr((map + b) * 4u), 4u, &slot);
                check(slot < staged.cached_block_capacity, "staged directory lost a resident mapping");
                GpuPaintArchivePage observed{};
                const uint64_t offset = (map + staged.block_directory_capacity +
                    uint64_t(slot) * kGpuPaintArchiveBlockWords) * 4u;
                glGetBufferSubData(GL_COPY_READ_BUFFER, GLintptr(offset), sizeof(observed), observed.data());
                check(observed == (*packed->blocks[b])[0], "staged upload corrupted page data after eviction");
            }
        }
        staged.release();
        check(staged.upload_staging_bytes() == 0u && glGetError() == GL_NO_ERROR,
            "staged upload scratch was retained after release");
    }
    GpuPaintArchiveInput erased; erased.base_page_capacity = 32 + archive->page_capacity();
    for (uint32_t i = 0; i < 239; ++i) { erased.facets.push_back(i); erased.roots.push_back({0, 1, UINT32_MAX, 0}); }
    auto empty = GpuPaintWorkingPageArchive::prepare(archive, 1000, 32, {erased});
    check(empty && empty->host_bytes == 0, "uniform erase retained dead payload");
    GpuPaintWorkingPageCache empty_cache;
    check(empty_cache.create(empty, work, header) && empty_cache.cached_block_capacity == 0 &&
        empty_cache.prepare_draw(0) == 239, "uniform archive allocated or required page slots");
    empty_cache.release(); glDeleteBuffers(1,&header); glDeleteBuffers(1,&result);
#ifdef GPU_PAINT_TEST_WORKING_RUNTIME
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    // Compile the previous termination behavior from the same shader, leaving
    // every other production operation intact for an A/B structural regression.
    auto reference_source = work_source;
    auto begin = reference_source.find("bool cell_height_assignment_precision_complete(");
    check(begin != std::string::npos, "height precision certificate missing");
    begin = reference_source.find('{', begin);
    reference_source.insert(begin + 1, "\n    return false;\n");
    GLuint reference_work = link({compile(GL_COMPUTE_SHADER, reference_source)});
    GLuint publish = link({compile(GL_COMPUTE_SHADER, read(root + "/surface_paint/gpu_surface_paint_persistent_hierarchy_publish.cs"))});
    check_work_relation_boundaries(work_source);
    test_height_work_schedule_invariance(work, publish);
    test_height_retired_history_invariance(work, publish);
    test_height_retired_uniform_origin_invariance(work, publish);
    test_height_retired_mixed_origin_invariance(work, publish);
    {
        const GLuint compatible_work = link({compile(GL_COMPUTE_SHADER, work_source)});
        check(compatible_work != 0u && compatible_work != work, "Height replay needs two distinct compatible linked WORK handles");
        test_height_replay_program_replacement(work, compatible_work, publish);
        glDeleteProgram(compatible_work);
    }
    test_height_replay_post_seed_quota_recovery(work, publish);
    test_height_assignment_precision(work, reference_work, publish);
    glDeleteProgram(reference_work);
    test_working_archive_runtime(work, publish);
    test_paged_store_runtime(work, publish);
    if (argc == 4) test_height_mesh_runtime(work, publish, argv[2], std::stod(argv[3]));
    glDeleteProgram(publish);
#endif
    glDeleteProgram(work); glDeleteProgram(probe); glDeleteProgram(render); glDeleteProgram(pixel_probe);
    glDeleteFramebuffers(1,&fbo); glDeleteTextures(1,&color);
    std::cout << "GL resources released; closing context\n";
    wglMakeCurrent(nullptr,nullptr); wglDeleteContext(context); ReleaseDC(window,dc); DestroyWindow(window);
    std::cout << "Hidden GL context closed\n";
    return 0;
} catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
