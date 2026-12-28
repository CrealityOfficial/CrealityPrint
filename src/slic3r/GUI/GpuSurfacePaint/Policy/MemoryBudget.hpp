#ifndef slic3r_GUI_MemoryBudget_hpp_
#define slic3r_GUI_MemoryBudget_hpp_

#include <algorithm>
#include <cstdint>
#include <limits>

namespace Slic3r::GUI {

// Only a fallback for missing device telemetry / explicit CPU reference users.
// Production bridges replace this with a boundary-sampled budget, regardless
// of source facet count or tool. This is not a GPU allocation guarantee.
inline constexpr uint64_t kGpuPaintMemoryFallbackBudgetBytes = 1ull << 30;
inline constexpr uint32_t kGpuPaintMemoryBudgetPolicyVersion = 3;

enum class GpuPaintMemorySource : uint8_t { Unavailable, Nvx, Ati };
inline const char* gpu_paint_memory_source_name(GpuPaintMemorySource source)
{
    switch (source) {
    case GpuPaintMemorySource::Nvx: return "gl_nvx";
    case GpuPaintMemorySource::Ati: return "gl_ati";
    default: return "host_fallback";
    }
}

struct GpuPaintMemoryTelemetry {
    GpuPaintMemorySource source = GpuPaintMemorySource::Unavailable;
    uint64_t gpu_total_bytes = 0; // Dedicated memory only; never auxiliary RAM.
    uint64_t gpu_available_bytes = 0;
    uint64_t host_total_bytes = 0;
    uint64_t host_available_bytes = 0;
    bool gpu_available_valid = false; // Zero free memory is valid pressure.
    bool host_available_valid = false;
    bool compute_supported = false;
};

struct GpuPaintMemoryBudget {
    GpuPaintMemoryTelemetry telemetry;
    uint64_t owned_bytes = 0;
    uint64_t gpu_limit_bytes = 0;
    uint64_t host_limit_bytes = 0;
    uint64_t budget_bytes = 0;
    bool selected = false;
#ifdef __APPLE__
    // Context-wide limit, including display mirrors and in-flight leases.
    // budget_bytes above is the logical capacity of the requesting owner.
    uint64_t metal_physical_limit_bytes = 0;
    uint64_t metal_physical_used_bytes = 0;
    uint64_t metal_working_set_bytes = 0;
    uint64_t metal_allocated_bytes = 0;
#endif
};

inline uint64_t gpu_paint_memory_add(uint64_t a, uint64_t b)
{
    return b > std::numeric_limits<uint64_t>::max() - a ?
        std::numeric_limits<uint64_t>::max() : a + b;
}

enum class GpuPaintHostPressureAction : uint8_t { Wait, Retry, Exhausted };

// A checkpoint may wait for transient host pressure without discarding READY.
// This is scheduling only: it never grants bytes or changes the host reserve.
struct GpuPaintHostPressureRecovery {
    static constexpr uint64_t probe_interval_us = 50'000u;
    static constexpr uint64_t timeout_us = 3'000'000u;
    static constexpr uint32_t max_retries = 3u;
    bool started = false, waiting = false;
    uint32_t retries = 0u;
    uint64_t started_us = 0u, next_probe_us = 0u, required_bytes = 0u;
    uint64_t wait_started_us = 0u, waited_us = 0u;

