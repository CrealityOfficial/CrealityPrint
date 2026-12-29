#include "NativeComputeContext.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/PersistentHierarchyImage.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Working/PersistentHierarchyWorking.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compute/ComputeBackend.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compute/ComputeProgram.hpp"
#ifdef __APPLE__
#include "slic3r/GUI/GpuSurfacePaint/Policy/MetalMemoryBudget.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/MetalCompactBudget.hpp"
#endif
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/GUI/GLCoreShader.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace Slic3r::GUI;
namespace gpu = Slic3r::GUI::paint_compute;
static void check(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }
static void complete() {
    GLsync fence = gpu::FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    check(fence != nullptr, "completion fence");
    gpu::Flush();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    GLenum result = GL_TIMEOUT_EXPIRED;
    while (result == GL_TIMEOUT_EXPIRED && std::chrono::steady_clock::now() < deadline) {
        result = gpu::ClientWaitSync(fence, 0, 0);
        if (result == GL_TIMEOUT_EXPIRED) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    gpu::DeleteSync(fence);
    check(result == GL_ALREADY_SIGNALED || result == GL_CONDITION_SATISFIED, "completion failed/deadline");
    check(gpu::GetError() == GL_NO_ERROR, "GPU execution error");
}
#ifndef __APPLE__
// Observe the production loader boundary without changing shader bytes or GL
// arguments. This distinguishes corrupt file input from a driver compiler error.
struct ComputeShaderSourceCapture {
    PFNGLSHADERSOURCEPROC original = glad_glShaderSource;
    std::string expected, name;
    bool called = false, exact = false;
    static ComputeShaderSourceCapture* active;
    static uint64_t hash(const std::string& bytes) {
        uint64_t value = 1469598103934665603ull;
        for (unsigned char byte : bytes) { value ^= byte; value *= 1099511628211ull; }
        return value;
    }
    static void APIENTRY observe(GLuint shader, GLsizei count, const GLchar* const* strings, const GLint* lengths) {
        auto& capture = *active;
        std::string actual;
        for (GLsizei i = 0; i < count; ++i) if (strings && strings[i]) {
            if (lengths && lengths[i] >= 0) actual.append(strings[i], size_t(lengths[i]));
            else actual.append(strings[i]);
        }
        GLint type = 0; glGetShaderiv(shader, GL_SHADER_TYPE, &type);
        std::string hex;
        constexpr char digits[] = "0123456789abcdef";
        for (size_t i = 0; i < std::min<size_t>(64u, actual.size()); ++i) {
            const auto byte = static_cast<unsigned char>(actual[i]);
            hex += digits[byte >> 4u]; hex += digits[byte & 15u];
        }
        capture.called = true;
        capture.exact = actual == capture.expected && type == GL_COMPUTE_SHADER;
        std::cout << "compute_source name=" << capture.name << " bytes=" << actual.size()
            << " expected_bytes=" << capture.expected.size() << " fnv64=" << hash(actual)
            << " expected_fnv64=" << hash(capture.expected) << " exact=" << capture.exact
            << " first64_hex=" << hex << " arguments_forwarded_unchanged=1" << std::endl;
        capture.original(shader, count, strings, lengths);
    }
    ComputeShaderSourceCapture(const std::string& shader_name, const std::string& filename, bool diagnostic) : name(shader_name) {
        std::ifstream input(Slic3r::resources_dir() + "/shaders/" + filename, std::ios::binary);
        check(bool(input), "compute source fixture");
        expected.assign(std::istreambuf_iterator<char>(input), {});
        std::string first_bytes;
        constexpr char digits[] = "0123456789abcdef";
        for (size_t i = 0; i < std::min<size_t>(64u, expected.size()); ++i) {
            const auto byte = static_cast<unsigned char>(expected[i]);
            first_bytes += digits[byte >> 4u]; first_bytes += digits[byte & 15u];
        }
        std::cout << "compute_file path=" << Slic3r::resources_dir() + "/shaders/" + filename
            << " bytes=" << expected.size() << " fnv64=" << hash(expected)
            << " first64_hex=" << first_bytes << std::endl;
        check(expected.compare(0, 8, "#version") == 0, "compute source version");
        if (diagnostic) expected.insert(expected.find('\n') + 1u, "#define GPU_PAINT_COPY_BIRTH_DIAGNOSTIC\r\n");
        active = this; glad_glShaderSource = observe;
    }
    ~ComputeShaderSourceCapture() { glad_glShaderSource = original; active = nullptr; }
    ComputeShaderSourceCapture(const ComputeShaderSourceCapture&) = delete;
    ComputeShaderSourceCapture& operator=(const ComputeShaderSourceCapture&) = delete;
};
ComputeShaderSourceCapture* ComputeShaderSourceCapture::active = nullptr;
#endif
static void load(GpuPaintComputeProgram& program, const char* suffix, bool diagnostic = false) {
    GpuPaintComputeProgram::ShaderFilenames files{};
    const std::string name = std::string("gpu_surface_paint_") + suffix;
    files[size_t(GpuPaintComputeProgram::EShaderType::Compute)] = "140/surface_paint/" + name + ".cs";
#ifndef __APPLE__
    ComputeShaderSourceCapture capture(name, files[size_t(GpuPaintComputeProgram::EShaderType::Compute)], diagnostic);
#endif
    const bool compiled = diagnostic ? program.init_from_files(name + "_copy_birth_v1", files, {"GPU_PAINT_COPY_BIRTH_DIAGNOSTIC"}) :
        program.init_from_files(name, files);
#ifndef __APPLE__
    check(capture.called && capture.exact, "production loader submits exact resource shader bytes");
#endif
    check(compiled, "production compute program compilation");
}
static void uniform(GLuint program, const char* name, uint32_t value) {
    const GLint location = gpu::GetUniformLocation(program, name);
    check(location >= 0, "production uniform contract"); gpu::Uniform1ui(location, value);
}
static GLuint buffer(GLuint binding, const void* data, size_t bytes) {
    GLuint result = 0; glGenBuffers(1, &result);
    gpu::BindBuffer(GL_SHADER_STORAGE_BUFFER, result);
    gpu::BufferData(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(bytes), data, GL_DYNAMIC_DRAW);
    gpu::BindBufferBase(GL_SHADER_STORAGE_BUFFER, binding, result);
    check(gpu::GetError() == GL_NO_ERROR, "buffer allocation"); return result;
}
static void fill_and_handoff() {
    GpuPaintComputeProgram program; load(program, "fill_components");
    const uint32_t offsets[] = {0, 1, 3, 4, 4};
    const uint32_t neighbors[] = {1, 0, 2, 1};
    const uint32_t states[] = {1, 1, 2, 1};
    const uint32_t zero = 0;
    std::array<GLuint, 6> buffers = {buffer(0, offsets, sizeof(offsets)), buffer(1, neighbors, sizeof(neighbors)),
        buffer(2, nullptr, sizeof(states)), buffer(3, &zero, sizeof(zero)), buffer(4, states, sizeof(states)), 0};
    gpu::UseProgram(program.get_id());
    uniform(program.get_id(), "u_node_count", 4); uniform(program.get_id(), "u_offset", 0);
    // State-filtered connected components: exact expected labels [0,0,2,3].
    gpu::Uniform1i(gpu::GetUniformLocation(program.get_id(), "u_filter_states"), 1);
    gpu::Uniform1i(gpu::GetUniformLocation(program.get_id(), "u_phase"), 0);
    gpu::DispatchCompute(1, 1, 1);
    gpu::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    const uint32_t args[] = {1, 1, 1};
    buffers[5] = buffer(5, args, sizeof(args));
    gpu::BindBuffer(GL_DISPATCH_INDIRECT_BUFFER, buffers[5]);
    gpu::Uniform1i(gpu::GetUniformLocation(program.get_id(), "u_phase"), 1);
    gpu::DispatchComputeIndirect(0);
    gpu::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    gpu::Uniform1i(gpu::GetUniformLocation(program.get_id(), "u_phase"), 2);
    gpu::DispatchCompute(1, 1, 1);
    complete();
    std::array<uint32_t, 4> result{};
    gpu::BindBuffer(GL_SHADER_STORAGE_BUFFER, buffers[2]);
    gpu::GetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(result), result.data());
    check(result == std::array<uint32_t, 4>{0, 0, 2, 3}, "exact state-filtered GPU components");
    // The renderer must see exactly the same completed bytes through real GL.
    // The renderer binds the parent hierarchy on unit 17. On Apple this is
    // beyond the fragment sampler count, but within the combined unit range.
    GLuint texture = 0; glGenTextures(1, &texture); glActiveTexture(GL_TEXTURE0 + 17);
    glBindTexture(GL_TEXTURE_BUFFER, texture); gpu::TexBuffer(GL_TEXTURE_BUFFER, GL_R32UI, buffers[2]);
    glActiveTexture(GL_TEXTURE0);
    check(gpu::prepare_render(), "completed Metal/GL handoff");
    glBindBuffer(GL_COPY_READ_BUFFER, buffers[2]); result.fill(99);
    glGetBufferSubData(GL_COPY_READ_BUFFER, 0, sizeof(result), result.data());
    check(result == std::array<uint32_t, 4>{0, 0, 2, 3}, "GL consumer bytes");
#ifdef __APPLE__
    // Admission failure must retain the old buffer and exact previous painting.
    auto& ledger = Slic3r::surface_paint_host_memory(); const auto before = ledger.stats();
    ledger.set_limit(before.used_bytes);
    gpu::BindBuffer(GL_SHADER_STORAGE_BUFFER, buffers[2]);
    gpu::BufferData(GL_SHADER_STORAGE_BUFFER, 4096, nullptr, GL_DYNAMIC_DRAW);
    check(gpu::GetError() == GL_OUT_OF_MEMORY, "hard host budget rejection");
    ledger.set_limit(before.limit_bytes);
    result.fill(99); gpu::GetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(result), result.data());
    check(result == std::array<uint32_t, 4>{0, 0, 2, 3}, "last-good buffer survives rejection");
