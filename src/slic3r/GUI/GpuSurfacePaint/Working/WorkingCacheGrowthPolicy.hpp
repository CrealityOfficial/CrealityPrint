#ifndef slic3r_GUI_GpuPaintWorkingCacheGrowthPolicy_hpp_
#define slic3r_GUI_GpuPaintWorkingCacheGrowthPolicy_hpp_

#include <algorithm>
#include <cstdint>
#include <limits>

namespace Slic3r::GUI {

// A borrowed cache is already in source_owner_bytes. An owned checkpoint cache
// is a separate allocation even though its parent view owns only a GL header.
inline bool gpu_paint_working_immutable_owner_bytes(uint64_t source_owner_bytes,
    uint64_t retained_base_bytes, uint64_t cache_resident_bytes,
    bool cache_borrowed, uint64_t& out_bytes)
{
    out_bytes = 0u;
    const uint64_t maximum = std::numeric_limits<uint64_t>::max();
    if (retained_base_bytes > maximum - source_owner_bytes)
        return false;
    uint64_t bytes = source_owner_bytes + retained_base_bytes;
    if (!cache_borrowed) {
        if (cache_resident_bytes > maximum - bytes)
            return false;
        bytes += cache_resident_bytes;
    }
    out_bytes = bytes;
    return true;
}

// Construction-only scratch does not become cache residency or a reserve for
// the next dispatch. Keep its complete overlapping peak visible on rejection.
inline bool gpu_paint_working_cache_incremental_peak_fits(uint64_t persistent_peak,
    uint64_t patch_bytes, uint64_t budget, uint64_t patch_buffer_limit, uint64_t& out_peak)
{
    out_peak = 0u;
    if (patch_bytes > std::numeric_limits<uint64_t>::max() - persistent_peak) return false;
    out_peak = persistent_peak + patch_bytes;
    return out_peak <= budget && (patch_bytes == 0u || patch_bytes <= patch_buffer_limit);
}

struct GpuPaintWorkingCacheGrowthRequest {
    uint32_t archive_blocks = 0u, default_blocks = 192u;
    uint32_t packet_blocks = 0u, draw_reserve_blocks = 0u;
    uint64_t block_payload_bytes = 327680u, metadata_bytes = 0u;
    uint64_t checkpoint_existing_bytes = 0u, checkpoint_destination_fixed_bytes = 0u;
    uint64_t next_dispatch_fixed_bytes = 0u, configured_budget_bytes = 0u;
    uint64_t device_budget_bytes = 0u, device_buffer_limit_bytes = 0u;
    bool growth_qualified = false, device_telemetry_valid = false;

