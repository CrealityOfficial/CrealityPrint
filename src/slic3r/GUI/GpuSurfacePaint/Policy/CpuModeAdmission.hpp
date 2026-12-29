#ifndef slic3r_GUI_GpuPaintCpuModeAdmission_hpp_
#define slic3r_GUI_GpuPaintCpuModeAdmission_hpp_

#include "../Integration/EntryPreparationPolicy.hpp"
#include <cstring>

namespace Slic3r::GUI {

struct GpuPaintCpuModeAdmission {
    uint64_t host_bytes = 0, gpu_bytes = 0, host_headroom = 0;
    const char* reason = "ready";
    bool admitted = true;
    bool stream_display = false;

    bool insufficient_headroom() const noexcept
    {
        return !admitted && (std::strcmp(reason, "host_headroom") == 0 ||
                            std::strcmp(reason, "device_headroom") == 0);
    }
};

// A single CPU editor can roll back a failed selector allocation. Mode switches
// and scene expansion must check the full cost before retiring existing owners.
enum class GpuPaintCpuScope { FullExpansion, DirectEntry };

// A mode change must admit the whole project's original CPU representation
// before retiring native owners. This checks headroom without allocating it.
// encoded_nibbles sums the largest of the four channels for each volume: one
// CPU painter is active at a time. Source and color rendering remain charged.
// Only direct CPU entry may pass a nonzero streamable_parts count: it retires
// the selected object's scene colors and controls all of its selector VBOs.
inline GpuPaintCpuModeAdmission gpu_paint_admit_cpu_mode(
    const SurfacePaintHostMemoryTelemetry& memory, const SurfacePaintHostMemoryStats& ledger,
    uint64_t facets, uint64_t vertices, uint64_t encoded_nibbles, uint64_t gpu_headroom,
    GpuPaintCpuScope scope = GpuPaintCpuScope::FullExpansion, uint64_t streamable_parts = 0u) noexcept
{
    GpuPaintCpuModeAdmission result;
    if (facets == 0 && vertices == 0 && encoded_nibbles == 0) return result;
    const auto estimate = gpu_paint_plan_entry_fallback(memory, ledger, facets, vertices,
        encoded_nibbles, gpu_headroom);
    // Reuse the conservative selector estimate, plus a separate CPU copy of the
    // color-render staging. An explicit mode switch is not an emergency fallback:
    // use current global limits, not the fallback's modest per-operation cap.
    // GLModel's original P3N3 image uses 84 bytes/triangle (3 * 6 floats
    // and 3 uint32 indices). Reserve two images at 96 bytes/triangle each
    // for retained scene colors plus the next CPU painter's render buffers.
    result.gpu_bytes = gpu_paint_entry_add(uint64_t(64u) << 20u,
        gpu_paint_entry_mul(gpu_paint_entry_add(facets, encoded_nibbles), 192u));
    result.host_bytes = gpu_paint_entry_add(estimate.host_bytes, result.gpu_bytes);
    const auto budget = surface_paint_select_host_memory_budget(memory, ledger.used_bytes);
    // The complete CPU peak already includes selector and both render images.
    // GPU's extra 25% reserve covers those otherwise-unaccounted consumers;
    // applying it again here can strand a project despite sufficient RAM.
    // Keep the OS reserve and the half-physical-RAM cap, counting retained
    // owners once. Ignore stale GPU-task limits for this explicit recovery.
    const uint64_t available = memory.total_bytes ?
        std::min(memory.total_bytes, memory.available_bytes) : memory.available_bytes;
    const uint64_t physical_room = available > budget.reserve_bytes ? available - budget.reserve_bytes : 0u;
    const uint64_t ledger_room = budget.cap_bytes > ledger.used_bytes ? budget.cap_bytes - ledger.used_bytes : 0u;
    result.host_headroom = std::min(physical_room, ledger_room);
    // For ordinary CPU painting the conservative peak is diagnostic only.
    // GLGizmoPainterBase::data_changed handles actual allocation failures.
    const bool direct = scope == GpuPaintCpuScope::DirectEntry;
    if (!direct && !memory.available_valid) result.reason = "memory_unavailable";
    else if (result.host_bytes == UINT64_MAX || result.gpu_bytes == UINT64_MAX)
        result.reason = "estimate_overflow";
    else if (!direct && result.host_bytes > result.host_headroom) result.reason = "host_headroom";
    else if (result.gpu_bytes > gpu_headroom) {
        // Batches bound device allocations only. Preserve the full CPU peak
        // and never infer pressure from missing device telemetry (UINT64_MAX).
        if (direct && streamable_parts != 0u) {
            result.gpu_bytes = std::min(result.gpu_bytes, gpu_paint_legacy_stream_bytes(streamable_parts));
            if (result.gpu_bytes <= gpu_headroom) {
                result.stream_display = true;
                return result;
            }
        }
        result.reason = "device_headroom";
    } else return result;
    result.admitted = false;
    return result;
}

} // namespace Slic3r::GUI
#endif