#endif
    gpu::DeleteTextures(1, &texture); gpu::DeleteBuffers(GLsizei(buffers.size()), buffers.data());
    gpu::UseProgram(0);
}
static void publication(bool invalid) {
    GpuPaintComputeProgram program; load(program, "persistent_hierarchy_publish");
    std::array<uint32_t, 24> header{};
    header[0] = 2; header[1] = kGpuPaintPersistentHierarchyImageVersion; header[2] = invalid ? 99 : 1; header[3] = 1; header[18] = 1;
    const uint32_t root[] = {3, 1, UINT32_MAX, 0};
    std::array<GLuint, 4> buffers = {buffer(0, header.data(), sizeof(header)),
        buffer(1, root, sizeof(root)), buffer(2, root, sizeof(root)), buffer(3, root, sizeof(root))};
    gpu::UseProgram(program.get_id()); uniform(program.get_id(), "u_implicit_default_roots", 0);
    uniform(program.get_id(), "u_mode", 0); gpu::DispatchCompute(1, 1, 1);
    gpu::MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    uniform(program.get_id(), "u_mode", 1); gpu::DispatchCompute(1, 1, 1);
    complete(); gpu::BindBuffer(GL_SHADER_STORAGE_BUFFER, buffers[0]);
    gpu::GetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(header), header.data());
    check(header[18] == (invalid ? 3u : 2u), "READY/FAILED publication contract");
    gpu::DeleteBuffers(GLsizei(buffers.size()), buffers.data()); gpu::UseProgram(0);
}
static void archive_directory_and_immediate_patch() {
    // The production cache constructor binds only header/COW for mode 12. All
    // other fixed and runtime-array bindings must remain inactive, not reject.
    for (GLuint i = 0; i < 14; ++i) gpu::BindBufferBase(GL_SHADER_STORAGE_BUFFER, i, 0);
    GpuPaintComputeProgram program; load(program, "persistent_hierarchy_work");
    std::array<uint32_t, 24> header{}; header[3] = 3;
    const std::array<uint32_t, 13> cow = {UINT32_MAX, UINT32_MAX, UINT32_MAX, 2, 0};
    std::array<GLuint, 2> buffers = {buffer(0, header.data(), sizeof(header)), buffer(1, cow.data(), sizeof(cow))};
    // A 52-byte TBO checks that Metal allocates/aligned-strides the view without
    // changing its logical width. Mode 12 leaves this input branch inactive.
    GLuint texture = 0; glGenTextures(1, &texture); glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_BUFFER, texture); gpu::TexBuffer(GL_TEXTURE_BUFFER, GL_R32UI, buffers[1]);
    gpu::UseProgram(program.get_id()); uniform(program.get_id(), "u_mode", 12);
    uniform(program.get_id(), "u_root_override_capacity", 2);
    uniform(program.get_id(), "u_indexed_mode_base", 0); uniform(program.get_id(), "u_indexed_mode_end", 2);
    gpu::DispatchCompute(1, 1, 1);
    gpu::MemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
    check(gpu::GetError() == GL_NO_ERROR, "archive-only working dispatch");
    // No outer completion fence: this is the real cache display call ordering.
    const uint32_t patch = 7;
    gpu::BindBuffer(GL_COPY_WRITE_BUFFER, buffers[1]);
    gpu::BufferSubData(GL_COPY_WRITE_BUFFER, 20, 4, &patch);
    gpu::MemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
    check(gpu::prepare_render(), "immediate cache patch is drawable");
    std::array<uint32_t, 13> actual{};
    glGetBufferSubData(GL_COPY_WRITE_BUFFER, 0, sizeof(actual), actual.data());
    check(actual[0] == 1 && actual[1] == UINT32_MAX && actual[2] == 0 && actual[5] == 7,
        "GPU directory and immediate CPU patch agree at GL consumer");
    // Delete an in-flight upload. Its lease must outlive the public name.
    gpu::DeleteTextures(1, &texture); gpu::DeleteBuffers(2, buffers.data()); complete(); gpu::UseProgram(0);
}
#ifdef __APPLE__
static void shared_upload_ordering()
{
    constexpr size_t bytes = 9u << 20;
    std::vector<uint32_t> data(bytes / sizeof(uint32_t), 13u);
    const GLuint source = buffer(0, nullptr, bytes);
    const auto before = gpu::metal_memory_snapshot();
    check(before.used >= 2u * bytes, "Metal test allocation");
    // Reproduce a fully committed ledger. A fresh shared buffer must accept
    // its entire input without a second model-sized allocation or a GPU wait.
    gpu::set_physical_memory_limit(before.used);
    (void)gpu_paint_query_memory_budget(0u);
    check(gpu::metal_memory_snapshot().limit == before.used, "query changed frozen budget");
    gpu::BufferSubData(GL_SHADER_STORAGE_BUFFER, 0, bytes, data.data());
    check(gpu::GetError() == GL_NO_ERROR && gpu::metal_memory_snapshot().used == before.used,
        "idle Metal upload allocated staging");
    gpu::set_physical_memory_limit(before.limit);
    const GLuint destination = buffer(1, nullptr, sizeof(uint32_t));
    gpu::BindBuffer(GL_COPY_READ_BUFFER, source);
    gpu::BindBuffer(GL_COPY_WRITE_BUFFER, destination);
    gpu::CopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, bytes - 4, 0, 4);
    const uint32_t patch = 19u;
    gpu::BufferSubData(GL_COPY_READ_BUFFER, bytes - 4, 4, &patch);
    complete();
    uint32_t first = 0, last = 0;
    gpu::GetBufferSubData(GL_COPY_WRITE_BUFFER, 0, 4, &first);
    gpu::GetBufferSubData(GL_COPY_READ_BUFFER, bytes - 4, 4, &last);
    check(first == 13u && last == patch, "queued reader observed a later CPU patch");
    last = 0u;
    glGetBufferSubData(GL_COPY_READ_BUFFER, bytes - 4, 4, &last);
    check(last == patch && gpu::GetError() == GL_NO_ERROR, "GL display mirror after patch");
    gpu::DeleteBuffers(1, &destination);
    gpu::DeleteBuffers(1, &source);
}