    bool exhausted(uint64_t now) const noexcept
    {
        return retries >= max_retries ||
            (started && now >= started_us && now - started_us >= timeout_us);
    }
    bool begin(uint64_t now, uint64_t bytes) noexcept
    {
        if (exhausted(now)) return false;
        if (!started) { started = true; started_us = now; }
        waiting = true;
        wait_started_us = now;
        required_bytes = std::max(required_bytes, bytes);
        next_probe_us = gpu_paint_memory_add(now, probe_interval_us);
        return true;
    }
    bool probe_due(uint64_t now) const noexcept
    {
        return waiting && (now >= next_probe_us || exhausted(now));
    }
    uint64_t total_wait_us(uint64_t now) const noexcept
    {
        return gpu_paint_memory_add(waited_us,
            waiting && now >= wait_started_us ? now - wait_started_us : 0u);
    }
    GpuPaintHostPressureAction poll(uint64_t now, uint64_t used, uint64_t limit) noexcept
    {
        if (exhausted(now)) return GpuPaintHostPressureAction::Exhausted;
        if (!probe_due(now)) return GpuPaintHostPressureAction::Wait;
        next_probe_us = gpu_paint_memory_add(now, probe_interval_us);
        if (used > limit || required_bytes > limit - used)
            return GpuPaintHostPressureAction::Wait;
        waiting = false;
        ++retries;
        waited_us = gpu_paint_memory_add(waited_us, now >= wait_started_us ? now - wait_started_us : 0u);
        return GpuPaintHostPressureAction::Retry;
    }
};

// Pure policy, shared by every platform and independent of mesh / tool size.
// owned_bytes contains THIS hierarchy's actual retained allocations once, not
// desired capacities or the process's total usage. Other owners and applications
// already reduce observed free memory and must never be credited back here.
inline GpuPaintMemoryBudget gpu_paint_select_memory_budget(
    const GpuPaintMemoryTelemetry& telemetry, uint64_t owned_bytes,
    uint64_t previous_budget_bytes = 0)
{
    constexpr uint64_t mib = 1ull << 20;
    GpuPaintMemoryBudget result;
    result.telemetry = telemetry;
    result.owned_bytes = owned_bytes;
    result.selected = true;
    if (!telemetry.compute_supported)
        return result; // Budget policy never enables an unsupported backend.

    const uint64_t host_total = telemetry.host_total_bytes;
    // Leave most RAM to Store, Undo, compatibility materialization and slicing.
    // Host and GPU limits are intersected, never added, including UMA devices.
    result.host_limit_bytes = host_total != 0 ? host_total / 8u :
        kGpuPaintMemoryFallbackBudgetBytes;
    if (telemetry.host_available_valid) {
        const uint64_t available = host_total != 0 ?
            std::min(host_total, telemetry.host_available_bytes) : telemetry.host_available_bytes;
        constexpr uint64_t reserve_floor = 512u * mib;
        const uint64_t reserve = std::max(reserve_floor, host_total / 16u);
        // Keep the usual 75%-of-spare headroom policy when RAM is plentiful. When
        // the process is below the total-memory reserve, using
        // (available - reserve) produces zero headroom even though hundreds
        // of MiB may still be safely available. Retain a smaller emergency
        // reserve in that pressure band so a bounded working window can be
        // re-armed after painter re-entry. The emergency grant is capped at
        // 512 MiB and at 75% of memory above the 512 MiB floor. Retained bytes
        // are already accounted for by owned_bytes.
        const uint64_t spare = available > reserve ? available - reserve : 0u;
        const uint64_t pressure_spare = available > reserve_floor ?
            available - reserve_floor : 0u;
        // Keep the established 75%-of-spare grant while the normal reserve is
        // available. Below that reserve, use the smaller emergency pool and
        // cap it at 512 MiB; the conditional above makes the subtraction safe
        // when available RAM is below the 512 MiB floor. The normal branch
        // must not inherit the emergency cap: a dense model can need more
        // than 512 MiB for a lossless checkpoint/archive ping-pong window.
        const uint64_t headroom = available >= reserve ?
            std::max(spare / 4u,
                     std::min(512u * mib, spare - spare / 4u)) :
            std::min(512u * mib,
                     pressure_spare - pressure_spare / 4u);
        result.host_limit_bytes = std::min(result.host_limit_bytes,
            gpu_paint_memory_add(owned_bytes, headroom));
    } else {
        result.host_limit_bytes = std::min(result.host_limit_bytes,
            kGpuPaintMemoryFallbackBudgetBytes);
    }

    const bool device_hint = telemetry.source != GpuPaintMemorySource::Unavailable &&
        telemetry.gpu_available_valid &&
        (telemetry.gpu_total_bytes == 0 ||
         telemetry.gpu_available_bytes <= telemetry.gpu_total_bytes);
    if (device_hint) {
        const uint64_t free = telemetry.gpu_available_bytes;
        const uint64_t reserve = std::max(256u * mib, free / 4u);
        result.gpu_limit_bytes = gpu_paint_memory_add(owned_bytes,
            free > reserve ? free - reserve : 0u);
        if (telemetry.gpu_total_bytes != 0) {
            const uint64_t total = telemetry.gpu_total_bytes;
            result.gpu_limit_bytes = std::min(result.gpu_limit_bytes, total - total / 4u);
        }
    } else {
        // System RAM does not prove that an unknown discrete GPU has that much
        // VRAM. Keep the conservative ceiling until a current-context provider
        // supplies usable device telemetry; low RAM can still reduce it.
        result.gpu_limit_bytes = kGpuPaintMemoryFallbackBudgetBytes;
        if (host_total != 0)
            result.gpu_limit_bytes = std::min(result.gpu_limit_bytes, host_total / 16u);
    }
    uint64_t budget = std::min(result.gpu_limit_bytes, result.host_limit_bytes);
    // Round down, never force a minimum above observed headroom. A lower budget
    // blocks new allocations; it does not free or invalidate committed data.
    if (budget >= 16u * mib)
        budget = budget / (16u * mib) * (16u * mib);
    // Ignore small upward fluctuations across boundaries. Downward pressure is
    // applied at the next boundary even when allocations are already retained.
    if (previous_budget_bytes != 0 && budget > previous_budget_bytes &&
        budget - previous_budget_bytes < std::max(64u * mib, previous_budget_bytes / 16u))
        budget = previous_budget_bytes;
    result.budget_bytes = budget;
    return result;
}

// Compatibility allocates a new CPU plan; there is no retained-owner credit.
// Valid zero availability is pressure. Unknown telemetry keeps the bounded
// caller fallback. The process-wide lease remains an independent hard limit.
struct GpuPaintCompatibilityHeadroom {
    uint64_t budget_bytes = 0;
    uint64_t reserve_bytes = 0;
};
inline GpuPaintCompatibilityHeadroom gpu_paint_compatibility_headroom(
    uint64_t total, uint64_t available, bool available_valid,
    uint64_t process_capacity, uint64_t fallback)
{
    if (!available_valid)
        return {std::min(process_capacity, fallback), 0u};
    if (total != 0u) available = std::min(total, available);
    const uint64_t reserve = std::max(uint64_t(512u) << 20,
        std::max(total / 32u, available / 4u));
    return {std::min(process_capacity, available > reserve ? available - reserve : 0u), reserve};
}

// GUI GL thread only, with the rendering context current. Queries hints only:
// no GPU allocations, waits, adapter enumeration, configuration writes or threads.
GpuPaintMemoryBudget gpu_paint_query_memory_budget(uint64_t owned_bytes,
    uint64_t previous_budget_bytes = 0);
// Only resource/stroke boundaries install a backend limit. A read-only
// estimate for hover, display or fill cannot overwrite a live stroke's limit.
#ifdef __APPLE__
GpuPaintMemoryBudget gpu_paint_begin_memory_budget(uint64_t owned_bytes,
    uint64_t previous_budget_bytes = 0);
#else
inline GpuPaintMemoryBudget gpu_paint_begin_memory_budget(uint64_t owned_bytes,
    uint64_t previous_budget_bytes = 0)
{
    return gpu_paint_query_memory_budget(owned_bytes, previous_budget_bytes);
}
#endif
void gpu_paint_log_memory_budget(const GpuPaintMemoryBudget& budget,
    const char* boundary, uint64_t stroke_id = 0);

} // namespace Slic3r::GUI
#endif