    // A partial cache must pin one complete root while keeping a separate
    // draw reserve. Full residency needs no reserve or eviction workspace.
    uint32_t minimum_blocks() const
    {
        return static_cast<uint32_t>(std::min<uint64_t>(archive_blocks,
            uint64_t(draw_reserve_blocks) * 2u));
    }
};

struct GpuPaintWorkingCacheGrowthPlan {
    bool valid = false, expanded = false, next_dispatch_peak_valid = false;
    uint32_t selected_blocks = 0u;
    uint64_t cache_bytes = 0u, checkpoint_peak_bytes = 0u, next_dispatch_peak_bytes = 0u;
};

// Keep the historical default only when it can actually serve this archive.
// Required root capacity and optional packet growth share the same old+new
// checkpoint, next-dispatch and device limits; missing proof never admits an
// unusable default as a fallback.
inline GpuPaintWorkingCacheGrowthPlan gpu_paint_plan_working_cache_growth(
    const GpuPaintWorkingCacheGrowthRequest& request)
{
    GpuPaintWorkingCacheGrowthPlan plan;
    const uint64_t maximum = std::numeric_limits<uint64_t>::max();
    const auto add = [&](uint64_t a, uint64_t b, uint64_t& out) {
        if (b > maximum - a) return false;
        out = a + b;
        return true;
    };
    if (request.block_payload_bytes == 0u || request.default_blocks == 0u ||
        request.configured_budget_bytes == 0u || request.draw_reserve_blocks > request.archive_blocks)
        return plan;
    const uint32_t base = std::min(request.default_blocks, request.archive_blocks);
    const uint32_t minimum = request.minimum_blocks();
    const auto evaluate = [&](uint32_t slots, uint64_t budget,
                              GpuPaintWorkingCacheGrowthPlan& value) {
        if (uint64_t(slots) > maximum / request.block_payload_bytes) return false;
        uint64_t cache = uint64_t(slots) * request.block_payload_bytes, peak = 0u;
        if (!add(cache, request.metadata_bytes, cache) ||
            !add(request.checkpoint_existing_bytes, request.checkpoint_destination_fixed_bytes, peak) ||
            !add(peak, cache, peak) || peak > budget ||
            (request.device_buffer_limit_bytes != 0u && cache > request.device_buffer_limit_bytes))
            return false;
        value.valid = true;
        value.selected_blocks = slots;
        value.cache_bytes = cache;
        value.checkpoint_peak_bytes = peak;
        value.next_dispatch_peak_valid = add(request.next_dispatch_fixed_bytes,
            cache, value.next_dispatch_peak_bytes);
        if (!value.next_dispatch_peak_valid) value.next_dispatch_peak_bytes = 0u;
        return true;
    };
    if (!evaluate(base, request.configured_budget_bytes, plan)) return {};
    if (base < minimum) plan = {}; // May still grow, but cannot fall back to this cache.
    if (!request.growth_qualified || !request.device_telemetry_valid ||
        request.device_budget_bytes == 0u || request.device_buffer_limit_bytes == 0u ||
        request.next_dispatch_fixed_bytes == 0u || base == request.archive_blocks)
        return plan;
    const uint64_t budget = std::min(request.configured_budget_bytes, request.device_budget_bytes);
    uint64_t checkpoint_fixed = 0u, next_fixed = 0u;
    if (!add(request.checkpoint_existing_bytes, request.checkpoint_destination_fixed_bytes, checkpoint_fixed) ||
        !add(checkpoint_fixed, request.metadata_bytes, checkpoint_fixed) ||
        !add(request.next_dispatch_fixed_bytes, request.metadata_bytes, next_fixed) ||
        checkpoint_fixed > budget || next_fixed > budget ||
        request.metadata_bytes > request.device_buffer_limit_bytes)
        return plan;
    const uint64_t hard_cap = std::min({uint64_t(request.archive_blocks),
        (budget - checkpoint_fixed) / request.block_payload_bytes,
        (budget - next_fixed) / request.block_payload_bytes,
        (request.device_buffer_limit_bytes - request.metadata_bytes) / request.block_payload_bytes});
    uint64_t desired = request.archive_blocks;
    if (desired > hard_cap) {
        // Root demand also exists at a final checkpoint with no next packet.
        // Optional extra slots still follow a concrete packet, not free budget.
        if (request.packet_blocks > request.archive_blocks) return plan;
        const uint64_t packet_demand = request.packet_blocks == 0u ? 0u :
            uint64_t(request.packet_blocks) + request.draw_reserve_blocks;
        desired = std::min<uint64_t>(request.archive_blocks,
            std::max({uint64_t(base), uint64_t(minimum), packet_demand}));
    }
    const uint32_t selected = static_cast<uint32_t>(std::min(desired, hard_cap));
    if (selected <= base || selected < minimum) return plan;
    GpuPaintWorkingCacheGrowthPlan grown;
    if (!evaluate(selected, budget, grown) || !grown.next_dispatch_peak_valid ||
        grown.next_dispatch_peak_bytes > budget)
        return plan;
    grown.expanded = true;
    return grown;
}

} // namespace Slic3r::GUI
#endif