static void compact_unified_budget() {
    constexpr uint64_t mib = 1ull << 20;
    GpuPaintMemoryTelemetry t;
    t.compute_supported = t.host_available_valid = true;
    t.host_total_bytes = 24576 * mib;
    t.host_available_bytes = 6847102976ull;
    // 3DBenchy height band: matching Page stage, 225154 labels, no VRAM query.
    const auto spare = metal_compact_headroom(t, 512 * mib);
    check(spare == 512 * mib && !t.gpu_available_valid, "unified compact ledger ceiling");
    const auto limit = metal_compact_copy_limit(spare, 512 * mib, 5733812, 0, 3 * 225154);
    check(limit == (512 * mib - 5733812 - 3 * 225154) / 2 && limit >= 49152,
        "staged compact must fit both CPU and GL copies");
    check(metal_compact_copy_limit(spare, 0, 0, 0, 0) == 0 &&
        metal_compact_copy_limit(spare, 512 * mib, 511 * mib, mib, 0) == 0 &&
        metal_compact_copy_limit(16 * mib, 512 * mib, mib, mib, 2 * mib) == 7 * mib,
        "no stage expansion or extra credit for retained owners");
    check(metal_compact_headroom(t, 0) == 0, "no unmeasured or exhausted device grant");
    t.host_available_valid = false;
    check(metal_compact_headroom(t, spare) == 0, "missing host measurement");
    t.host_available_valid = true;
    t.host_available_bytes = t.host_total_bytes / 16;
    check(metal_compact_headroom(t, spare) == 0, "host reserve must survive admission");
    t.host_available_bytes += 8 * mib;
    check(metal_compact_headroom(t, spare) == 8 * mib, "recovered host headroom");
    t.gpu_available_valid = true;
    check(metal_compact_headroom(t, spare) == 0, "known device pressure cannot use fallback");

    const auto before = gpu::unified_memory_headroom();
    if (before) {
        const uint32_t value = 7;
        const GLuint name = buffer(0, &value, sizeof(value));
        check(gpu::unified_memory_headroom() + 2 * sizeof(value) <= before,
            "Metal allocation and GL mirror both reduce headroom");
        gpu::DeleteBuffers(1, &name);
        check(gpu::unified_memory_headroom() == before, "compact ledger released");
    }
    std::cout << "compact_budget=passed unified_headroom=" << before << '\n';
}

