#include "../Compute/ComputeBackend.hpp"
#include "Acceleration.hpp"
#include "PaintPrewarm.hpp"
#include "../Working/PersistentHierarchyWorking.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include <glad/gl.h>
#include <atomic>
#include <cstdlib>
#include <cstring>

namespace Slic3r::GUI {
namespace {
const bool s_environment_allows_acceleration = [] {
    const char* value = std::getenv("CREALITY_GPU_PAINT");
    return value == nullptr || (std::strcmp(value, "0") != 0 &&
        std::strcmp(value, "off") != 0 && std::strcmp(value, "false") != 0);
}();
std::atomic<bool> s_enabled { s_environment_allows_acceleration };
std::atomic<uint64_t> s_compact_scene_project { 0u };
}
void gpu_paint_initialize_acceleration(bool user_enabled)
{
    s_compact_scene_project.store(0u);
    s_enabled.store(user_enabled && s_environment_allows_acceleration);
}
void gpu_paint_set_acceleration_enabled(bool enabled)
{
    s_compact_scene_project.store(0u);
    s_enabled.store(enabled);
}
bool gpu_paint_acceleration_enabled() { return s_enabled.load() && paint_prewarm.allows_gpu(); }
bool gpu_paint_environment_allows_acceleration() { return s_environment_allows_acceleration; }

void gpu_paint_retain_compact_scene(uint64_t project_identity)
{
    s_compact_scene_project.store(s_environment_allows_acceleration ? project_identity : 0u);
}

bool gpu_paint_scene_acceleration_enabled(uint64_t project_identity)
{
    return paint_prewarm.allows_gpu() && (s_enabled.load() ||
        (project_identity != 0u && s_compact_scene_project.load() == project_identity));
}

bool gpu_paint_shaders_requested()
{
    return paint_prewarm.allows_gpu() && (s_enabled.load() || s_compact_scene_project.load() != 0u);
}

bool gpu_paint_current_driver_blocked()
{
    if (!glGetString)
        return false;
    const auto* vendor = reinterpret_cast<const char*>(glGetString(GL_VENDOR));
    const auto* renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
    const auto* version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
    return vendor && renderer && version && gpu_paint_driver_blocked(vendor, renderer, version);
}

bool GpuPaintAccelerationGate::available() const
{
    if (!gpu_paint_acceleration_enabled()) {
        if (!m_disabled_logged) {
            PaintProfiling::log_info([](auto& log) {
                log << "phase=gpu_paint_acceleration_gate enabled=0 reason=disabled_by_master_switch";
            });
            m_disabled_logged = true;
        }
        return false;
    }
    m_disabled_logged = false;
    return device_supported();
}

bool GpuPaintAccelerationGate::device_supported() const
{
    if (!paint_prewarm.allows_gpu()) return false;
    if (m_probed)
        return m_supported;
    // Never issue modern enum queries on the CPU-only GL context, or cache a
    // negative result before a context has actually been made current.
    if (glGetString == nullptr || glGetString(GL_VERSION) == nullptr)
        return false;
    m_probed = true;
    if (gpu_paint_current_driver_blocked()) {
        m_reason = "nvidia_p1000_385_69_shader_link_hang";
        return false;
    }
    m_reason = "compute_backend_unavailable";
    if (paint_compute::available()) {
        m_reason = "missing_gl_entry_point";
        if (::Slic3r::GUI::paint_compute::DispatchCompute && ::Slic3r::GUI::paint_compute::DispatchComputeIndirect && ::Slic3r::GUI::paint_compute::MemoryBarrier &&
            ::Slic3r::GUI::paint_compute::BindBufferBase && ::Slic3r::GUI::paint_compute::BindBufferRange && ::Slic3r::GUI::paint_compute::CopyBufferSubData &&
            ::Slic3r::GUI::paint_compute::ClearBufferData && ::Slic3r::GUI::paint_compute::ClearBufferSubData && ::Slic3r::GUI::paint_compute::GetBufferSubData &&
            ::Slic3r::GUI::paint_compute::FenceSync && ::Slic3r::GUI::paint_compute::ClientWaitSync && ::Slic3r::GUI::paint_compute::DeleteSync && ::Slic3r::GUI::paint_compute::TexBuffer &&
            ::Slic3r::GUI::paint_compute::GetInteger64v && ::Slic3r::GUI::paint_compute::GetIntegeri_v && ::Slic3r::GUI::paint_compute::GetUniformuiv) {
            GLint bindings = 0, blocks = 0, invocations = 0, size_x = 0;
            GLint count_x = 0, texels = 0, textures = 0;
            GLint64 block_bytes = 0;
            ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, &bindings);
            ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS, &blocks);
            ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_COMPUTE_WORK_GROUP_INVOCATIONS, &invocations);
            ::Slic3r::GUI::paint_compute::GetIntegeri_v(GL_MAX_COMPUTE_WORK_GROUP_SIZE, 0, &size_x);
            ::Slic3r::GUI::paint_compute::GetIntegeri_v(GL_MAX_COMPUTE_WORK_GROUP_COUNT, 0, &count_x);
            ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &texels);
            ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_COMPUTE_TEXTURE_IMAGE_UNITS, &textures);
            ::Slic3r::GUI::paint_compute::GetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &block_bytes);
            m_reason = "insufficient_compute_resources";
            m_supported = bindings >= int(kGpuPaintPersistentHierarchyWorkingRequiredBindings) &&
                blocks >= int(kGpuPaintPersistentHierarchyWorkingRequiredBindings) &&
                invocations >= int(kGpuPaintPersistentHierarchyWorkingWorkgroupSize) &&
                size_x >= int(kGpuPaintPersistentHierarchyWorkingWorkgroupSize) &&
                count_x > 0 && texels > 0 && textures >= 3 && block_bytes > 0;
            if (m_supported)
                m_reason = "supported";
        }
    }
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_acceleration_gate enabled=" << (m_supported && gpu_paint_acceleration_enabled())
            << " device_supported=" << m_supported
            << " backend=" << paint_compute::backend_name()
            << " reason=" << m_reason;
    });
    return m_supported;
}
} // namespace Slic3r::GUI
