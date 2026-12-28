#pragma once

#include "MemoryBudget.hpp"

#ifdef __APPLE__
namespace Slic3r::GUI {

namespace paint_compute {
struct MetalMemorySnapshot {
    uint64_t used = 0;         // Padded Metal + mirrors + pending retirement.
    uint64_t working_set = 0;  // Zero when unavailable or on a discrete GPU.
    uint64_t allocated = 0;    // Includes other Metal users of this device.
    uint64_t limit = 0;        // Installed at the last resource/stroke boundary.
};
MetalMemorySnapshot metal_memory_snapshot();
}

// Leave space outside the logical plan for queued patches, control writes
// and Metal alignment. Large uploads to idle shared buffers need no staging.
inline constexpr uint64_t kMetalUploadReserve = 8ull << 20;

inline uint64_t metal_logical_growth(uint64_t limit, uint64_t used)
{
    const uint64_t remaining = limit > used ? limit - used : 0;
    return remaining > kMetalUploadReserve ? (remaining - kMetalUploadReserve) / 2u : 0;
}

inline GpuPaintMemoryBudget gpu_paint_select_metal_budget(
    const GpuPaintMemoryTelemetry& t, const paint_compute::MetalMemorySnapshot& device,
    uint64_t host_ledger_remaining, uint64_t owned, uint64_t previous = 0)
{
    constexpr uint64_t mib = 1ull << 20;
    // The host observation already reflects this context's live allocations.
    // Only the physical ledger may credit them back, once. Preserve the GL
    // telemetry for compact rendering (UMA has no dedicated VRAM reading).
    auto result = gpu_paint_select_memory_budget(t, device.used);
    if (!t.compute_supported) return result;
    result.owned_bytes = owned;
    result.metal_physical_used_bytes = device.used;
    result.metal_allocated_bytes = device.allocated;
    uint64_t physical = result.budget_bytes;
    if (device.working_set && t.host_total_bytes && t.host_available_valid) {
        result.metal_working_set_bytes = device.working_set;
        // At normal pressure the common policy grants one quarter of spare
        // RAM to logical GL storage. Allow its second physical copy on UMA,
        // leaving at least half of the spare pool for other users. Keep the
        // shared low-memory policy and the total-RAM/8 ceiling unchanged.
        const uint64_t host_reserve = std::max(512u * mib, t.host_total_bytes / 16u);
        const uint64_t available = std::min(t.host_total_bytes, t.host_available_bytes);
        if (available > host_reserve) {
            const uint64_t mirrored = gpu_paint_memory_add(device.used, (available - host_reserve) / 2u);
            result.host_limit_bytes = std::max(result.host_limit_bytes,
                std::min(t.host_total_bytes / 8u, mirrored));
        }
        const uint64_t spare = device.working_set > device.allocated ?
            device.working_set - device.allocated : 0;
        const uint64_t reserve = std::max(256u * mib, spare / 4u);
        result.gpu_limit_bytes = std::min(t.host_total_bytes / 8u,
            gpu_paint_memory_add(device.used, spare > reserve ? spare - reserve : 0));
        physical = std::min(result.host_limit_bytes, result.gpu_limit_bytes);
    }
    physical = std::min(physical, gpu_paint_memory_add(device.used, host_ledger_remaining));
    if (physical >= 16u * mib) physical = physical / (16u * mib) * (16u * mib);
    result.metal_physical_limit_bytes = physical;

    // Other owners, display geometry and outstanding commands are already
    // charged in used. Never lend that space to a second hierarchy.
    const uint64_t growth = metal_logical_growth(physical, device.used);
    uint64_t logical = std::min(physical / 2u, gpu_paint_memory_add(owned, growth));
    if (previous && logical > previous && logical - previous < std::max(32u * mib, previous / 16u))
        logical = previous;
    result.budget_bytes = logical;
    return result;
}
} // namespace Slic3r::GUI
#endif