// Exercise the production repair with captured 3DBenchy interpolants, without
// relying on a particular driver's MSAA sample pattern to hit a sliver.
static void check_macos_centers(const std::string& fragment) {
    Slic3r::GLShaderProgram::ShaderSources sources{};
    sources[0] = R"(#version 150
        centroid out vec3 gpu_paint_surface_position;
        flat out int source_facet_index;
        void main() {
            gpu_paint_surface_position = vec3(0.0);
            source_facet_index = 0;
            gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0,
                               gl_VertexID == 2 ? 3.0 : -1.0, 0.0, 1.0);
        })";
    sources[1] = fragment.substr(0, fragment.find("void main()")) + R"(
        void main() {
            vec3 dx = vec3(200.0, -200.0, 0.0);
            vec3 sum = vec3(0.1194083765, 0.3398052454, 0.5394282937);
            vec3 edge = vec3(0.08571011573, -0.0002174377441, 0.9142262936);
            vec3 valid = vec3(0.20, 0.30, 0.5004);
            vec3 invalid = vec3(0.21, 0.30, 0.50);
            uvec3 q;
            vec3 repaired = macos_checked_center(sum, dx, vec3(0.0));
            bool ok = quantize_persistent_hierarchy_barycentric(repaired, q) &&
                all(equal(repaired.yz, sum.yz)) &&
                quantize_persistent_hierarchy_barycentric(macos_checked_center(edge, dx, vec3(0.0)), q) &&
                all(equal(macos_checked_center(valid, dx, vec3(0.0)), valid)) &&
                all(equal(macos_checked_center(invalid, dx, vec3(0.0)), invalid)) &&
                all(equal(macos_checked_center(sum, vec3(1.0), vec3(0.0)), sum));
            out_color = ok ? vec4(0,1,0,1) : vec4(1,0,0,1);
        })";
    Slic3r::GLShaderProgram program;
    check(program.init_from_texts("macos_center_probe", sources), "Mac center probe link");
    program.start_using();
    const GLfloat identity[] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    for (const char* name : {"view_model_matrix", "projection_matrix"})
        glUniformMatrix4fv(glGetUniformLocation(program.get_id(), name), 1, GL_FALSE, identity);
    program.set_uniform("gpu_paint_viewport", std::array<float, 4>{0,0,1,1});
    program.set_uniform("gpu_paint_source_position_buffer", 1);
    // Reuse the caller's uint and float textures on units 0 and 1.
    const GLuint corners[] = {0,1,2};
    glBufferData(GL_TEXTURE_BUFFER, sizeof(corners), corners, GL_STATIC_DRAW);
    GLuint positions;
    glGenBuffers(1, &positions);
    glBindBuffer(GL_TEXTURE_BUFFER, positions);
    glActiveTexture(GL_TEXTURE1);
    glTexBuffer(GL_TEXTURE_BUFFER, GL_R32F, positions);
    glViewport(0,0,1,1);
    for (float x : {0.0f, 0.125f}) {
        const GLfloat points[] = {x,0,0, x+0.001f,0,0, x,0.02f,0};
        glBufferData(GL_TEXTURE_BUFFER, sizeof(points), points, GL_STATIC_DRAW);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        std::array<GLubyte,4> pixel{};
        glReadPixels(0,0,1,1,GL_RGBA,GL_UNSIGNED_BYTE,pixel.data());
        check(glGetError() == GL_NO_ERROR && pixel[x == 0.0f ? 1 : 0] == 255,
            "Mac sliver repair must reject displacement above 1/32 pixel");
    }
    glDeleteBuffers(1, &positions);
    program.stop_using();
}

