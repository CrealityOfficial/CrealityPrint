#ifndef slic3r_GUI_GpuSurfacePaint_ProgressSchedule_hpp_
#define slic3r_GUI_GpuSurfacePaint_ProgressSchedule_hpp_

#include <algorithm>
#include <cstdint>
#include <type_traits>

namespace Slic3r::GUI {

// Owner-thread continuation keeps the existing dispatch size and zero-timeout
// fence checks. Only productive steps may bypass the timer, within both bounds.
inline constexpr unsigned kGpuPaintProgressStepLimit = 4;
inline constexpr uint64_t kGpuPaintProgressStepBudgetUs = 2000;
inline constexpr unsigned kGpuPaintProgressImmediateLimit = 4;
inline constexpr uint64_t kGpuPaintProgressImmediateBudgetUs = 4000;
// Frozen HeightRange input cannot receive another live sample. It may spend a
// larger, still sub-frame owner-thread budget to chain metadata/checkpoint
// steps, while every GPU dispatch remains independently TDR bounded.
inline constexpr unsigned kGpuPaintHeightFastDrainProgressStepLimit = 8;
inline constexpr uint64_t kGpuPaintHeightFastDrainProgressStepBudgetUs = 6000;
inline constexpr unsigned kGpuPaintHeightFastDrainImmediateLimit = 8;
inline constexpr uint64_t kGpuPaintHeightFastDrainImmediateBudgetUs = 12000;
inline constexpr int kGpuPaintHeightFastDrainGpuWaitMaxMs = 2;

// This is a scheduling window rather than a reservation. The runtime's exact
// source + destination + Page evidence + scratch peak admission remains the
// final authority and may checkpoint earlier under real residency pressure.
// Charging 1 KiB per target page leaves conservative model-dependent headroom
// over the 160-byte ping-pong Page payload plus its packed dirty bits:
// a 1.5 GiB budget selects 1.5 Mi pages. Larger devices may select up to the
// 4 Mi scheduling ceiling; runtime device and exact peak-residency admission
// remain authoritative before any buffer is allocated.
inline constexpr uint32_t kGpuPaintHeightFastDrainArchiveMinimumPages =
    3u * 262'144u;
inline constexpr uint32_t kGpuPaintHeightFastDrainArchiveMaximumPages =
    4'194'304u;
inline constexpr uint32_t kGpuPaintHeightFastDrainArchivePageBucket =
    65'536u;
inline constexpr uint64_t kGpuPaintHeightFastDrainBudgetBytesPerPage =
    1'024u;

struct GpuPaintHeightFastDrainPlan {
    bool enabled = false;
    bool budget_limited = false;
    bool target_range_admitted = false;
    uint32_t archive_checkpoint_pages = 0u;
    uint32_t continuation_segment_count = 0u;
    uint32_t catch_up_segment_count = 0u;
    uint64_t scheduled_window_budget_bytes = 0u;
};

inline GpuPaintHeightFastDrainPlan gpu_paint_height_fast_drain_plan(
    uint64_t residency_budget_bytes, bool enabled,
    uint32_t ordinary_archive_checkpoint_pages)
{
    GpuPaintHeightFastDrainPlan result;
    result.enabled = enabled;
    result.archive_checkpoint_pages = ordinary_archive_checkpoint_pages;
    result.continuation_segment_count = 8u;
    result.catch_up_segment_count = 16u;
    if (!enabled || residency_budget_bytes == 0u)
        return result;

    const uint64_t affordable_pages =
        residency_budget_bytes / kGpuPaintHeightFastDrainBudgetBytesPerPage;
    const uint64_t bucketed_pages =
        affordable_pages / kGpuPaintHeightFastDrainArchivePageBucket *
        kGpuPaintHeightFastDrainArchivePageBucket;
    const uint64_t ordinary_floor = std::min<uint64_t>(
        ordinary_archive_checkpoint_pages,
        kGpuPaintHeightFastDrainArchiveMaximumPages);
    const uint64_t selected_pages = std::clamp<uint64_t>(
        bucketed_pages, ordinary_floor,
        kGpuPaintHeightFastDrainArchiveMaximumPages);
    result.archive_checkpoint_pages =
        static_cast<uint32_t>(selected_pages);
    result.budget_limited = selected_pages <
        kGpuPaintHeightFastDrainArchiveMaximumPages;
    result.target_range_admitted = selected_pages >=
        kGpuPaintHeightFastDrainArchiveMinimumPages;
    result.scheduled_window_budget_bytes = selected_pages *
        kGpuPaintHeightFastDrainBudgetBytesPerPage;

    // Each height segment is already work-partitioned to roughly 131k visits.
    // The 2M shader watchdogs remain unchanged and preserve an exact WORK
    // cursor, so this only amortizes host publication and cannot create a
    // larger uninterruptible GPU kernel.
    result.continuation_segment_count = 64u;
    result.catch_up_segment_count = 128u;
    return result;
}

// A startup preference only. Dense boundary input keeps the fast archive
// window; small/uniform input need not reserve that whole window in advance.
// Shader overflow, device limits and old+new peak admission still govern growth.
inline uint32_t gpu_paint_height_startup_page_capacity(
    uint32_t preferred_pages, uint32_t minimum_pages,
    uint64_t estimated_refinement_work, bool demand_known)
{
    if (preferred_pages == 0u || minimum_pages == 0u || minimum_pages > preferred_pages)
        return 0u;
    if (!demand_known)
        return std::min(preferred_pages, std::max(minimum_pages, 262'144u));
    const uint64_t demand = std::min<uint64_t>(preferred_pages,
        std::max<uint64_t>(minimum_pages, estimated_refinement_work));
    const uint64_t bucket = kGpuPaintHeightFastDrainArchivePageBucket;
    return static_cast<uint32_t>(std::min<uint64_t>(preferred_pages,
        ((demand + bucket - 1u) / bucket) * bucket));
}

// A replay knows the entire accepted wire. Use one page per root reference
// as a sizing hint, bounded by the scheduled archive window. The actual
// allocation still has to pass device, scratch and peak residency checks.
inline uint32_t gpu_paint_height_replay_page_capacity(
    uint32_t initial_pages, uint32_t window_pages, uint64_t accepted_roots)
{
    if (initial_pages == 0u || window_pages <= initial_pages)
        return initial_pages;
    return gpu_paint_height_startup_page_capacity(window_pages, initial_pages, accepted_roots, true);
}

// Once the terminal archive owns the exact frozen input, neither later Page
// publication nor fail-closed rollback needs the host command wire. Keep the
// CPU replay samples outside this helper: the caller may still need them for
// the established compatibility/fallback path. Returning a capacity-based
// lower bound makes release visible in profiles without allocating a second
// accounting structure.
template<class StrokeSession>
inline uint64_t gpu_paint_release_frozen_height_host_inputs(
    StrokeSession& session)
{
    uint64_t released_bytes = 0u;
    const auto account_vector = [&](const auto& values) {
        using Vector = std::decay_t<decltype(values)>;
        using Value = typename Vector::value_type;
        released_bytes += static_cast<uint64_t>(values.capacity()) *
            sizeof(Value);
    };
    const auto release_vector = [&](auto& values) {
        using Vector = std::decay_t<decltype(values)>;
        account_vector(values);
        Vector empty;
        empty.swap(values);
    };

    for (const auto& segment :
         session.persistent_hierarchy_working_segments)
    {
        account_vector(segment.roots);
        account_vector(segment.height_roots);
    }
    release_vector(session.persistent_hierarchy_working_segments);

    // Brush transfers its validated wire into a const owner at pen-up. Drop
    // that payload at the same terminal boundary as the mutable Height wire.
    if (session.persistent_hierarchy_frozen_brush_wire) {
        const auto& frozen = *session.persistent_hierarchy_frozen_brush_wire;
        account_vector(frozen.segments);
        account_vector(frozen.roots);
        account_vector(frozen.initial_frontier);
        account_vector(frozen.initial_height_facets);
        account_vector(frozen.prefix_payload_hashes);
        session.persistent_hierarchy_frozen_brush_wire.reset();
    }

    auto& wire = session.persistent_hierarchy_latest_working_wire;
    release_vector(wire.segments);
    release_vector(wire.roots);
    release_vector(wire.initial_frontier);
    release_vector(wire.initial_height_facets);
    release_vector(wire.prefix_payload_hashes);

    auto& append =
        session.persistent_hierarchy_working_wire_append_state;
    release_vector(append.frontier_visit_epochs);
    append.reset();
    return released_bytes;
}

inline unsigned gpu_paint_progress_step_limit(bool height_fast_drain)
{
    return height_fast_drain ? kGpuPaintHeightFastDrainProgressStepLimit :
                               kGpuPaintProgressStepLimit;
}
inline uint64_t gpu_paint_progress_step_budget_us(bool height_fast_drain)
{
    return height_fast_drain ? kGpuPaintHeightFastDrainProgressStepBudgetUs :
                               kGpuPaintProgressStepBudgetUs;
}
inline bool gpu_paint_continue_ready_steps(unsigned steps, uint64_t elapsed_us,
    bool made_progress, bool height_fast_drain = false)
{
    return made_progress &&
        steps < gpu_paint_progress_step_limit(height_fast_drain) &&
        elapsed_us < gpu_paint_progress_step_budget_us(height_fast_drain);
}
inline bool gpu_paint_allow_immediate_progress(unsigned callbacks,
    uint64_t elapsed_us, bool requested, bool height_fast_drain = false)
{
    const unsigned limit = height_fast_drain ?
        kGpuPaintHeightFastDrainImmediateLimit :
        kGpuPaintProgressImmediateLimit;
    const uint64_t budget = height_fast_drain ?
        kGpuPaintHeightFastDrainImmediateBudgetUs :
        kGpuPaintProgressImmediateBudgetUs;
    return requested && callbacks < limit && elapsed_us < budget;
}
enum class GpuPaintProgressWait { Owner, GpuFence, CpuWorker };
enum class GpuPaintSnapshotPredecessorAction { Proceed, Wait, Reject };
inline GpuPaintSnapshotPredecessorAction
gpu_paint_snapshot_predecessor_action(bool gate_required,
                                      bool predecessor_published,
                                      bool producer_accepted,
                                      bool publication_attempted)
{
    if (!gate_required || predecessor_published)
        return GpuPaintSnapshotPredecessorAction::Proceed;
    // An accepted producer without a ready candidate is still running. Once a
    // candidate publication was attempted, failure is deterministic and must
    // not become an endless finalization retry.
    return producer_accepted && !publication_attempted ?
        GpuPaintSnapshotPredecessorAction::Wait :
        GpuPaintSnapshotPredecessorAction::Reject;
}
inline const char* gpu_paint_progress_wait_name(GpuPaintProgressWait wait)
{
    switch (wait) {
    case GpuPaintProgressWait::GpuFence: return "gpu_fence";
    case GpuPaintProgressWait::CpuWorker: return "cpu_worker";
    default: return "owner_work";
    }
}
// An in-flight GPU batch needs time to execute; progress that submitted it is
// not permission to poll its new fence immediately. CPU work has its own cadence.
inline bool gpu_paint_progress_can_continue(GpuPaintProgressWait wait, bool made_progress)
{
    return wait == GpuPaintProgressWait::Owner && made_progress;
}
enum class GpuPaintProgressFenceResult { None, Pending, Ready, Failed };
inline const char* gpu_paint_progress_fence_name(GpuPaintProgressFenceResult result)
{
    switch (result) {
    case GpuPaintProgressFenceResult::Pending: return "pending";
    case GpuPaintProgressFenceResult::Ready: return "ready";
    case GpuPaintProgressFenceResult::Failed: return "failed";
    default: return "not_checked";
    }
}
struct GpuPaintProgressFenceEvidence {
    uint64_t checks = 0, ready = 0, pending = 0, failed = 0;
    uint64_t checked_us = 0, receipt_serial = 0, update_serial = 0;
    const char* stage = "none";
    GpuPaintProgressFenceResult result = GpuPaintProgressFenceResult::None;
    void observe(uint64_t now, uint64_t receipt, uint64_t update,
        const char* where, GpuPaintProgressFenceResult value)
    {
        ++checks;
        ready += value == GpuPaintProgressFenceResult::Ready;
        pending += value == GpuPaintProgressFenceResult::Pending;
        failed += value == GpuPaintProgressFenceResult::Failed;
        checked_us = now; receipt_serial = receipt; update_serial = update;
        stage = where; result = value;
    }
};
struct GpuPaintProgressSchedule {
    GpuPaintProgressWait wait = GpuPaintProgressWait::Owner;
    bool immediate_requested = false;
    bool scheduled_immediate = false;
    int scheduled_delay_ms = 0;
    unsigned immediate_chain = 0;
    uint64_t chain_started_us = 0;
    uint64_t scheduled_us = 0;
    uint64_t immediate_callbacks = 0, timer_callbacks = 0, poll_steps = 0;
    uint64_t budget_yields = 0;
    uint64_t wake_delay_total_us = 0, wake_delay_max_us = 0;
    uint64_t deadline_late_total_us = 0, gui_queue_total_us = 0;
    uint64_t deadline_late_max_us = 0, gui_queue_max_us = 0;
    uint64_t fence_checks = 0, fence_pending = 0, fence_ready = 0, fence_failed = 0;
    uint64_t gpu_wait_callbacks = 0, cpu_wait_callbacks = 0;
    unsigned geometry_fence_misses = 0;
    bool native_owner_delivery = false;
    uint64_t callback_work_us = 0u, context_work_us = 0u, telemetry_work_us = 0u;
};

// CPU steady-clock evidence; observed completion is an upper bound, never a
// subtraction from GPU timestamps. Kept with each in-flight fence owner.
struct GpuPaintSubmissionTiming {
    uint64_t queued_us = 0u, flush_begin_us = 0u, flush_end_us = 0u;
    uint64_t first_poll_us = 0u, last_pending_us = 0u, observed_us = 0u;
    uint64_t polls = 0u;
    uint64_t previous_poll_us = 0u, max_poll_gap_us = 0u;
    uint64_t poll_call_total_us = 0u, poll_call_max_us = 0u;
    uint64_t receipt_serial = 0u, adaptive_batch_token = 0u;
};
inline constexpr int kGpuPaintCpuWaitIntervalMs = 16;
inline constexpr int kGpuPaintImmutableWaitRefreshIntervalMs = 100;
// Private CPU preparation does not change the accepted input or visible value.
// Keep a bounded fallback poll while completion notifications may wake sooner.
inline int gpu_paint_next_immutable_cpu_wait_interval_ms(
    int previous_ms, bool made_progress) noexcept
{
    return made_progress ? kGpuPaintCpuWaitIntervalMs :
        std::clamp(previous_ms, 8, 50) * 2;
}
inline int gpu_paint_immutable_wait_idle_refresh_delay_ms(
    uint64_t now_us, uint64_t last_present_us, bool immediate) noexcept
{
    if (immediate || last_present_us == 0u || now_us < last_present_us)
        return 0;
    constexpr uint64_t interval_us =
        uint64_t(kGpuPaintImmutableWaitRefreshIntervalMs) * 1000u;
    const uint64_t elapsed_us = now_us - last_present_us;
    return elapsed_us < interval_us ?
        static_cast<int>((interval_us - elapsed_us + 999u) / 1000u) : 0;
}
inline constexpr uint64_t kGpuPaintIdleColdQuietUs = 1'000'000u;
inline constexpr uint64_t kGpuPaintIdleColdPrerequisiteWaitUs = 30'000'000u;
inline constexpr uint64_t kGpuPaintIdleColdCompactPrepareWaitUs = 120'000'000u;
inline constexpr int kGpuPaintColdPrerequisiteRetryMs = 250;
inline constexpr uint64_t kGpuPaintColdPrepareHostLimitBytes = uint64_t(128u) << 20u;
inline uint64_t gpu_paint_idle_cold_raw_limit(uint64_t total_ram_bytes,
    bool system_pressure) noexcept
{
    if (system_pressure) return uint64_t(256u) << 20u;
    return std::clamp(total_ram_bytes / 16u,
        uint64_t(512u) << 20u, uint64_t(2u) << 30u);
}
inline constexpr int kGpuPaintPreviewRefreshIntervalMs = 16;
inline int gpu_paint_next_progress_interval_ms(
    int previous_ms, bool gpu_tail_pending, bool made_progress)
{
    if (!gpu_tail_pending) return kGpuPaintCpuWaitIntervalMs;
    if (made_progress) return 1;
    return std::clamp(previous_ms, 1, 4) * 2;
}

inline int gpu_paint_next_wait_interval_ms(int previous_ms,
    GpuPaintProgressWait before, GpuPaintProgressWait after,
    bool made_progress, bool height_fast_drain = false,
    bool immutable_cpu_wait = false)
{
    if (immutable_cpu_wait && after == GpuPaintProgressWait::CpuWorker) {
        const int interval = gpu_paint_next_immutable_cpu_wait_interval_ms(
            previous_ms, made_progress);
        // Frozen Height joins share the bounded deadline of their GPU fences.
        return height_fast_drain ?
            std::min(interval, kGpuPaintHeightFastDrainGpuWaitMaxMs) : interval;
    }
    // Archive upload may submit a fence without changing the hierarchy's
    // receipt/publication tuple. Leaving CPU preparation still resets backoff.
    const int interval = gpu_paint_next_progress_interval_ms(previous_ms,
        after != GpuPaintProgressWait::CpuWorker,
        made_progress || (after == GpuPaintProgressWait::GpuFence && before != after));
    // Polling a frozen height fence is a fixed-header zero-timeout check. A
    // 2ms cap removes accumulated timer gaps without spinning on CPU workers.
    if (height_fast_drain)
        return std::min(interval, after == GpuPaintProgressWait::CpuWorker ?
            4 : kGpuPaintHeightFastDrainGpuWaitMaxMs);
    return interval;
}

// Most short geometry batches complete between the first two polls. Give
// their first miss one more 1ms timer tick, then back off on a slow fence.
// CPU joins, owner work and independent Fill/Region scheduling are unchanged.
inline int gpu_paint_geometry_poll_interval(int interval, unsigned& misses,
    GpuPaintProgressWait wait, bool made_progress, bool sealed_geometry)
{
    if (!sealed_geometry || wait != GpuPaintProgressWait::GpuFence || made_progress) {
        misses = 0;
        return interval;
    }
    if (misses == 0) {
        ++misses;
        return 1;
    }
    return interval;
}

} // namespace Slic3r::GUI
#endif
