#include "../Compute/ComputeBackend.hpp"
#include "MemoryBudget.hpp"
#ifdef __APPLE__
#include "MetalMemoryBudget.hpp"
#endif
#include "../Diagnostics/MemoryDiagnostics.hpp"
#include "../Working/PersistentHierarchyWorkingRuntime.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include "slic3r/GUI/OpenGLManager.hpp"
#include <glad/gl.h>
#include <cstring>
#include <cstdlib>
#include <atomic>
#include <algorithm>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#endif
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"

namespace Slic3r::GUI {

bool gpu_paint_memory_trace_enabled() noexcept
{
    static const bool requested = [] {
        const char* value = std::getenv("CREALITY_GPU_PAINT_MEMORY_TRACE");
        return value == nullptr || std::strcmp(value, "0") != 0;
    }();
    return requested && PaintProfiling::enabled();
}

#include "../Diagnostics/BufferLifetimes.ipp"

GpuPaintMemoryInventory::GpuPaintMemoryInventory(const char* boundary, int mesh, uint64_t stroke) noexcept
    : m_boundary(boundary), m_mesh(mesh), m_stroke(stroke), m_started(PaintProfiling::timestamp_us())
{
    static std::atomic<uint64_t> serial{0u};
    m_serial = ++serial;
}

void GpuPaintMemoryInventory::buffer(const char* role, unsigned int name) noexcept
{
    if (!name) return;
    const bool alias = std::find(m_buffers.begin(), m_buffers.begin() + m_count, name) != m_buffers.begin() + m_count;
    GLint64 bytes = -1;
    if (alias) ++m_aliases;
    else if (m_count == m_buffers.size() || !::glIsBuffer(name)) ++m_unobserved;
    else {
        GLint saved = 0;
        ::Slic3r::GUI::paint_compute::GetIntegerv(GL_COPY_READ_BUFFER_BINDING, &saved);
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_READ_BUFFER, name);
        ::Slic3r::GUI::paint_compute::GetBufferParameteri64v(GL_COPY_READ_BUFFER, GL_BUFFER_SIZE, &bytes);
        ::Slic3r::GUI::paint_compute::BindBuffer(GL_COPY_READ_BUFFER, static_cast<GLuint>(saved));
        m_buffers[m_count++] = name;
        if (bytes >= 0) m_bytes = gpu_paint_memory_add(m_bytes, uint64_t(bytes));
        else ++m_unobserved;
    }
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_memory_resource inventory=" << m_serial
            << " boundary=" << m_boundary << " mesh_idx=" << m_mesh << " stroke_id=" << m_stroke
            << " role=" << role << " kind=gl_buffer buffer_id=" << name
            << " allocated_bytes=" << bytes << " alias=" << alias;
    });
}

void GpuPaintMemoryInventory::image(const char* role, const GpuPaintPersistentHierarchyGlBufferSet& set) noexcept
{
    buffer(role, set.header_ssbo); buffer(role, set.root_ssbo);
    buffer(role, set.child_block_ssbo); buffer(role, set.pool_slot_ssbo);
}

void GpuPaintMemoryInventory::working_set(const char* role, const GpuPaintPersistentHierarchyWorkingGlSet& set) noexcept
{
    image(role, set.hierarchy); buffer(role, set.cow_override_ssbo);
    buffer("working.page_dirty_bitmap", set.dispatch_evidence_ssbo);
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_memory_working_evidence inventory=" << m_serial
            << " boundary=" << m_boundary << " mesh_idx=" << m_mesh << " stroke_id=" << m_stroke
            << " role=" << role << " layout="
            << gpu_paint_dispatch_evidence_layout_name(set.dispatch_evidence_layout)
            << " page_dirty_bitmap_buffer="
            << (set.dispatch_evidence_layout == GpuPaintDispatchEvidenceLayout::PageDirtyBitmap ? set.dispatch_evidence_ssbo : 0u);
    });
}

void GpuPaintMemoryInventory::host(const char* role, uint64_t bytes) noexcept
{
    if (!bytes) return;
    m_host = gpu_paint_memory_add(m_host, bytes);
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_memory_resource inventory=" << m_serial
            << " boundary=" << m_boundary << " mesh_idx=" << m_mesh << " stroke_id=" << m_stroke
            << " role=" << role << " kind=host_vector capacity_bytes=" << bytes;
    });
}

