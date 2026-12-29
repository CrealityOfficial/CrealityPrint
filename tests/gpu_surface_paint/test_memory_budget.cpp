#include "slic3r/GUI/GpuSurfacePaint/Policy/MemoryBudget.hpp"
#ifdef __APPLE__
#include "slic3r/GUI/GpuSurfacePaint/Policy/MetalMemoryBudget.hpp"
#endif
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/PagePreparationPolicy.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/CompactDisplayPreparationPolicy.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include <iostream>
#include <stdexcept>
using namespace Slic3r::GUI;
namespace {
constexpr uint64_t gib = 1ull << 30, mib = 1ull << 20;
void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}
GpuPaintMemoryTelemetry device()
{
    GpuPaintMemoryTelemetry t;
    t.compute_supported = true;
    t.source = GpuPaintMemorySource::Nvx;
    t.gpu_total_bytes = 8u * gib;
    t.gpu_available_bytes = 6u * gib;
    t.gpu_available_valid = true;
    t.host_total_bytes = 64u * gib;
    t.host_available_bytes = 32u * gib;
    t.host_available_valid = true;
    return t;
}
#ifdef __APPLE__
void check_metal_budget()
{
    GpuPaintMemoryTelemetry t;
    t.compute_supported = t.host_available_valid = true;
    t.host_total_bytes = 24u * gib;
    t.host_available_bytes = 6781648896u;
    // First 5.37 mm height stroke on the 9,533,128-face fixture. The live
    // ledger also owns normals and GL mirrors outside this Page.
    paint_compute::MetalMemorySnapshot m{381326412u, 19069665280ull, 3u * gib};
    constexpr uint64_t page = 76265436u;
    const auto select = [&](uint64_t remaining = UINT64_MAX) {
        return gpu_paint_select_metal_budget(t, m, remaining, page);
    };
    const auto b = select();
    require(b.metal_physical_limit_bytes > gib && b.metal_physical_limit_bytes <= 3u * gib &&
        b.budget_bytes > 512u * mib && !b.telemetry.gpu_available_valid &&
        b.telemetry.source == GpuPaintMemorySource::Unavailable, "UMA budget without dedicated VRAM");
    require((b.budget_bytes - page) * 2u + m.used + kMetalUploadReserve <= b.metal_physical_limit_bytes,
        "do not double-credit other owners or spend upload reserve");
    require(b.metal_physical_limit_bytes - m.used <= (t.host_available_bytes - t.host_total_bytes / 16u) / 2u,
        "UMA growth must leave half of normal spare RAM available");
    require(metal_logical_growth(gib, gib - kMetalUploadReserve) == 0 &&
        metal_logical_growth(gib, gib + 1u) == 0, "never underflow a full or retired ledger");
    require(select(0).budget_bytes <= page, "host ledger cannot fund new Metal allocations");
    t.host_available_bytes = t.host_total_bytes;
    require(select().metal_physical_limit_bytes == 3u * gib, "UMA host cap");
    m.allocated = m.working_set;
    require(select().budget_bytes <= page, "working set exhausted");
    m.allocated = UINT64_MAX;
    require(select().budget_bytes <= page, "working set overcommitted");
    m.allocated = 0;
    t.host_available_bytes = 0;
    require(select().budget_bytes <= page, "known zero host memory is pressure");
    t.host_available_valid = false;
    require(select().metal_physical_limit_bytes <= gib, "missing host telemetry");
    t.host_available_valid = true;
    t.host_available_bytes = t.host_total_bytes;
    m.working_set = 0;
    require(select().metal_physical_limit_bytes == gib, "discrete or unknown Metal fallback");
    t.compute_supported = false;
    require(select().budget_bytes == 0, "Metal policy must not enable unsupported compute");
}
#endif
void check_bounded_host_reserve_policy()
{
    using Slic3r::SurfacePaintHostMemoryTelemetry;
    using Slic3r::surface_paint_select_host_memory_budget;
    require(Slic3r::kSurfacePaintHostMemoryBudgetPolicyVersion == 3u,
        "bounded normal host reserve is an explicit policy version change");
    // For <=32GiB the old normal reserve, pressure window, finite cap and
    // missing-telemetry fallback must remain byte-for-byte equivalent.
    size_t unchanged_samples = 0u;
    for (const uint64_t total : {0u * gib, 2u * gib, 4u * gib, 8u * gib, 16u * gib, 32u * gib}) {
        for (const uint64_t hint : {0u * gib, gib, gib + 1u, 3u * gib / 2u, 2u * gib, 4u * gib, total / 2u, total}) {
            for (const uint64_t owned : {uint64_t(0u), uint64_t(32u * mib), total / 4u}) {
                const uint64_t available = total ? std::min(total, hint) : hint;
                const uint64_t normal_reserve = std::max(gib, total / 16u);
                const uint64_t spare = available > normal_reserve ? available - normal_reserve : 0u;
                const uint64_t normal_headroom = (spare / 4u) * 3u + (spare % 4u) * 3u / 4u;
                const uint64_t pressure = std::min(128u * mib, available > gib ? (available - gib) / 4u : 0u);
                const uint64_t expected_headroom = std::max(normal_headroom, pressure);
                const uint64_t expected_reserve = pressure > normal_headroom ? gib : normal_reserve;
                const uint64_t cap = std::min(uint64_t(std::numeric_limits<size_t>::max()) / 4u,
                    total ? total / 2u : gib);
                const uint64_t expected_limit = std::min(owned, cap) +
                    std::min(cap > owned ? cap - owned : 0u, expected_headroom);
                const SurfacePaintHostMemoryTelemetry telemetry{total, hint, true};
                const auto selected = surface_paint_select_host_memory_budget(telemetry, owned);
                require(selected.reserve_bytes == expected_reserve && selected.headroom_bytes == expected_headroom &&
                    selected.cap_bytes == cap && selected.limit_bytes == expected_limit,
                    "all <=32GiB normal, pressure and owner-credit results must preserve the previous contract");
                auto unknown = telemetry; unknown.available_valid = false;
                const auto fallback = surface_paint_select_host_memory_budget(unknown, owned);
                require(fallback.limit_bytes == std::min(cap, total ? total / 8u : gib),
                    "unknown host availability must preserve the old finite fallback at every small-machine sample");
                ++unchanged_samples;
            }
        }
    }
    constexpr uint64_t recorded_total = 50544685056ull, recorded_available = 7090438144ull;
    const auto large = surface_paint_select_host_memory_budget({recorded_total, recorded_available, true}, 248624u);
    require(large.reserve_bytes == 2u * gib && large.headroom_bytes == 3707215872ull &&
        large.limit_bytes == 3707464496ull && large.cap_bytes == recorded_total / 2u,
        "large-machine normal reserve must cap at2GiB without enlarging the75-percent grant or physical cap");
    for (const uint64_t total : {32u * gib + 1u, 48u * gib, 64u * gib, 128u * gib, UINT64_MAX}) {
        const auto selected = surface_paint_select_host_memory_budget({total, total, true}, 0u);
        require(selected.reserve_bytes == 2u * gib && selected.limit_bytes <= selected.cap_bytes &&
            selected.cap_bytes <= uint64_t(std::numeric_limits<size_t>::max()) / 4u,
            "larger and overflowing physical-memory hints must retain the bounded reserve and address cap");
    }
    uint64_t previous = 0u;
    for (uint64_t available = 0u; available <= 5u * gib; available += 16u * mib) {
        const auto selected = surface_paint_select_host_memory_budget({recorded_total, available, true}, 0u);
        require(selected.headroom_bytes >= previous && selected.limit_bytes <= selected.cap_bytes,
            "headroom must remain monotonic across hard floor, pressure branch and bounded normal reserve");
        if (available <= gib) require(selected.headroom_bytes == 0u,
            "the hard1GiB floor cannot be granted after the normal reserve is bounded");
        if (available < 2u * gib) require(selected.headroom_bytes <= 128u * mib &&
            selected.headroom_bytes <= (available > gib ? (available - gib) / 4u : 0u),
            "pressure behavior must stay capped at128MiB and a quarter above the hard floor");
        previous = selected.headroom_bytes;
    }
    uint64_t available = recorded_available, owned = 248624u;
    auto before = surface_paint_select_host_memory_budget({recorded_total, available, true}, owned);
    for (const uint64_t growth : {uint64_t(1u), uint64_t(4096u), uint64_t(64u * mib), uint64_t(256u * mib)}) {
        available -= growth; owned += growth;
        const auto after = surface_paint_select_host_memory_budget({recorded_total, available, true}, owned);
        require(after.headroom_bytes <= before.headroom_bytes && after.limit_bytes <= before.limit_bytes + growth &&
            after.limit_bytes == owned + after.headroom_bytes && after.limit_bytes <= after.cap_bytes,
            "each live-owner growth lowers free RAM once and cannot accumulate extra refresh credit");
        before = after;
    }
    const auto overflow = surface_paint_select_host_memory_budget({UINT64_MAX, UINT64_MAX, true}, UINT64_MAX);
    require(overflow.limit_bytes == overflow.cap_bytes && overflow.cap_bytes <= UINT64_MAX / 4u,
        "bounded reserve must not alter saturating owned/headroom or addressability behavior");
    std::cout << "BoundedHostReservePolicy unchanged_small_samples=" << unchanged_samples
        << " reserve_capped2GiB=1 same75_percent_headroom=1 physical50_percent_cap=1 hard1GiB_floor=1"
        << " pressure128MiB_unchanged=1 unknown_finite=1 zero_pressure=1 overflow_bounded=1"
        << " monotone_available=1 owner_growth_once=1 production_policy_calls=1 actual_os_injected=0\n";
}

}
int main() try
{
#ifdef __APPLE__
    check_metal_budget();
#endif
    auto t = device();
    const auto generous = gpu_paint_select_memory_budget(t, gib);
    require(generous.selected && generous.budget_bytes == 5u * gib + gib / 2u,
        "device headroom must replace both old fixed budget tiers");
    require(generous.budget_bytes <= generous.gpu_limit_bytes &&
        generous.budget_bytes <= generous.host_limit_bytes, "intersect both memory limits");
    const auto original = generous; // An in-flight snapshot has no live telemetry dependency.
    t.gpu_available_bytes = 512u * mib;
    const auto pressured = gpu_paint_select_memory_budget(t, gib, generous.budget_bytes);
    require(pressured.budget_bytes < generous.budget_bytes && original.budget_bytes == generous.budget_bytes,
        "lower only the next epoch budget; do not mutate accepted work");

    t = device(); t.gpu_total_bytes = 2u * gib; t.gpu_available_bytes = gib;
    require(gpu_paint_select_memory_budget(t, 256u * mib).budget_bytes <= gib,
        "small VRAM device must not inherit a large mesh-independent floor");
    t.gpu_available_bytes = 0;
    require(gpu_paint_select_memory_budget(t, 0).budget_bytes == 0,
        "zero available GPU memory is pressure, not missing telemetry");
    require(gpu_paint_select_memory_budget(t, 256u * mib).budget_bytes <= 256u * mib,
        "retained owner is not additional allocation headroom");

    t = device(); t.host_available_bytes = 0;
    require(gpu_paint_select_memory_budget(t, 0).budget_bytes == 0,
        "zero host headroom must constrain even a large dedicated GPU");
    t.host_available_valid = false;
    require(gpu_paint_select_memory_budget(t, 0).budget_bytes <= kGpuPaintMemoryFallbackBudgetBytes,
        "missing host telemetry must stay conservative");
    t = device(); t.source = GpuPaintMemorySource::Unavailable;
    require(gpu_paint_select_memory_budget(t, 0).budget_bytes == kGpuPaintMemoryFallbackBudgetBytes,
        "RAM size alone cannot establish unknown VRAM capacity");
    t.host_total_bytes = 4u * gib; t.host_available_bytes = 2u * gib;
    require(gpu_paint_select_memory_budget(t, 0).budget_bytes == 256u * mib,
        "unknown device fallback must scale down on small systems");

    t = device(); t.source = GpuPaintMemorySource::Ati; t.gpu_total_bytes = 0;
    t.host_total_bytes = 16u * gib; t.host_available_bytes = 8u * gib;
    const auto shared = gpu_paint_select_memory_budget(t, 0);
    require(shared.budget_bytes <= 2u * gib && shared.budget_bytes <= shared.host_limit_bytes,
        "device and host hints cannot be added as independent UMA pools");
    t = device(); t.gpu_available_bytes = t.gpu_total_bytes + 1u;
    require(gpu_paint_select_memory_budget(t, 0).budget_bytes <= kGpuPaintMemoryFallbackBudgetBytes,
        "inconsistent driver telemetry cannot enlarge the budget");
    // Imported 8.46M-facet scene, second brush: the old one-quarter policy
    // admitted only 224 MiB, below the measured 384 MiB minimum image.
    t = device(); t.source = GpuPaintMemorySource::Ati;
    t.gpu_total_bytes = 0;
    t.gpu_available_bytes = 21828597760ull;
    t.host_total_bytes = 50544685056ull;
    t.host_available_bytes = 3817848832ull;
    const auto imported_brush = gpu_paint_select_memory_budget(t, 82440184ull);
    require(imported_brush.budget_bytes >= 402413740ull &&
        imported_brush.budget_bytes <= imported_brush.host_limit_bytes &&
        imported_brush.host_limit_bytes - imported_brush.owned_bytes <=
            (t.host_available_bytes - t.host_total_bytes / 16u) * 3u / 4u,
        "imported brush must fit its minimum image while preserving system reserve");
    t = device(); t.compute_supported = false;
    require(gpu_paint_select_memory_budget(t, gib).budget_bytes == 0,
        "memory policy cannot bypass the compute capability gate");

    t = device();
    const auto limit = gpu_paint_select_memory_budget(t, 0).budget_bytes;
    require(gpu_paint_select_memory_budget(t, 0, limit - 16u * mib).budget_bytes == limit - 16u * mib,
        "small upward fluctuations should retain the previous policy");
    require(gpu_paint_select_memory_budget(t, 0, limit + 16u * mib).budget_bytes == limit,
        "hysteresis must not hide downward pressure");
    require(gpu_paint_memory_add(UINT64_MAX, 1) == UINT64_MAX,
        "retained byte accounting must saturate rather than wrap");
    // pid=35704, volume=140: one exact compatibility plan needs 6,140,058,165
    // bytes. Store and history have already reduced the OS free-RAM reading.
    constexpr uint64_t total = 50544685056ull, available = 8496496640ull;
    const auto compatibility = gpu_paint_compatibility_headroom(total, available, true, total / 8u, gib);
    require(compatibility.budget_bytes >= 6140058165ull,
        "remaining headroom must admit the measured plan without subtracting the global quota twice");
    require(compatibility.budget_bytes <= total / 8u &&
        compatibility.budget_bytes + compatibility.reserve_bytes <= available &&
        compatibility.reserve_bytes >= available / 4u,
        "compatibility must retain system headroom and obey the independent process quota");
    require(gpu_paint_compatibility_headroom(total, 0, true, total / 8u, gib).budget_bytes == 0,
        "zero available memory cannot grant a fallback minimum");
    require(gpu_paint_compatibility_headroom(total, compatibility.reserve_bytes / 4u,
        true, total / 8u, gib).budget_bytes == 0, "pressure must reduce even the requested byte budget");
    require(gpu_paint_compatibility_headroom(total, available, false, total / 8u, gib).budget_bytes == gib,
        "unknown availability retains the finite caller fallback");
    require(gpu_paint_compatibility_headroom(total, available, true, mib, gib).budget_bytes == mib,
        "an independently smaller process quota remains binding");
    require(gpu_paint_compatibility_headroom(2u * gib, UINT64_MAX, true, gib, gib).budget_bytes == gib,
        "inconsistent availability must be clamped to physical RAM");
    const auto huge = gpu_paint_compatibility_headroom(UINT64_MAX, UINT64_MAX, true, UINT64_MAX, gib);
    require(huge.budget_bytes == UINT64_MAX - huge.reserve_bytes,
        "headroom arithmetic cannot wrap at the address limit");

    // CPU ledger policy is independent of the GPU residency snapshot above.
    using Slic3r::SurfacePaintHostMemoryTelemetry;
    using Slic3r::surface_paint_select_host_memory_budget;
    SurfacePaintHostMemoryTelemetry host{50544685056ull, 8u * gib, true};
    constexpr uint64_t recorded_owned = 6185964808ull; // pid=3840, stroke=18, checkpoint=236
    const auto host_budget = surface_paint_select_host_memory_budget(host, recorded_owned);
    if (sizeof(size_t) >= 8) {
        require(host_budget.limit_bytes > host.total_bytes / 8u,
            "live host headroom must permit growth past the former once-per-process ceiling");
        require(host_budget.limit_bytes > recorded_owned,
            "retained checkpoint/archive/journal bytes must not be subtracted from free RAM twice");
    }
    require(host_budget.limit_bytes <= host_budget.cap_bytes &&
        host_budget.limit_bytes <= recorded_owned + host_budget.headroom_bytes,
        "host admission must respect both the finite cap and live headroom");
    require(host_budget.headroom_bytes <= host.available_bytes - host_budget.reserve_bytes,
        "never grant reserved system RAM");
    const auto empty_host = surface_paint_select_host_memory_budget(host, 0);
    require(empty_host.limit_bytes <= host_budget.limit_bytes,
        "released allocations cannot keep stale owned-byte credit in the next policy");
    // With exact telemetry, growing live allocations reduces OS free memory;
    // each boundary grants only the remaining spare capacity, not another pool.
    host.available_bytes -= gib;
    const auto growing_host = surface_paint_select_host_memory_budget(host, recorded_owned + gib);
    require(growing_host.headroom_bytes < host_budget.headroom_bytes &&
        growing_host.limit_bytes <= host_budget.limit_bytes + gib,
        "checkpoint growth must not multiply credit across repeated refreshes");
    host.available_bytes = 0;
    const auto no_room = surface_paint_select_host_memory_budget(host, recorded_owned);
    require(no_room.headroom_bytes == 0 && no_room.limit_bytes <= recorded_owned,
        "known zero RAM is pressure; do not manufacture a minimum grant");
    host.available_bytes = gib;
    require(surface_paint_select_host_memory_budget(host, 0).limit_bytes == 0,
        "the hard one-GiB reserve cannot be granted to an empty paint ledger");
    host.available_bytes = 1493688320ull; // Re-entry stroke 6: below total/16 reserve.
    const auto reentry = surface_paint_select_host_memory_budget(host, 2737686408ull);
    if (sizeof(size_t) >= 8) {
        require(reentry.limit_bytes > reentry.owned_bytes + 4096u * 80u + 32u &&
            reentry.headroom_bytes <= 128u * mib &&
            reentry.headroom_bytes <= (host.available_bytes - gib) / 4u &&
            reentry.limit_bytes <= reentry.cap_bytes,
            "re-entry cache miss needs a bounded grant without consuming the hard reserve");
    }
    // No zero-headroom cliff at the old nominal reserve boundary.
    uint64_t last_grant = 0u;
    for (uint64_t available = host.total_bytes / 16u - mib;
         available <= host.total_bytes / 16u + mib; available += mib / 4u) {
        host.available_bytes = available;
        const auto boundary = surface_paint_select_host_memory_budget(host, 0u);
        require(boundary.headroom_bytes >= last_grant &&
            boundary.headroom_bytes <= available - gib,
            "pressure headroom must be monotonic across the nominal reserve");
        last_grant = boundary.headroom_bytes;
    }
    host.available_valid = false;
    const auto unknown_free = surface_paint_select_host_memory_budget(host, recorded_owned);
    require(unknown_free.limit_bytes <= host.total_bytes / 8u &&
        unknown_free.limit_bytes <= unknown_free.cap_bytes,
        "missing live telemetry must retain a finite fallback");
    require(surface_paint_select_host_memory_budget({}, 0).limit_bytes <= gib,
        "unknown platform is never unlimited");
    host = {2u * gib, 2u * gib, true};
    require(surface_paint_select_host_memory_budget(host, 0).limit_bytes < gib,
        "small systems must not inherit a fixed one-GiB allocation floor");
    host = {64u * gib, UINT64_MAX, true};
    const auto excessive_available = surface_paint_select_host_memory_budget(host, 0);
    host.available_bytes = host.total_bytes;
    require(excessive_available.limit_bytes == surface_paint_select_host_memory_budget(host, 0).limit_bytes,
        "inconsistent available-RAM hints cannot exceed physical RAM");
    host = {UINT64_MAX, UINT64_MAX, true};
    const auto overflow_host = surface_paint_select_host_memory_budget(host, UINT64_MAX);
    require(overflow_host.limit_bytes == overflow_host.cap_bytes &&
        overflow_host.cap_bytes <= uint64_t(std::numeric_limits<size_t>::max()) / 4u,
        "owned plus headroom must not wrap or exceed addressability");
    // A refused checkpoint waits without minting a reservation or spinning.
    using Pressure = GpuPaintHostPressureRecovery;
    using Action = GpuPaintHostPressureAction;
    Pressure recovery;
    require(recovery.begin(0u, 16u * mib), "first refusal starts a bounded wait even at clock zero");
    require(!recovery.probe_due(Pressure::probe_interval_us - 1u) &&
        recovery.poll(Pressure::probe_interval_us - 1u, 0u, gib) == Action::Wait,
        "spare RAM must not bypass the retry interval");
    require(recovery.poll(Pressure::probe_interval_us, gib, gib) == Action::Wait && recovery.retries == 0u,
        "zero headroom cannot retry or consume an attempt");
    require(recovery.poll(2u * Pressure::probe_interval_us, gib + 1u, gib) == Action::Wait,
        "used greater than limit must not underflow into available memory");
    require(recovery.poll(3u * Pressure::probe_interval_us, gib, gib + 16u * mib) == Action::Retry &&
        recovery.retries == 1u && !recovery.waiting && recovery.waited_us == 3u * Pressure::probe_interval_us,
        "recovered exact headroom resumes once and records the wait");
    require(recovery.poll(4u * Pressure::probe_interval_us, 0u, gib) == Action::Wait,
        "a resumed task must not generate another retry without a new refusal");
    require(recovery.begin(4u * Pressure::probe_interval_us, 32u * mib) &&
        recovery.started_us == 0u && recovery.required_bytes == 32u * mib,
        "a later refusal increases the estimate but never resets the original deadline");
    require(recovery.poll(5u * Pressure::probe_interval_us, gib, gib + 16u * mib) == Action::Wait,
        "larger failed work must wait for its updated headroom estimate");
    require(recovery.poll(Pressure::timeout_us, 0u, UINT64_MAX) == Action::Exhausted,
        "even recovered memory cannot extend the bounded recovery deadline");
    require(recovery.total_wait_us(Pressure::timeout_us) == Pressure::timeout_us - Pressure::probe_interval_us,
        "timeout diagnostics include the final wait but exclude the intervening attempt");

    Pressure attempts;
    uint64_t attempt_time = 10u;
    for (uint32_t i = 0u; i < Pressure::max_retries; ++i) {
        require(attempts.begin(attempt_time, mib), "retry allowance consumed too early");
        attempt_time += Pressure::probe_interval_us;
        require(attempts.poll(attempt_time, 0u, mib) == Action::Retry,
            "available headroom must allow each bounded retry");
    }
    require(!attempts.begin(attempt_time, mib), "permanent allocation failure cannot loop forever");
    Pressure address_limit;
    require(address_limit.begin(UINT64_MAX - 1u, UINT64_MAX) && address_limit.next_probe_us == UINT64_MAX &&
        address_limit.poll(UINT64_MAX, 1u, UINT64_MAX) == Action::Wait,
        "probe clocks and required-byte subtraction must not wrap");
    // Re-entry after the three-height preparation (pid=24408, strokes 4/9).
    // These OS/ledger readings previously refused every idle preparation.
    using Admission = GpuPaintPagePreparationAdmission;
    Slic3r::SurfacePaintHostMemoryTelemetry preparation_host{50544685056ull, 12666818560ull, true};
    Slic3r::SurfacePaintHostMemoryStats ledger;
    ledger.used_bytes = 2776662632ull; ledger.limit_bytes = 9907494440ull;
    const auto preparation = gpu_paint_page_preparation_budget(preparation_host, ledger, 109'817'168u, 24u);
    require(preparation.admitted && preparation.reason == Admission::Ready && !preparation.retryable() &&
        preparation.ceiling_bytes == 4u * gib && preparation.plan_bytes == 768u * mib &&
        preparation.total_bytes <= 4u * gib,
        "first re-entry workload should fit without raising the four-GiB task limit");
    require(preparation.total_bytes == preparation.store_bytes + preparation.plan_bytes &&
        preparation.total_bytes >= preparation.projection_bytes &&
        preparation.system_reserve_bytes == 3159042816ull && preparation.interaction_reserve_bytes >= gib &&
        preparation.total_bytes + preparation.system_reserve_bytes + preparation.interaction_reserve_bytes <=
            preparation_host.available_bytes,
        "sequential projection scratch must not be added to the plan's included workspace and output copies");

    require(gpu_paint_page_preparation_store_retention_limit(0u) == 256u * mib &&
        gpu_paint_page_preparation_store_retention_limit(48u * gib) == 768u * mib &&
        gpu_paint_page_preparation_store_retention_limit(128u * gib) == gib,
        "optional retained Store capacity must use bounded RAM/64 with a conservative missing-RAM fallback");
    auto optional_preparation = preparation;
    require(!gpu_paint_page_preparation_limit_retained_store(optional_preparation,
            gpu_paint_page_preparation_store_retention_limit(preparation_host.total_bytes)) &&
        !optional_preparation.admitted && !optional_preparation.retryable() &&
        optional_preparation.reason == Admission::OptionalRetentionLimit &&
        preparation.admitted && preparation.reason == Admission::Ready,
        "a large optional CPU shadow must stop without changing the mandatory consumer budget or retrying for RAM");
    optional_preparation = preparation;
    require(gpu_paint_page_preparation_limit_retained_store(optional_preparation, preparation.store_bytes) &&
        optional_preparation.admitted,
        "an exact retained Store capacity at the optional limit remains admissible");
    optional_preparation = preparation;
    require(!gpu_paint_page_preparation_limit_retained_store(optional_preparation, preparation.store_bytes - 1u) &&
        optional_preparation.reason == Admission::OptionalRetentionLimit && !optional_preparation.retryable(),
        "one byte above the optional retained limit cannot bypass admission");
    optional_preparation = preparation;
    require(!gpu_paint_page_preparation_limit_retained_store(optional_preparation, 0u) &&
        !optional_preparation.admitted && optional_preparation.optional_store_retention_limit_bytes == 0u,
        "a zero retained Store limit explicitly disables optional preparation");
    auto small_optional = gpu_paint_page_preparation_budget(preparation_host, ledger, 4'000'000u, 24u);
    require(small_optional.admitted && small_optional.total_bytes > 256u * mib &&
        gpu_paint_page_preparation_limit_retained_store(small_optional, 256u * mib) &&
        small_optional.admitted,
        "the optional retention limit must bound the retained Store instead of incorrectly rejecting its transient plan peak");
    optional_preparation = preparation;
    require(gpu_paint_page_preparation_limit_retained_store(optional_preparation, 4u * gib) &&
        optional_preparation.admitted && optional_preparation.total_bytes <= 4u * gib,
        "restoring the prior optional retention ceiling cannot enlarge the existing producer peak limit");

    preparation_host.available_bytes = 8705441792ull;
    ledger.used_bytes = 4116003232ull; ledger.limit_bytes = 8275802464ull;
    const auto late_preparation = gpu_paint_page_preparation_budget(preparation_host, ledger, 125'377'252u, 24u);
    require(late_preparation.admitted && late_preparation.total_bytes <= 4u * gib &&
        late_preparation.ceiling_bytes == ledger.limit_bytes - ledger.used_bytes &&
        late_preparation.plan_bytes >= 558511032ull &&
        late_preparation.total_bytes + late_preparation.system_reserve_bytes + late_preparation.interaction_reserve_bytes <=
            preparation_host.available_bytes,
        "latest measured re-entry must admit its serial requirement while respecting the smaller ledger headroom");
    require(late_preparation.total_bytes == late_preparation.store_bytes + late_preparation.plan_bytes &&
        late_preparation.projection_bytes + late_preparation.plan_bytes + 256u * mib > 4u * gib,
        "adding the already-budgeted batch workspace again would incorrectly reject this measured scene");
    // Tight admission may be dominated by projection scratch; both phases
    // must still fit, even when the plan cannot use its preferred 768 MiB.
    auto tight_ledger = ledger;
    tight_ledger.limit_bytes = tight_ledger.used_bytes + late_preparation.minimum_bytes;
    const auto tight_preparation = gpu_paint_page_preparation_budget(preparation_host, tight_ledger, 125'377'252u, 24u);
    require(tight_preparation.admitted && tight_preparation.total_bytes == tight_preparation.projection_bytes &&
        tight_preparation.store_bytes + tight_preparation.plan_bytes <= tight_preparation.total_bytes,
        "minimum admissible capacity must cover the larger phase instead of summing both phases");

    preparation_host.available_valid = false;
    const auto unknown_preparation = gpu_paint_page_preparation_budget(preparation_host, ledger, 100u, 24u);
    require(!unknown_preparation.admitted && unknown_preparation.reason == Admission::MemoryUnavailable &&
        unknown_preparation.retryable(), "missing telemetry must wait without authorizing speculative allocations");
    preparation_host.available_valid = true; preparation_host.available_bytes = gib;
    const auto pressured_preparation = gpu_paint_page_preparation_budget(preparation_host, ledger, 100u, 24u);
    require(!pressured_preparation.admitted && pressured_preparation.reason == Admission::PhysicalHeadroom &&
        pressured_preparation.retryable(), "temporary physical pressure must retain only a retryable request");
    preparation_host.available_bytes = 16u * gib;
    tight_ledger.limit_bytes = tight_ledger.used_bytes;
    const auto full_ledger = gpu_paint_page_preparation_budget(preparation_host, tight_ledger, 100u, 24u);
    require(!full_ledger.admitted && full_ledger.reason == Admission::HostLedger && full_ledger.retryable(),
        "an exhausted host ledger must wait instead of minting speculative headroom");
    --tight_ledger.limit_bytes;
    const auto overdrawn_ledger = gpu_paint_page_preparation_budget(preparation_host, tight_ledger, 100u, 24u);
    require(!overdrawn_ledger.admitted && overdrawn_ledger.ledger_available_bytes == 0u &&
        overdrawn_ledger.reason == Admission::HostLedger && overdrawn_ledger.retryable(),
        "used bytes above the current ledger limit must not underflow into an allocation grant");
    const auto oversized_preparation = gpu_paint_page_preparation_budget(preparation_host, ledger, 200'000'000u, 24u);
    require(!oversized_preparation.admitted && oversized_preparation.reason == Admission::TaskLimit &&
        !oversized_preparation.retryable(), "more free RAM cannot repair a task beyond the fixed four-GiB limit");
    const auto overflow_preparation = gpu_paint_page_preparation_budget(preparation_host, ledger, UINT64_MAX, 24u);
    require(!overflow_preparation.admitted && overflow_preparation.reason == Admission::InvalidEstimate &&
        !overflow_preparation.retryable(), "an overflowing estimate must stop instead of retrying forever");
    const auto invalid_preparation = gpu_paint_page_preparation_budget(preparation_host, ledger, 100u, 0u);
    require(!invalid_preparation.admitted && invalid_preparation.reason == Admission::InvalidEstimate &&
        !invalid_preparation.retryable(), "invalid node layout is not recoverable memory pressure");

    // Final packed work must not inherit the latest Page's rejected 3 GiB Store.
    const SurfacePaintHostMemoryTelemetry final_host{50544685056ull, 24512892928ull, true};
    Slic3r::SurfacePaintHostMemoryStats final_ledger;
    final_ledger.used_bytes = 455046610ull; final_ledger.limit_bytes = 16470434194ull;
    auto final_store = gpu_paint_page_preparation_budget(final_host, final_ledger, 116182948u, 24u);
    require(!gpu_paint_page_preparation_limit_retained_store(final_store,
            gpu_paint_page_preparation_store_retention_limit(final_host.total_bytes)),
        "final output cannot enlarge the existing whole-Store retention cap");
    const auto final_output = gpu_paint_page_preparation_final_budget(final_host, final_ledger, 512u * mib, 0u);
    require(final_output.admitted && final_output.store_bytes == 0u &&
        final_output.projection_bytes == 24u * mib && final_output.total_bytes == 536u * mib,
        "bounded final output must admit independently of logical Store size");
    const auto retained_final = gpu_paint_page_preparation_final_budget(final_host, final_ledger, 512u * mib, 320u * mib);
    require(retained_final.admitted && retained_final.total_bytes == 216u * mib &&
        retained_final.final_output_already_charged_bytes == 320u * mib &&
        gpu_paint_page_preparation_final_budget(final_host, final_ledger, 512u * mib, 512u * mib).total_bytes == 24u * mib,
        "live old and leased output is counted once and cannot mint additional capacity");
    auto exact_final_ledger = final_ledger;
    exact_final_ledger.limit_bytes = exact_final_ledger.used_bytes + retained_final.total_bytes;
    require(gpu_paint_page_preparation_final_budget(final_host, exact_final_ledger, 512u * mib, 320u * mib).admitted,
        "exact remaining output and scratch headroom must suffice");
    --exact_final_ledger.limit_bytes;
    require(gpu_paint_page_preparation_final_budget(final_host, exact_final_ledger, 512u * mib, 320u * mib).reason == Admission::HostLedger,
        "one missing ledger byte cannot authorize final output");
    auto exact_final_host = final_host;
    exact_final_host.available_bytes = retained_final.system_reserve_bytes + retained_final.interaction_reserve_bytes + retained_final.total_bytes;
    require(gpu_paint_page_preparation_final_budget(exact_final_host, final_ledger, 512u * mib, 320u * mib).admitted,
        "exact physical headroom must preserve both foreground reserves");
    --exact_final_host.available_bytes;
    require(gpu_paint_page_preparation_final_budget(exact_final_host, final_ledger, 512u * mib, 320u * mib).reason == Admission::PhysicalHeadroom,
        "final output cannot borrow a byte from foreground reserves");
    exact_final_host.available_valid = false;
    const auto overdrawn_final = gpu_paint_page_preparation_final_budget(final_host, final_ledger, 512u * mib, 512u * mib + 1u);
    require(gpu_paint_page_preparation_final_budget(exact_final_host, final_ledger, 512u * mib, 320u * mib).reason == Admission::MemoryUnavailable &&
        !gpu_paint_page_preparation_final_budget(final_host, final_ledger, 0u, 0u).admitted &&
        !gpu_paint_page_preparation_final_budget(final_host, final_ledger, UINT64_MAX, 0u).admitted &&
        !overdrawn_final.admitted && !overdrawn_final.retryable() && overdrawn_final.reason == Admission::OptionalRetentionLimit,
        "unknown telemetry, invalid quotas and live retired leases cannot authorize extra output");
    GpuPaintPagePreparationCadence final_cadence;
    uint64_t final_clock = 100u;
    for (uint32_t i = 0u; i < 5u; ++i) {
        final_cadence.observe(final_clock, GpuPaintPagePreparationInteraction::Input, true);
        require(final_cadence.final_output_deadline_us(final_clock) == final_clock + 1'000'000u,
            "incremental roots must not inherit escalating whole-Store input backoff");
        final_clock += 1'000'000u;
    }
    final_cadence.observe(final_clock, GpuPaintPagePreparationInteraction::History, true);
    require(final_cadence.final_output_delay_us(final_clock) == 4'000'000u &&
        final_cadence.final_output_delay_us(final_clock + GpuPaintPagePreparationCadence::stable_us) == 1'000'000u,
        "short final-output history quiet must expire independently of legacy Store backoff");
    const uint64_t interrupted_final = final_clock + 2'000'000u;
    require(final_cadence.final_output_deadline_us(final_clock, interrupted_final) == interrupted_final &&
        final_cadence.final_output_deadline_us(interrupted_final + 1u, interrupted_final) == interrupted_final + 1u &&
        final_cadence.final_output_deadline_us(UINT64_MAX - 1u) == UINT64_MAX,
        "cold resume preserves the remaining final-output deadline without overflow or repeated delay");

    // A waiting request forecasts launch capacity without publishing a new
    // process limit. Old pressure limits must neither starve recovery nor be
    // treated as authority for allocations before the real launch refresh.
    const SurfacePaintHostMemoryTelemetry recovered_memory{50544685056ull, 12666818560ull, true};
    Slic3r::SurfacePaintHostMemoryStats probe_ledger;
    probe_ledger.used_bytes = 2776662632ull;
    probe_ledger.limit_bytes = probe_ledger.used_bytes;
    const auto recovered_probe = gpu_paint_page_preparation_probe(recovered_memory, probe_ledger, 109'817'168u, 24u);
    std::cout << "ReadOnlyProbePolicyActual sample=recovered projected_limit_bytes=" << recovered_probe.projected_ledger_limit_bytes
        << " observed_limit_bytes=" << recovered_probe.observed_ledger_limit_bytes
        << " ledger_limit_after_bytes=" << probe_ledger.limit_bytes << " admitted=" << recovered_probe.budget.admitted << '\n';
    require(recovered_probe.budget.admitted && recovered_probe.budget.total_bytes <= 4u * gib &&
        recovered_probe.observed_ledger_limit_bytes == probe_ledger.used_bytes &&
        recovered_probe.projected_ledger_limit_bytes == 10666163816ull &&
        probe_ledger.limit_bytes == probe_ledger.used_bytes,
        "recovered RAM should make the read-only probe ready without changing the observed ledger");
    require(!gpu_paint_page_preparation_budget(recovered_memory, probe_ledger, 109'817'168u, 24u).admitted,
        "a projected probe grant must not authorize a worker against an unrefreshed real ledger");
    auto launch_ledger = probe_ledger;
    launch_ledger.limit_bytes = recovered_probe.projected_ledger_limit_bytes;
    require(gpu_paint_page_preparation_budget(recovered_memory, launch_ledger, 109'817'168u, 24u).admitted,
        "a still-valid real launch limit should admit the prepared request after the refresh");
    launch_ledger.used_bytes = launch_ledger.limit_bytes - 64u * mib;
    const auto raced_launch = gpu_paint_page_preparation_budget(recovered_memory, launch_ledger, 109'817'168u, 24u);
    require(!raced_launch.admitted && raced_launch.reason == Admission::HostLedger && raced_launch.retryable(),
        "another worker consuming the launch headroom must defeat an earlier successful probe");

    // pid=30876, stroke 5: pressure arrives after Legacy display allocation.
    // Its idle probe must not repeatedly lower the shared limit while another
    // owner may still be allocating under that earlier foreground boundary.
    const SurfacePaintHostMemoryTelemetry display_pressure{50544685056ull, 5070041088ull, true};
    probe_ledger.used_bytes = 2780976571ull;
    probe_ledger.limit_bytes = 9118291154ull;
    const auto pressure_probe = gpu_paint_page_preparation_probe(display_pressure, probe_ledger, 109'946'860u, 24u);
    std::cout << "ReadOnlyProbePolicyActual sample=pressure projected_limit_bytes=" << pressure_probe.projected_ledger_limit_bytes
        << " observed_limit_bytes=" << pressure_probe.observed_ledger_limit_bytes
        << " ledger_limit_after_bytes=" << probe_ledger.limit_bytes << " admitted=" << pressure_probe.budget.admitted
        << " retryable=" << pressure_probe.budget.retryable() << '\n';
    require(!pressure_probe.budget.admitted && pressure_probe.budget.retryable() &&
        pressure_probe.projected_ledger_limit_bytes == 4972894651ull &&
        pressure_probe.observed_ledger_limit_bytes == 9118291154ull && probe_ledger.limit_bytes == 9118291154ull,
        "pressure probes must leave the higher shared limit intact while retaining only a waiting request");
    const auto pressured_launch = gpu_paint_page_preparation_budget(display_pressure, probe_ledger, 109'817'168u, 24u);
    require(!pressured_launch.admitted && pressured_launch.reason == Admission::PhysicalHeadroom &&
        pressured_launch.retryable(), "launch must also recheck live physical memory after a successful earlier probe");
    auto unknown_probe_memory = recovered_memory;
    unknown_probe_memory.available_valid = false;
    const auto unknown_probe = gpu_paint_page_preparation_probe(unknown_probe_memory, probe_ledger, 109'817'168u, 24u);
    require(!unknown_probe.budget.admitted && unknown_probe.budget.reason == Admission::MemoryUnavailable &&
        unknown_probe.budget.retryable() && probe_ledger.limit_bytes == 9118291154ull,
        "an unknown free-memory reading cannot turn a finite host fallback into speculative admission");
    probe_ledger.used_bytes = recovered_memory.total_bytes / 2u - 64u * mib;
    probe_ledger.limit_bytes = UINT64_MAX;
    const auto occupied_probe = gpu_paint_page_preparation_probe(recovered_memory, probe_ledger, 109'817'168u, 24u);
    require(!occupied_probe.budget.admitted && occupied_probe.budget.reason == Admission::HostLedger &&
        occupied_probe.budget.retryable() && occupied_probe.projected_ledger_limit_bytes <= recovered_memory.total_bytes / 2u,
        "other retained owners and the process cap must constrain a probe even if its old limit was unlimited");

    // The projected Store is already charged at the second-stage boundary.
    // Optional work yields when another owner consumes the remaining runway.
    SurfacePaintHostMemoryTelemetry stage_memory{64u * gib, 6u * gib, true};
    Slic3r::SurfacePaintHostMemoryStats stage_ledger;
    stage_ledger.limit_bytes = 8u * gib;
    stage_ledger.used_bytes = stage_ledger.limit_bytes - 512u * mib;
    const auto plan_headroom = gpu_paint_page_preparation_stage_headroom(stage_memory, stage_ledger, 512u * mib);
    require(plan_headroom.admitted && plan_headroom.next_stage_bytes == 512u * mib &&
        plan_headroom.ledger_available_bytes == 512u * mib,
        "second-stage admission must charge only the plan after the Store has entered the ledger");
    require(!gpu_paint_page_preparation_stage_headroom(stage_memory, stage_ledger, 768u * mib).admitted,
        "the earlier task admission cannot authorize a plan after another owner consumes its ledger runway");
    --stage_memory.available_bytes;
    require(gpu_paint_page_preparation_stage_headroom(stage_memory, stage_ledger, 0u).admitted,
        "an exact Ready value must remain reusable while foreground and system reserves still fit");
    stage_memory.available_bytes = 5u * gib;
    const auto ready_pressure = gpu_paint_page_preparation_stage_headroom(stage_memory, stage_ledger, 0u);
    require(!ready_pressure.admitted && ready_pressure.reason == Admission::PhysicalHeadroom &&
        ready_pressure.system_reserve_bytes == 4u * gib && ready_pressure.interaction_reserve_bytes == gib,
        "Ready speculation must yield before it consumes the separate foreground edit reserve");
    stage_memory.available_valid = false;
    require(gpu_paint_page_preparation_stage_headroom(stage_memory, stage_ledger, 512u * mib).reason ==
        Admission::MemoryUnavailable, "unknown telemetry cannot authorize a new speculative plan stage");
    stage_memory.available_valid = true;
    stage_memory.available_bytes = 16u * gib;
    stage_ledger.used_bytes = stage_ledger.limit_bytes + 1u;
    const auto ready_ledger_pressure = gpu_paint_page_preparation_stage_headroom(stage_memory, stage_ledger, 0u);
    require(!ready_ledger_pressure.admitted && ready_ledger_pressure.reason == Admission::HostLedger &&
        ready_ledger_pressure.ledger_available_bytes == 0u,
        "a Ready projection may not retain optional memory beyond the real host limit");

    // Bounded fragments can progress even when a complete CPU duplicate cannot.
    SurfacePaintHostMemoryTelemetry fragment_memory{64u * gib, 5u * gib + 88u * mib, true};
    Slic3r::SurfacePaintHostMemoryStats fragment_ledger;
    fragment_ledger.limit_bytes = gib;
    fragment_ledger.used_bytes = gib - 88u * mib;
    const auto fragments = gpu_paint_page_preparation_fragment_budget(fragment_memory, fragment_ledger);
    require(fragments.admitted && fragments.projection_bytes == 24u * mib &&
        fragments.plan_bytes == 16u * mib && fragments.total_bytes == 88u * mib &&
        fragments.store_bytes == 0u,
        "root-only admission must reserve scratch plus both global caches without a model-sized Store");
    --fragment_memory.available_bytes;
    require(gpu_paint_page_preparation_fragment_budget(fragment_memory, fragment_ledger).reason ==
        Admission::PhysicalHeadroom, "fragment preparation must preserve the foreground physical reserve");
    ++fragment_memory.available_bytes;
    ++fragment_ledger.used_bytes;
    require(gpu_paint_page_preparation_fragment_budget(fragment_memory, fragment_ledger).reason ==
        Admission::HostLedger, "fragment preparation may not spend beyond the real ledger");
    fragment_memory.available_valid = false;
    require(gpu_paint_page_preparation_fragment_budget(fragment_memory, fragment_ledger).reason ==
        Admission::MemoryUnavailable, "root-only work still requires trustworthy memory telemetry");

    GpuPaintPagePreparationResourceQuiet resource_quiet;
    require(!resource_quiet.observe(0u, gib, false) &&
        !resource_quiet.observe(999999u, gib, false) && resource_quiet.observe(1000000u, gib, false),
        "an already idle resource scope must keep the existing one-second preparation delay");
    require(!resource_quiet.observe(2000000u, gib, true) &&
        !resource_quiet.observe(2999999u, gib, false) && resource_quiet.observe(3000000u, gib, false),
        "an in-flight producer must extend quiet admission until its resources have settled");
    const uint64_t tolerance = GpuPaintPagePreparationResourceQuiet::growth_tolerance_bytes;
    require(resource_quiet.observe(4000000u, gib + tolerance, false) &&
        !resource_quiet.observe(4000001u, gib + tolerance + 1u, false) &&
        !resource_quiet.observe(4999999u, gib + tolerance + 1u, false) &&
        resource_quiet.observe(5000001u, gib + tolerance + 1u, false),
        "small ledger increases must accumulate, and meaningful growth must restart the quiet interval");
    require(resource_quiet.observe(6000000u, gib / 2u, false),
        "resource retirement and retained-but-idle owners must not restart the quiet interval");
    require(!resource_quiet.observe(5000000u, gib / 2u, false) &&
        resource_quiet.observe(6000000u, gib / 2u, false),
        "a backwards clock observation must require a fresh quiet interval");
    GpuPaintPagePreparationResourceQuiet saturated_quiet;
    require(!saturated_quiet.observe(UINT64_MAX - 1u, 0u, false) &&
        saturated_quiet.not_before_us == UINT64_MAX && saturated_quiet.observe(UINT64_MAX, 0u, false),
        "the resource quiet deadline must saturate instead of wrapping into immediate admission");

    using Interaction = GpuPaintPagePreparationInteraction;
    GpuPaintPagePreparationCadence cadence;
    require(cadence.delay_us(0u) == 1'000'000u && cadence.deadline_us(0u) == 1'000'000u,
        "a fresh stable Page must retain eager optional preparation");
    cadence.observe(0u, Interaction::Input, true);
    require(cadence.delay_us(0u) == 4'000'000u,
        "interrupting a running full projection must postpone its optional replacement");
    cadence.observe(100u, Interaction::Input, false);
    require(cadence.interactions == 2u && cadence.delay_us(100u) == 4'000'000u,
        "queued-input and new-stroke notifications for one gesture must count once");
    cadence.observe(2'000'000u, Interaction::Input, false);
    require(cadence.delay_us(2'000'000u) == 8'000'000u,
        "a following short stroke must adapt even if the previous request never captured Page owners");
    const uint64_t interrupted_input_deadline = cadence.deadline_us(2'000'000u);
    require(interrupted_input_deadline == 10'000'000u &&
        cadence.deadline_us(6'000'000u, interrupted_input_deadline) == 10'000'000u &&
        cadence.deadline_us(8'000'000u, interrupted_input_deadline) == 10'000'000u,
        "cold storage recovery must retain the original quiet deadline through repeated resumption");
    require(cadence.deadline_us(10'000'000u, interrupted_input_deadline) == 10'000'000u &&
        cadence.deadline_us(12'000'000u, interrupted_input_deadline) == 12'000'000u &&
        cadence.last_interaction_us == 2'000'000u && cadence.interactions == 3u &&
        cadence.selected_quiet_us == 8'000'000u,
        "an elapsed cold recovery deadline must be immediately due without modifying interaction cadence");
    auto input_after_recovery = cadence;
    input_after_recovery.observe(6'000'000u, Interaction::Input, false);
    require(input_after_recovery.deadline_us(6'000'000u) == 18'000'000u,
        "a new gesture after recovery must establish its own quiet deadline");
    cadence.observe(4'000'000u, Interaction::Input, false);
    require(cadence.delay_us(4'000'000u) == 12'000'000u,
        "continuous input must stop increasing the optional delay at a bounded maximum");
    cadence.reset();
    cadence.observe(5'000'000u, Interaction::Input, false);
    require(cadence.delay_us(5'000'000u) == 1'000'000u,
        "a successfully prepared value must reset cadence so cancelling Ready never permanently penalizes input");

    GpuPaintPagePreparationCadence navigation;
    navigation.observe(0u, Interaction::History, false);
    navigation.observe(100u, Interaction::Input, false);
    require(navigation.delay_us(100u) == 30'000'000u,
        "a duplicate notification must not shorten the initial history-navigation quiet interval");
    for (uint64_t i = 1u; i < 10u; ++i) {
        const uint64_t now = i * 3'000'000u;
        navigation.observe(now, Interaction::History, false);
        require(navigation.deadline_us(now) > now + 3'000'000u,
            "a ten-step Undo/Redo burst must coalesce optional requests through the next history input");
    }
    require(navigation.delay_us(27'000'000u) == 30'000'000u &&
        navigation.deadline_us(27'000'000u) == 57'000'000u &&
        navigation.delay_us(57'000'000u) == 1'000'000u,
        "the final history target must prepare after bounded quiet and return to eager preparation after stability");
    const uint64_t interrupted_history_deadline = navigation.deadline_us(27'000'000u);
    require(navigation.deadline_us(30'000'000u, interrupted_history_deadline) == 57'000'000u &&
        navigation.deadline_us(57'000'000u, interrupted_history_deadline) == 57'000'000u &&
        navigation.deadline_us(60'000'000u, interrupted_history_deadline) == 60'000'000u &&
        navigation.last_interaction_us == 27'000'000u &&
        navigation.selected_quiet_us == 30'000'000u,
        "cold recovery must not restart or shorten the final history-navigation quiet interval");
    require(navigation.deadline_us(UINT64_MAX - 500u, UINT64_MAX) == UINT64_MAX &&
        navigation.deadline_us(UINT64_MAX, UINT64_MAX) == UINT64_MAX &&
        navigation.deadline_us(UINT64_MAX, interrupted_history_deadline) == UINT64_MAX,
        "resuming near clock overflow must preserve future deadlines and safely clamp expired ones");
    navigation.observe(57'000'000u, Interaction::Input, false);
    require(navigation.interactions == 1u && navigation.delay_us(57'000'000u) == 1'000'000u,
        "a later isolated input must start a fresh cadence rather than inherit an old navigation burst");
    navigation.observe(1u, Interaction::History, false);
    require(navigation.interactions == 1u && navigation.delay_us(1u) == 30'000'000u,
        "a backwards clock must restart history cadence safely");
    require(navigation.deadline_us(UINT64_MAX - 500u) == UINT64_MAX,
        "adaptive deadlines must saturate rather than admit an optional task immediately at clock overflow");

    // Admission backoff has no deadline: a stationary user may wait for RAM
    // to recover. Each denial schedules at most one bounded future probe.
    GpuPaintPagePreparationMemoryWait preparation_wait;
    require(preparation_wait.due(0u) && preparation_wait.remaining_ms(0u) == 0 &&
        preparation_wait.defer(0u) == 1000 && preparation_wait.should_log(0u, Admission::PhysicalHeadroom),
        "first memory refusal must schedule and report a one-second wait at clock zero");
    require(!preparation_wait.due(999999u) && preparation_wait.remaining_ms(999999u) == 1 &&
        preparation_wait.due(1000000u) && preparation_wait.remaining_ms(1000000u) == 0,
        "an early callback cannot bypass the delay; timer rounding must never request zero milliseconds");
    require(preparation_wait.defer(1000000u) == 2000 && preparation_wait.next_probe_us == 3000000u &&
        !preparation_wait.should_log(1000000u, Admission::PhysicalHeadroom),
        "repeated refusal must back off to two seconds without repeating the same log");
    require(preparation_wait.defer(3000000u) == 4000 && preparation_wait.next_probe_us == 7000000u &&
        !preparation_wait.should_log(3000000u, Admission::PhysicalHeadroom),
        "third refusal must back off to four seconds");
    require(preparation_wait.defer(7000000u) == 5000 && preparation_wait.next_probe_us == 12000000u &&
        preparation_wait.should_log(7000000u, Admission::HostLedger),
        "later refusal must cap at five seconds and immediately log a changed blocker");
    require(preparation_wait.defer(12000000u) == 5000 && preparation_wait.next_probe_us == 17000000u &&
        !preparation_wait.should_log(36999999u, Admission::HostLedger) &&
        preparation_wait.should_log(37000000u, Admission::HostLedger),
        "unchanged waits must remain bounded and log at the thirty-second boundary");
    GpuPaintPagePreparationMemoryWait saturated_wait;
    require(saturated_wait.defer(UINT64_MAX - 500u) == 1000 && saturated_wait.next_probe_us == UINT64_MAX &&
        !saturated_wait.due(UINT64_MAX - 1u) && saturated_wait.remaining_ms(UINT64_MAX - 1u) == 1 &&
        saturated_wait.due(UINT64_MAX), "a probe near the clock limit must saturate instead of wrapping into a busy retry");
    saturated_wait.attempts = UINT32_MAX;
    require(saturated_wait.defer(0u) == 5000 && saturated_wait.attempts == UINT32_MAX &&
        saturated_wait.next_probe_us == 5000000u,
        "a long-lived memory wait must not wrap its attempts and restart aggressive probing");

    // Undo + branching can reuse a commit number. Prove that every lifetime
    // and semantic discriminator independently prevents stale cache adoption.
    int mesh_token = 0, archive_token = 0, receipt_token = 0, owner_token = 0, other_token = 0;
    GpuPaintPagePreparationKey key;
    key.generation = 2; key.project = 3; key.object = 4; key.volume = 5;
    key.snapshot = 6; key.mesh_hash = 7; key.annotation_timestamp = 8;
    key.annotation_target = 1; key.revision = {1, 2, 5, 4};
    key.visible_hash = 9; key.structure_hash = 10; key.logical_nodes = 11; key.roots = 12;
    key.mesh = &mesh_token; key.archive = &archive_token; key.receipt = &receipt_token; key.page_owner = &owner_token;
    const auto changed = [&](auto mutate) {
        auto other = key; mutate(other);
        require(!(key == other) && !(other == key), "stale preparation key was accepted");
    };
    require(key == key, "exact preparation key rejected");
    changed([](auto& k) { ++k.generation; });
    changed([](auto& k) { ++k.project; });
    changed([](auto& k) { ++k.object; });
    changed([](auto& k) { ++k.volume; });
    changed([](auto& k) { --k.snapshot; }); // Undo
    changed([](auto& k) { ++k.snapshot; }); // Redo
    changed([](auto& k) { ++k.mesh_hash; });
    changed([](auto& k) { ++k.annotation_timestamp; });
    changed([](auto& k) { ++k.annotation_target; });
    changed([](auto& k) { ++k.revision.mesh_revision; });
    changed([](auto& k) { ++k.revision.domain_revision; });
    changed([](auto& k) { ++k.revision.commit_revision; });
    changed([](auto& k) { ++k.revision.stroke_id; }); // same commit revision, new branch
    changed([](auto& k) { ++k.visible_hash; });
    changed([](auto& k) { ++k.structure_hash; });
    changed([](auto& k) { ++k.logical_nodes; });
    changed([](auto& k) { ++k.roots; });
    changed([](auto& k) { ++k.default_state; });
    changed([&](auto& k) { k.mesh = &other_token; });
    changed([&](auto& k) { k.archive = &other_token; });
    changed([&](auto& k) { k.receipt = &other_token; });
    changed([&](auto& k) { k.page_owner = &other_token; });
    // A queued successor is still visible while its predecessor's exact
    // committed layer is captured without input. Pending is intentionally not
    // an argument to that layer's AA policy, so both roles share one context.
    require(!gpu_paint_committed_display_aa_enabled(true, true, true,
            8461756u, 0u, false, false, false),
        "queued handoff baseline must retain idle committed AA mode");
    require(gpu_paint_committed_display_aa_enabled(true, true, true,
            8461756u, 13u, false, false, false) &&
        !gpu_paint_committed_display_aa_enabled(true, true, true,
            8461756u, 13u, true, false, false),
        "active brush and inherited baseline must retain their existing AA modes");
    require(gpu_paint_committed_display_aa_enabled(true, true, true,
            8461756u, 0u, false, true, false) &&
        gpu_paint_committed_display_aa_enabled(true, true, true,
            8461756u, 0u, false, false, true) &&
        gpu_paint_committed_display_aa_enabled(true, true, true,
            1999999u, 0u, false, false, false) &&
        !gpu_paint_committed_display_aa_enabled(true, false, true,
            1999999u, 0u, false, false, false),
        "height, wireframe, small meshes and configured-off AA must remain distinct");
    // Label preparation and multiple compact consumers share one scheduling
    // window. Neither a nested capture nor a different caller gets extra bytes.
    GpuPaintDisplayUploadBudget upload_budget;
    const size_t mib = size_t(1u) << 20u;
    require(upload_budget.allowance(100u, 100u * mib) == 4u * mib,
        "display uploads must bound each individual transfer");
    upload_budget.account(4u * mib, 100u, 600u);
    require(upload_budget.allowance(700u, 3u * mib) == 3u * mib,
        "labels and compact roots may share remaining window bytes");
    upload_budget.account(3u * mib, 700u, 800u);
    require(upload_budget.allowance(900u, 100u * mib) == mib,
        "nested preparation must observe bytes already spent by its caller");
    upload_budget.account(mib, 900u, 1000u);
    require(upload_budget.allowance(1500u, mib) == 0u &&
        upload_budget.allowance(16100u, 100u * mib) == 4u * mib,
        "exhausted preparation resumes only in the next scheduling window");
    upload_budget.account(0u, 16100u, 200000u);
    require(upload_budget.allowance(200001u, mib) == 0u &&
        upload_budget.allowance(216000u, mib) == mib,
        "a slow allocation must yield before starting another transfer");
    using CompactAllocationStatus = GpuPaintCompactDisplayAllocationStatus;
    const auto exact_compact = gpu_paint_compact_display_allocation_plan(
        1025u, 1u, 1u << 20u, 0u, 16472u, 16408u);
    require(exact_compact.admitted() && exact_compact.word_count == 4100u &&
        exact_compact.mixed_root_count == 1u && exact_compact.payload_bytes == 16408u &&
        exact_compact.host_peak_bytes == 16472u &&
        gpu_paint_compact_display_growth_capacity(4096u, 4100u, 1u << 20u, 4u,
            16416u, 16472u, 8u, 16408u) == 0u,
        "verified exact reservation must fit without the old + new growth peak");
    require(gpu_paint_compact_display_allocation_plan(1025u, 1u, 1u << 20u,
        0u, 16471u, 16408u).status == CompactAllocationStatus::HostLimit &&
        gpu_paint_compact_display_allocation_plan(1025u, 1u, 1u << 20u,
            0u, 16472u, 16407u).status == CompactAllocationStatus::GpuLimit,
        "one byte below either exact grant must reject the complete compact payload");
    const uint64_t compact_reader_bound = 20u * mib + 64u * 32u;
    const auto cold_compact = gpu_paint_compact_display_allocation_plan(
        1025u, 1u, 1u << 20u, compact_reader_bound,
        compact_reader_bound + 16472u, 16408u);
    require(cold_compact.admitted() &&
        cold_compact.host_peak_bytes == compact_reader_bound + 16472u &&
        gpu_paint_compact_display_allocation_plan(1025u, 1u, 1u << 20u,
            compact_reader_bound, compact_reader_bound + 16471u,
            16408u).status == CompactAllocationStatus::HostLimit,
        "exact reservation must preserve the full bounded cold-reader demand and allocation charges");
    const auto empty_compact = gpu_paint_compact_display_allocation_plan(
        0u, 0u, 0u, 17u, 17u, 0u);
    require(empty_compact.admitted() && empty_compact.word_count == 0u &&
        empty_compact.mixed_root_count == 0u && empty_compact.payload_bytes == 0u &&
        empty_compact.host_peak_bytes == 17u &&
        gpu_paint_compact_display_allocation_plan(0u, 0u, 0u,
            17u, 16u, 0u).status == CompactAllocationStatus::HostLimit,
        "empty vectors incur no fake allocation overhead but still retain reader charges");
    require(gpu_paint_compact_display_allocation_plan(0u, 1u, SIZE_MAX,
        0u, UINT64_MAX, UINT64_MAX).status == CompactAllocationStatus::InvalidCounts &&
        gpu_paint_compact_display_allocation_plan(1u, 0u, SIZE_MAX,
            0u, UINT64_MAX, UINT64_MAX).status == CompactAllocationStatus::InvalidCounts &&
        gpu_paint_compact_display_allocation_plan(1u, 2u, SIZE_MAX,
            0u, UINT64_MAX, UINT64_MAX).status == CompactAllocationStatus::InvalidCounts,
        "every mixed root must have a physical branch and empty counts must agree");
    require(gpu_paint_compact_display_allocation_plan(2u, 1u, 8u,
        0u, 104u, 40u).admitted() &&
        gpu_paint_compact_display_allocation_plan(2u, 1u, 7u,
            0u, 104u, 40u).status == CompactAllocationStatus::WordLimit,
        "the word limit must accept exactly four words per group and reject excess demand");
    const uint64_t allocator_group_limit =
        uint64_t((SIZE_MAX - 32u) / sizeof(uint32_t) / 4u);
    require(gpu_paint_compact_display_allocation_plan(UINT64_MAX, 1u, SIZE_MAX,
        0u, UINT64_MAX, UINT64_MAX).status == CompactAllocationStatus::Overflow &&
        gpu_paint_compact_display_allocation_plan(allocator_group_limit + 1u, 1u,
            SIZE_MAX, 0u, UINT64_MAX, UINT64_MAX).status == CompactAllocationStatus::Overflow &&
        gpu_paint_compact_display_allocation_plan(UINT64_MAX / 24u + 1u,
            UINT64_MAX / 24u + 1u, SIZE_MAX, 0u, UINT64_MAX,
            UINT64_MAX).status == (SIZE_MAX == UINT64_MAX ?
                CompactAllocationStatus::Overflow : CompactAllocationStatus::WordLimit) &&
        gpu_paint_compact_display_allocation_plan(1u, 1u, 4u,
            UINT64_MAX - 23u, UINT64_MAX,
            UINT64_MAX).status == CompactAllocationStatus::Overflow &&
        gpu_paint_compact_display_allocation_plan(1u, 1u, 4u,
            UINT64_MAX - 24u, UINT64_MAX,
            UINT64_MAX).status == CompactAllocationStatus::Overflow,
        "word multiplication, allocator lengths, payload sums and host overhead must never wrap");

    // Demand growth must account for the complete incoming allocation while
    // the retained allocation is still live, plus the other GPU payload.
    require(gpu_paint_compact_display_growth_capacity(0u, 4u, 1u << 20u, 4u,
        0u, 1u << 20u, 0u, 1u << 20u) == 4096u,
        "compact startup must use bounded demand instead of archive capacity");
    require(gpu_paint_compact_display_growth_capacity(4096u, 4100u, 1u << 20u, 4u,
        16416u, 32848u, 0u, 32800u) == 4100u,
        "tight growth must use the full remaining old + new allocation grant");
    require(gpu_paint_compact_display_growth_capacity(4096u, 4100u, 1u << 20u, 4u,
        16416u, 40000u, 0u, 32800u) == 5888u &&
        gpu_paint_compact_display_growth_capacity(5888u, 5892u, 1u << 20u, 4u,
            23584u, 40000u, 0u, 32800u) == 0u,
        "near-quota growth must consume available slack once, then stop without per-node large copies");
    require(gpu_paint_compact_display_growth_capacity(4096u, 4100u, 1u << 20u, 4u,
        16416u, 1u << 20u, 1024u, 29024u) == 7000u,
        "the companion GPU payload must cap one maximal admitted reserve");
    require(gpu_paint_compact_display_growth_capacity(4096u, 4100u, 1u << 20u, 4u,
        16416u, 32847u, 0u, 32800u) == 0u,
        "steady compact size must not bypass the replacement allocation peak");
    require(gpu_paint_compact_display_growth_capacity(4096u, 4100u, 1u << 20u, 4u,
        16416u, 1u << 20u, 1024u, 17423u) == 0u,
        "complete GPU payload must retain space for the mixed-root companion");
    require(gpu_paint_compact_display_growth_capacity(0u, 1u, 3u, 8u,
        0u, 56u, 0u, 24u) == 3u &&
        gpu_paint_compact_display_growth_capacity(4u, 5u, 3u, 4u,
            0u, UINT64_MAX, 0u, UINT64_MAX) == 0u &&
        gpu_paint_compact_display_growth_capacity(0u, SIZE_MAX, SIZE_MAX, 8u,
            0u, UINT64_MAX, 0u, UINT64_MAX) == 0u,
        "tiny limits, invalid capacity and byte overflow must stay bounded");
    check_bounded_host_reserve_policy();
    std::cout << "PASS dynamic paint budget and checkpoint recovery policy (no GL context)\n";
}
catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << '\n'; return 1;
}
