#pragma once

#include "../Policy/MemoryBudget.hpp"

namespace Slic3r::GUI {

// Only for an active compact projection on a unified-memory Metal device.
// Metal and GL consume the same physical pool. Keep the global telemetry
// unchanged: this allowance cannot grant VRAM, history or a larger Page stage.
inline uint64_t metal_compact_headroom(const GpuPaintMemoryTelemetry& t,
    uint64_t ledger_remaining)
{
    if (!t.compute_supported || !t.host_available_valid || t.host_total_bytes == 0 ||
        t.gpu_available_valid || t.source != GpuPaintMemorySource::Unavailable)
        return 0;
    const uint64_t reserve = std::max<uint64_t>(512ull << 20u, t.host_total_bytes / 16u);
    const uint64_t available = std::min(t.host_total_bytes, t.host_available_bytes);
    return available > reserve ? std::min(available - reserve, ledger_remaining) : 0;
}

inline uint64_t metal_compact_copy_limit(uint64_t headroom, uint64_t stage_bytes,
    uint64_t owner_bytes, uint64_t history_bytes, uint64_t fixed_bytes)
{
    const uint64_t retained = gpu_paint_memory_add(owner_bytes, history_bytes);
    if (retained >= stage_bytes) return 0;
    // Retained owners already reduce current free memory. Charge them once
    // against the matching stage, then bound CPU construction and GL upload.
    const uint64_t spare = std::min(stage_bytes - retained, headroom);
    return spare > fixed_bytes ? (spare - fixed_bytes) / 2u : 0;
}

} // namespace Slic3r::GUI