void GpuPaintMemoryInventory::renderbuffer(const char* role, unsigned int name) noexcept
{
    if (!name || !::glIsRenderbuffer(name)) return;
    GLint saved = 0, width = 0, height = 0, samples = 0, bits = 0;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_RENDERBUFFER_BINDING, &saved);
    ::glBindRenderbuffer(GL_RENDERBUFFER, name);
    ::glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &width);
    ::glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &height);
    ::glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_SAMPLES, &samples);
    for (GLenum token : {GL_RENDERBUFFER_RED_SIZE, GL_RENDERBUFFER_GREEN_SIZE,
        GL_RENDERBUFFER_BLUE_SIZE, GL_RENDERBUFFER_ALPHA_SIZE, GL_RENDERBUFFER_DEPTH_SIZE, GL_RENDERBUFFER_STENCIL_SIZE}) {
        GLint value = 0; ::glGetRenderbufferParameteriv(GL_RENDERBUFFER, token, &value); bits += value;
    }
    ::glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(saved));
    const uint64_t bytes = uint64_t(std::max(0, width)) * std::max(0, height) * std::max(1, samples) * ((bits + 7) / 8);
    m_renderbuffer_bytes = gpu_paint_memory_add(m_renderbuffer_bytes, bytes);
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_memory_resource inventory=" << m_serial << " role=" << role
            << " kind=renderbuffer renderbuffer_id=" << name << " payload_estimate_bytes=" << bytes;
    });
}

void GpuPaintMemoryInventory::finish() noexcept
{
    gpu_paint_log_buffer_lifetimes(m_boundary, m_stroke);
    uint64_t working_set = 0u, private_commit = 0u;
    bool process_valid = false;
#ifdef _WIN32
    // Dynamically resolve the Windows 7+ entry point; no new link dependency.
    using Query = BOOL (WINAPI*)(HANDLE, PPROCESS_MEMORY_COUNTERS, DWORD);
    static const auto query = reinterpret_cast<Query>(::GetProcAddress(
        ::GetModuleHandleW(L"kernel32.dll"), "K32GetProcessMemoryInfo"));
    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb = sizeof(counters);
    if (query && query(::GetCurrentProcess(), reinterpret_cast<PPROCESS_MEMORY_COUNTERS>(&counters), sizeof(counters))) {
        process_valid = true; working_set = counters.WorkingSetSize; private_commit = counters.PrivateUsage;
    }
#endif
    const auto host = surface_paint_host_memory().stats();
    const auto machine = surface_paint_query_host_memory();
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_memory_snapshot inventory=" << m_serial
            << " boundary=" << m_boundary << " mesh_idx=" << m_mesh << " stroke_id=" << m_stroke
            << " gl_buffer_bytes=" << m_bytes << " gl_buffer_count=" << m_count
            << " buffer_aliases=" << m_aliases << " unobserved_buffers=" << m_unobserved
            << " fbo_payload_estimate_bytes=" << m_renderbuffer_bytes
            << " enumerated_host_vector_bytes=" << m_host
            << " host_ledger_bytes=" << host.used_bytes << " host_ledger_peak_bytes=" << host.peak_bytes
            << " host_ledger_limit_bytes=" << host.limit_bytes
            << " host_archive_bytes=" << host.by_kind[size_t(SurfacePaintHostMemoryKind::Archive)]
            << " host_scratch_bytes=" << host.by_kind[size_t(SurfacePaintHostMemoryKind::Scratch)]
            << " host_nodes_bytes=" << host.by_kind[size_t(SurfacePaintHostMemoryKind::Nodes)]
            << " host_directory_bytes=" << host.by_kind[size_t(SurfacePaintHostMemoryKind::Directory)]
            << " host_reference_bytes=" << host.by_kind[size_t(SurfacePaintHostMemoryKind::ReferenceTree)]
            << " process_memory_valid=" << process_valid << " process_working_set_bytes=" << working_set
            << " process_private_commit_bytes=" << private_commit
            << " system_available_bytes=" << machine.available_bytes
            << " system_available_valid=" << machine.available_valid
            << " scope=paint_mesh_owners accounting_domains_overlap=1 driver_residency_unmeasured=1"
            << " snapshot_us=" << PaintProfiling::timestamp_us() - m_started;
    });
}

