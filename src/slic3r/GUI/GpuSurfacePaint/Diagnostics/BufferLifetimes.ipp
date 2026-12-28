// Included by MemoryBudget.cpp inside Slic3r::GUI. No GL calls, locks, heap
// allocation or physical-residency claims. Production paint owners use one GL
// thread; names/serials describe that thread's instrumented lifetimes only.
namespace {
struct PaintBufferLifetime {
    unsigned int name = 0;
    const char* role = "unknown";
    uint64_t serial = 0, bytes = 0, born = 0, uploads = 0, readbacks = 0;
};
struct PaintBufferLifetimeLedger {
    std::array<PaintBufferLifetime, 512> entries{};
    uint64_t serial = 0, live = 0, peak = 0, allocated = 0, retired = 0;
    uint64_t uploads = 0, readbacks = 0, dropped = 0;
};
thread_local PaintBufferLifetimeLedger paint_buffer_lifetimes;
}

void gpu_paint_track_buffer_retirement(unsigned int name) noexcept
{
    if (!name || !gpu_paint_memory_trace_enabled()) return;
    auto& ledger = paint_buffer_lifetimes;
    for (auto& entry : ledger.entries) if (entry.name == name) {
        ledger.live -= entry.bytes;
        ledger.retired += entry.bytes;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_buffer_lifetime result=delete_requested"
                << " role=" << entry.role << " buffer_id=" << name << " lifetime=" << entry.serial
                << " bytes=" << entry.bytes << " age_us=" << PaintProfiling::timestamp_us() - entry.born
                << " uploaded_bytes=" << entry.uploads << " readback_bytes=" << entry.readbacks
                << " tracked_live_bytes=" << ledger.live << " driver_release_unmeasured=1";
        });
        entry = {};
        return;
    }
}

void gpu_paint_track_buffer_allocation(const char* role, unsigned int name, uint64_t bytes) noexcept
{
    if (!name || !gpu_paint_memory_trace_enabled()) return;
    auto& ledger = paint_buffer_lifetimes;
    // These sites allocate new names; a duplicate denotes missing retirement
    // instrumentation/context ambiguity. Do not silently count it twice.
    for (const auto& entry : ledger.entries) if (entry.name == name) { ++ledger.dropped; return; }
    for (auto& entry : ledger.entries) if (!entry.name) {
        entry = {name, role, ++ledger.serial, bytes, PaintProfiling::timestamp_us(), 0u, 0u};
        ledger.live += bytes; ledger.allocated += bytes;
        ledger.peak = std::max(ledger.peak, ledger.live);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_buffer_lifetime result=allocation_requested"
                << " role=" << role << " buffer_id=" << name << " lifetime=" << entry.serial
                << " bytes=" << bytes << " tracked_live_bytes=" << ledger.live
                << " scope=instrumented_gl_thread logical_bytes_not_driver_residency=1";
        });
        return;
    }
    ++ledger.dropped;
}

void gpu_paint_track_buffer_transfer(unsigned int name, uint64_t upload, uint64_t readback) noexcept
{
    if (!name || !gpu_paint_memory_trace_enabled()) return;
    auto& ledger = paint_buffer_lifetimes;
    ledger.uploads += upload; ledger.readbacks += readback;
    for (auto& entry : ledger.entries) if (entry.name == name) {
        entry.uploads += upload; entry.readbacks += readback;
        return;
    }
}

void gpu_paint_log_buffer_lifetimes(const char* boundary, uint64_t stroke) noexcept
{
    if (!gpu_paint_memory_trace_enabled()) return;
    const auto& ledger = paint_buffer_lifetimes;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_buffer_lifetimes boundary=" << boundary << " stroke_id=" << stroke
            << " tracked_live_bytes=" << ledger.live << " tracked_peak_bytes=" << ledger.peak
            << " cumulative_allocated_bytes=" << ledger.allocated << " cumulative_retired_bytes=" << ledger.retired
            << " cumulative_upload_bytes=" << ledger.uploads << " cumulative_readback_bytes=" << ledger.readbacks
            << " dropped_lifetimes=" << ledger.dropped
            << " scope=instrumented_gl_thread cumulative_is_not_residency=1 driver_release_unmeasured=1";
    });
}
