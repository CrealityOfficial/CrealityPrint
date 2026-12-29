#ifndef slic3r_GUI_PaintMemoryDiagnostics_hpp_
#define slic3r_GUI_PaintMemoryDiagnostics_hpp_
#include <array>
#include <cstddef>
#include <cstdint>

namespace Slic3r::GUI {
struct GpuPaintMeshResources;
struct GpuPaintStrokeMeshResources;
struct GpuPaintStrokeSession;
struct GpuPaintPersistentHierarchyGlBufferSet;
struct GpuPaintPersistentHierarchyWorkingGlSet;
struct GpuPaintPersistentHierarchyWorkingRuntime;

bool gpu_paint_memory_trace_enabled() noexcept;
// Bounded, GL-owner-thread inventory of instrumented allocation lifetimes.
// Retirement means glDeleteBuffers requested, NOT driver storage returned.
void gpu_paint_track_buffer_allocation(const char* role, unsigned int name, uint64_t bytes) noexcept;
void gpu_paint_track_buffer_retirement(unsigned int name) noexcept;
void gpu_paint_track_buffer_transfer(unsigned int name, uint64_t upload, uint64_t readback) noexcept;
void gpu_paint_log_buffer_lifetimes(const char* boundary, uint64_t stroke) noexcept;
// Current GL context only, boundary snapshots only. Buffer names deduplicate
// aliases within ONE inventory; never sum inventories or add them to RSS.
class GpuPaintMemoryInventory {
public:
    GpuPaintMemoryInventory(const char* boundary, int mesh, uint64_t stroke) noexcept;
    void buffer(const char* role, unsigned int name) noexcept;
    void image(const char* role, const GpuPaintPersistentHierarchyGlBufferSet&) noexcept;
    void working_set(const char* role, const GpuPaintPersistentHierarchyWorkingGlSet&) noexcept;
    void host(const char* role, uint64_t capacity_bytes) noexcept;
    void renderbuffer(const char* role, unsigned int name) noexcept;
    void finish() noexcept;
private:
    const char* m_boundary;
    int m_mesh;
    uint64_t m_stroke, m_serial, m_started;
    std::array<unsigned int, 256> m_buffers{};
    size_t m_count = 0;
    uint64_t m_bytes = 0, m_host = 0, m_renderbuffer_bytes = 0;
    uint32_t m_aliases = 0, m_unobserved = 0;
};

void gpu_paint_collect_working_memory(const GpuPaintPersistentHierarchyWorkingRuntime&,
    GpuPaintMemoryInventory&) noexcept;
void gpu_paint_log_memory_snapshot(const GpuPaintMeshResources*,
    const GpuPaintStrokeMeshResources*, const char* boundary, uint64_t stroke = 0u,
    const GpuPaintStrokeSession* session = nullptr) noexcept;
}
#endif