// Apple specializes the pipeline at draw time. A successful shader link alone
// misses failures in the masked, multisampled hierarchy lookup probe.
static void multisample_lookup_probe(const Slic3r::GLShaderProgram& shader, const std::string& fragment) {
    GLuint fb[2]{}, color[2]{};
    glGenFramebuffers(2, fb);
    glGenRenderbuffers(2, color);
    for (int i = 0; i < 2; ++i) {
        glBindFramebuffer(GL_FRAMEBUFFER, fb[i]);
        glBindRenderbuffer(GL_RENDERBUFFER, color[i]);
        glRenderbufferStorageMultisample(GL_RENDERBUFFER, i == 0 ? 4 : 0, GL_RGBA8, 8, 8);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, color[i]);
        check(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "paint probe framebuffer");
    }
    glBindFramebuffer(GL_FRAMEBUFFER, fb[0]);
    glViewport(0, 0, 8, 8);
    glClearColor(0, 1, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);

    // A single full-screen triangle addresses one uniform root.
    shader.start_using();
    const GLfloat identity[] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    for (const char* name : {"view_model_matrix", "projection_matrix", "volume_world_matrix"})
        glUniformMatrix4fv(glGetUniformLocation(shader.get_id(), name), 1, GL_FALSE, identity);
    GLuint vao, positions;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(1, &positions);
    glBindBuffer(GL_ARRAY_BUFFER, positions);
    const GLfloat triangle[] = {-1,-1,0, 3,-1,0, -1,3,0};
    glBufferData(GL_ARRAY_BUFFER, sizeof(triangle), triangle, GL_STATIC_DRAW);
    const GLint location = shader.get_attrib_location("v_position");
    check(location >= 0, "paint probe position");
    glEnableVertexAttribArray(location);
    glVertexAttribPointer(location, 3, GL_FLOAT, GL_FALSE, 0, nullptr);

    const GLuint root[] = {1, 1, UINT32_MAX, 0};
    GLuint storage, textures[2]{};
    glGenBuffers(1, &storage);
    glBindBuffer(GL_TEXTURE_BUFFER, storage);
    glBufferData(GL_TEXTURE_BUFFER, sizeof(root), root, GL_STATIC_DRAW);
    glGenTextures(2, textures);
    for (int i = 0; i < 2; ++i) {
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_BUFFER, textures[i]);
        glTexBuffer(GL_TEXTURE_BUFFER, i == 0 ? GL_R32UI : GL_R32F, storage);
    }
    // Unsigned samplers default to unit zero. Float samplers need a distinct unit.
    for (const char* name : {"gpu_paint_source_position_buffer", "gpu_paint_source_facet_normal_buffer",
                             "gpu_pending_paint_buffer", "gpu_height_paint_bands"})
        shader.set_uniform(name, 1);
    shader.set_uniform("persistent_hierarchy_preview_enabled", true);
    shader.set_uniform("persistent_hierarchy_fault_probe_only", true);
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    glDepthMask(GL_FALSE);
    GLuint query;
    glGenQueries(1, &query);
    auto probe = [&](int roots) {
        shader.set_uniform("persistent_hierarchy_root_count", roots);
        glBeginQuery(GL_SAMPLES_PASSED, query);
        gpu::DrawArrays(GL_TRIANGLES, 0, 3);
        glEndQuery(GL_SAMPLES_PASSED);
        GLuint samples = 0;
        glGetQueryObjectuiv(query, GL_QUERY_RESULT, &samples);
        check(gpu::GetError() == GL_NO_ERROR, "paint probe draw");
        return samples;
    };
    check(probe(1) == 0, "valid paint fragments must discard");
    check(probe(0) > 0, "missing paint root must signal a lookup fault");
    GLboolean mask[4]{};
    glGetBooleanv(GL_COLOR_WRITEMASK, mask);
    check(!mask[0] && !mask[1] && !mask[2] && !mask[3] && !glIsEnabled(GL_BLEND), "paint probe state restored");
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthMask(GL_TRUE);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fb[1]);
    glBlitFramebuffer(0, 0, 8, 8, 0, 0, 8, 8, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fb[1]);
    std::array<GLubyte, 4> pixel{};
    glReadPixels(4, 4, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel.data());
    check(pixel == std::array<GLubyte, 4>{0, 255, 0, 255}, "paint probe changed the visible color");

    shader.stop_using();
    glBindBuffer(GL_TEXTURE_BUFFER, storage);
    check_macos_centers(fragment);
    glDeleteQueries(1, &query);
    glDeleteVertexArrays(1, &vao);
    glDeleteTextures(2, textures);
    glActiveTexture(GL_TEXTURE0);
    glDeleteBuffers(1, &storage);
    glDeleteBuffers(1, &positions);
    glDeleteFramebuffers(2, fb);
    glDeleteRenderbuffers(2, color);
}
#endif
static void core_render_shaders(const std::string& resources) {
    // Compile/link using the same Apple declaration adapter on every platform.
    for (const char* shader : {"flat", "imgui", "gouraud", "surface_paint/gpu_paint_gouraud",
                              "surface_paint/gpu_paint_source_body"}) {
        Slic3r::GLShaderProgram::ShaderSources sources{};
        for (size_t stage = 0; stage < 2; ++stage) {
            std::ifstream input(resources + "/shaders/140/" + shader + (stage ? ".fs" : ".vs"));
            check(bool(input), "core renderer shader input");
            std::string source{std::istreambuf_iterator<char>(input), {}};
#ifdef __APPLE__
            if (std::string(shader) == "surface_paint/gpu_paint_gouraud")
                source.insert(source.find('\n') + 1, "#define GPU_PAINT_MACOS_CENTER_REPAIR\n");
#endif
            sources[stage] = Slic3r::gl_core_shader_source(std::move(source), stage == 1);
        }
        Slic3r::GLShaderProgram program;
        check(program.init_from_texts(shader, sources), "core production renderer compile/link");
#ifdef __APPLE__
        if (std::string(shader) == "surface_paint/gpu_paint_gouraud")
            multisample_lookup_probe(program, sources[1]);
#endif
    }
}
int main(int argc, char** argv) {
    try {
        check(argc == 2, "usage: gpu_paint_compute_backend_tests <resources-directory>");
        const auto host_before = Slic3r::surface_paint_host_memory().stats().used_bytes;
        Slic3r::set_resources_dir(argv[1]);
        { NativeComputeContext context;
        check(gpu::available(), "production GPU backend unavailable (not a pass/skip)");
        std::cout << "backend=" << gpu::backend_name() << " renderer=" << glGetString(GL_RENDERER) << '\n';
#ifdef __APPLE__
        compact_unified_budget();
        shared_upload_ordering();
#endif
        for (bool diagnostic : {false, true}) {
            GpuPaintComputeProgram working; load(working, "persistent_hierarchy_work", diagnostic);
            GLuint abi = 0; gpu::GetUniformuiv(working.get_id(), gpu::GetUniformLocation(working.get_id(), "u_working_abi_version"), &abi);
            check(abi == kGpuPaintPersistentHierarchyWorkingAbiVersion, "working ABI");
            const GLuint block = gpu::GetProgramResourceIndex(working.get_id(), GL_SHADER_STORAGE_BLOCK, "ControlBuffer");
            const GLenum property = GL_BUFFER_DATA_SIZE; GLint bytes = 0;
            gpu::GetProgramResourceiv(working.get_id(), GL_SHADER_STORAGE_BLOCK, block, 1, &property, 1, nullptr, &bytes);
            std::cout << "ControlBuffer diagnostic=" << diagnostic << " reflected_bytes=" << bytes << '\n';
            const auto expected_bytes = sizeof(GpuPaintPersistentHierarchyWorkingControlGpuRecord) +
                (diagnostic ? 4u * sizeof(uint32_t) : 0u);
            check(bytes == static_cast<GLint>(expected_bytes), "working Control layout");
        }
        fill_and_handoff(); publication(false); publication(true);
        archive_directory_and_immediate_patch(); core_render_shaders(argv[1]);
        check(gpu::GetError() == GL_NO_ERROR, "clean backend teardown");
#ifdef __APPLE__
        // Simulate a context-owned cache abandoned during actual context loss.
        // No public deletion or fence: context teardown must submit pending work
        // and release both live and in-flight ledger leases after completion.
        const uint32_t initial = 5, updated = 9;
        buffer(0, &initial, sizeof(initial));
        gpu::BufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(updated), &updated);
#endif
        }
#ifdef __APPLE__
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (Slic3r::surface_paint_host_memory().stats().used_bytes != host_before &&
               std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        check(Slic3r::surface_paint_host_memory().stats().used_bytes == host_before,
            "actual context destruction releases Metal host leases");
#else
        (void)host_before;
#endif
        std::cout << "native_compute=passed acceptance_complete=false\n"; return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