GpuPaintMemoryBudget gpu_paint_query_memory_budget(uint64_t owned_bytes,
    uint64_t previous_budget_bytes)
{
    GpuPaintMemoryTelemetry t;
    t.compute_supported = paint_compute::available();
    if (!t.compute_supported)
        return gpu_paint_select_memory_budget(t, owned_bytes);
    const auto host = surface_paint_query_host_memory();
    t.host_total_bytes = host.total_bytes;
    t.host_available_bytes = host.available_bytes;
    t.host_available_valid = host.available_valid;
#ifdef __APPLE__
    const auto ledger = surface_paint_host_memory().stats();
    const uint64_t remaining = ledger.limit_bytes > ledger.used_bytes ?
        ledger.limit_bytes - ledger.used_bytes : 0;
    return gpu_paint_select_metal_budget(t, paint_compute::metal_memory_snapshot(),
        remaining, owned_bytes, previous_budget_bytes);
#else
    // These extensions query the current GL device on Windows / Linux and any
    // supporting platform. Avoid guessing a DXGI/sysfs adapter on hybrid GPUs.
    // https://registry.khronos.org/OpenGL/extensions/NVX/NVX_gpu_memory_info.txt
    // https://registry.khronos.org/OpenGL/extensions/ATI/ATI_meminfo.txt
    bool nvx = false, ati = false;
    GLint count = 0;
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_NUM_EXTENSIONS, &count);
    for (GLint i = 0; i < count; ++i) {
        const auto* extension = reinterpret_cast<const char*>(::glGetStringi(GL_EXTENSIONS, GLuint(i)));
        if (extension == nullptr) continue;
        nvx = nvx || std::strcmp(extension, "GL_NVX_gpu_memory_info") == 0;
        ati = ati || std::strcmp(extension, "GL_ATI_meminfo") == 0;
    }
    // Tokens are kept local so optional vendor extensions need not be compiled
    // into glad. Only advertised tokens are queried. Do not drain GL errors:
    // a preexisting rendering error must remain visible to its owning caller.
    if (nvx) {
        GLint total_kib = -1, free_kib = -1;
        ::Slic3r::GUI::paint_compute::GetIntegerv(0x9047 /* GPU_MEMORY_INFO_DEDICATED_VIDMEM_NVX */, &total_kib);
        ::Slic3r::GUI::paint_compute::GetIntegerv(0x9049 /* GPU_MEMORY_INFO_CURRENT_AVAILABLE_VIDMEM_NVX */, &free_kib);
        if (total_kib > 0 && free_kib >= 0 && free_kib <= total_kib) {
            t.source = GpuPaintMemorySource::Nvx;
            t.gpu_total_bytes = uint64_t(total_kib) * 1024u;
            t.gpu_available_bytes = uint64_t(free_kib) * 1024u;
            t.gpu_available_valid = true;
        }
    }
    if (!t.gpu_available_valid && ati) {
        GLint memory_kib[4] = {-1, -1, -1, -1};
        ::Slic3r::GUI::paint_compute::GetIntegerv(0x87FB /* VBO_FREE_MEMORY_ATI */, memory_kib);
        if (memory_kib[0] >= 0) {
            t.source = GpuPaintMemorySource::Ati;
            t.gpu_available_bytes = uint64_t(memory_kib[0]) * 1024u;
            t.gpu_available_valid = true;
        }
        // Do not sum texture/VBO/auxiliary pools: they may overlap or use RAM.
    }
    return gpu_paint_select_memory_budget(t, owned_bytes, previous_budget_bytes);
#endif
}

#ifdef __APPLE__
GpuPaintMemoryBudget gpu_paint_begin_memory_budget(uint64_t owned_bytes,
    uint64_t previous_budget_bytes)
{
    const auto budget = gpu_paint_query_memory_budget(owned_bytes, previous_budget_bytes);
    if (budget.telemetry.compute_supported)
        paint_compute::set_physical_memory_limit(budget.metal_physical_limit_bytes);
    return budget;
}
#endif

void gpu_paint_log_memory_budget(const GpuPaintMemoryBudget& b,
    const char* boundary, uint64_t stroke_id)
{
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_memory_budget policy_version=" << kGpuPaintMemoryBudgetPolicyVersion
            << " boundary=" << boundary << " stroke_id=" << stroke_id
            << " backend=" << paint_compute::backend_name()
#ifdef __APPLE__
            << " metal_physical_limit_bytes=" << b.metal_physical_limit_bytes
            << " metal_physical_used_bytes=" << b.metal_physical_used_bytes
            << " metal_working_set_bytes=" << b.metal_working_set_bytes
            << " metal_allocated_bytes=" << b.metal_allocated_bytes
            << " source=" << (b.metal_working_set_bytes ? "metal_unified" : "host_fallback")
#else
            << " source=" << gpu_paint_memory_source_name(b.telemetry.source)
#endif
            << " compute_supported=" << b.telemetry.compute_supported
            << " gpu_total_bytes=" << b.telemetry.gpu_total_bytes
            << " gpu_available_bytes=" << b.telemetry.gpu_available_bytes
            << " gpu_available_valid=" << b.telemetry.gpu_available_valid
            << " host_total_bytes=" << b.telemetry.host_total_bytes
            << " host_available_bytes=" << b.telemetry.host_available_bytes
            << " host_available_valid=" << b.telemetry.host_available_valid
            << " owned_bytes=" << b.owned_bytes
            << " gpu_limit_bytes=" << b.gpu_limit_bytes
            << " host_limit_bytes=" << b.host_limit_bytes
            << " budget_bytes=" << b.budget_bytes
            << " snapshot_frozen=1 telemetry_is_hint=1";
    });
}
} // namespace Slic3r::GUI
