#ifndef slic3r_GpuPaintEntryPreparationPolicy_hpp_
#define slic3r_GpuPaintEntryPreparationPolicy_hpp_

#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include <algorithm>
#include <cstdint>
#include <limits>

namespace Slic3r::GUI {
inline constexpr uint32_t kGpuPaintEntryBudgetPolicyVersion = 4u;
inline constexpr uint64_t kGpuPaintEntryTaskCap = 4ull << 30u;
inline uint64_t gpu_paint_entry_add(uint64_t a, uint64_t b) noexcept {
    return b > UINT64_MAX - a ? UINT64_MAX : a + b;
}
inline uint64_t gpu_paint_entry_mul(uint64_t a, uint64_t b) noexcept {
    return b && a > UINT64_MAX / b ? UINT64_MAX : a * b;
}
// Every decoded source node consumes at least one four-bit wire code. Use
// the actual root segment as a finite work bound; zero cap selects that bound,
// while nonzero callers retain their explicit policy limit. This counts source
// visits, not retained/folded nodes or bytes. Invalid spans never grant work.
inline uint64_t gpu_paint_entry_root_work_bound(uint64_t begin_bits, uint64_t end_bits,
    uint64_t bit_count, uint64_t explicit_cap = 0u) noexcept
{
    if ((begin_bits % 4u) != 0u || (end_bits % 4u) != 0u ||
        begin_bits >= end_bits || end_bits > bit_count)
        return 0u;
    const uint64_t source_upper = (end_bits - begin_bits) / 4u;
    return explicit_cap ? std::min(source_upper, explicit_cap) : source_upper;
}

// Diagnostic components of the existing downstream reserve. These are planning
// headroom, not charges or independently granted allocation limits.
struct GpuPaintEntryReserveBreakdown {
    uint64_t host_fixed_bytes = 0u, root_records_bytes = 0u, source_facet_bytes = 0u;
    uint64_t physical_compact_row_bytes = 0u, compact_row_reserve_bytes = 0u;
    uint64_t compact_root_bytes = 0u, rank_bytes = 0u;
    uint64_t gpu_fixed_bytes = 0u, gpu_facet_bytes = 0u, gpu_root_bytes = 0u;
};

struct GpuPaintEntryBudgetPlan {
    uint64_t host_headroom = 0u, input_bytes = 0u, private_limit = 0u;
    uint64_t downstream_host_reserve = 0u, downstream_gpu_reserve = 0u;
    uint64_t gpu_headroom = UINT64_MAX;
    // Preserve the exact sample used by this decision. A later OS or ledger
    // observation must not be presented as the publication admission sample.
    SurfacePaintHostMemoryBudget host_budget;
    uint64_t host_ledger_limit_bytes = 0u, host_used_bytes = 0u;
    uint64_t host_selected_limit_bytes = 0u;
    GpuPaintEntryReserveBreakdown reserve;
    bool host_admitted = false, gpu_admitted = true;
    bool admitted() const noexcept { return host_admitted && gpu_admitted; }
};

inline const char* gpu_paint_entry_host_limit_binding_name(const GpuPaintEntryBudgetPlan& plan) noexcept
{
    return plan.host_budget.limit_bytes < plan.host_ledger_limit_bytes ? "dynamic_os" :
        plan.host_ledger_limit_bytes < plan.host_budget.limit_bytes ? "ledger" : "equal";
}

struct GpuPaintEntryRetainedCounts {
    uint64_t roots, nodes, mixed_parents;
};

// Publication reserves depend on the retained canonical hierarchy, not the
// encoded traversal count. Available RAM already excludes existing Model,
// Undo, scene geometry and Store owners; never credit their bytes back again.
// Reserves are planning headroom, NOT fake allocations in the ownership ledger.
// Every later CPU/GL allocation still passes its existing live admission gate.
inline GpuPaintEntryBudgetPlan gpu_paint_plan_entry_publication(
    const SurfacePaintHostMemoryTelemetry& telemetry,
    const SurfacePaintHostMemoryStats& ledger, uint64_t facets,
    GpuPaintEntryRetainedCounts retained,
    uint64_t gpu_headroom = UINT64_MAX, bool history_identity_only = false) noexcept
{
    constexpr uint64_t mib = 1ull << 20u;
    GpuPaintEntryBudgetPlan p;
    p.gpu_headroom = gpu_headroom;
    const auto budget = surface_paint_select_host_memory_budget(telemetry, ledger.used_bytes);
    const uint64_t limit = std::min(budget.limit_bytes, ledger.limit_bytes);
    p.host_budget = budget;
    p.host_ledger_limit_bytes = ledger.limit_bytes;
    p.host_used_bytes = ledger.used_bytes;
    p.host_selected_limit_bytes = limit;
    p.host_headroom = limit > ledger.used_bytes ? limit - ledger.used_bytes : 0u;
    // CanonicalPageSource root ranges, archive roots/references, rank directory,
    // compact display staging, bounded page upload, and the next commit window.
    p.reserve.host_fixed_bytes = 576u * mib;
    p.reserve.root_records_bytes = gpu_paint_entry_mul(retained.roots, 256u);
    p.reserve.source_facet_bytes = gpu_paint_entry_mul(facets, 4u);
    // Each retained parent emits four uint32_t tokens before row deduplication,
    // even when only two or three children are active. Keep the existing
    // logical-node allowance as the minimum for red and uniform hierarchies.
    p.reserve.physical_compact_row_bytes = gpu_paint_entry_mul(retained.mixed_parents, 4u * sizeof(uint32_t));
    p.reserve.compact_row_reserve_bytes = std::max(p.reserve.physical_compact_row_bytes,
        gpu_paint_entry_mul(retained.nodes, sizeof(uint32_t)));
    p.reserve.compact_root_bytes = gpu_paint_entry_mul(retained.roots, 8u);
    p.reserve.rank_bytes = retained.nodes / 4u;
    const uint64_t root_index = gpu_paint_entry_add(p.reserve.root_records_bytes,
        p.reserve.source_facet_bytes);
    const uint64_t compact = gpu_paint_entry_add(p.reserve.compact_row_reserve_bytes,
        p.reserve.compact_root_bytes);
    p.downstream_host_reserve = gpu_paint_entry_add(p.reserve.host_fixed_bytes,
        gpu_paint_entry_add(root_index, gpu_paint_entry_add(compact, p.reserve.rank_bytes)));
    // Source/static geometry is already allocated. Keep a bounded 192-block
    // primary cache plus metadata, compact display and first-stroke headroom.
    p.reserve.gpu_fixed_bytes = 576u * mib;
    p.reserve.gpu_facet_bytes = gpu_paint_entry_mul(facets, 8u);
    p.reserve.gpu_root_bytes = gpu_paint_entry_mul(retained.roots, 24u);
    p.downstream_gpu_reserve = gpu_paint_entry_add(p.reserve.gpu_fixed_bytes,
        gpu_paint_entry_add(p.reserve.gpu_facet_bytes,
            gpu_paint_entry_add(p.reserve.gpu_root_bytes, compact)));
    if (history_identity_only) {
        // History discards the decoded candidate before adopting its RETAINED
        // Store/Page version. These phases do not hold two new projections at
        // once; charging a new initial Page here would spuriously reject Undo.
        p.downstream_host_reserve = 64u * mib;
        p.downstream_gpu_reserve = 0u;
        p.reserve = {};
        p.reserve.host_fixed_bytes = p.downstream_host_reserve;
    }
    p.host_admitted = p.downstream_host_reserve <= p.host_headroom;
    p.gpu_admitted = gpu_headroom == UINT64_MAX || p.downstream_gpu_reserve <= gpu_headroom;
    return p;
}

// The producer's immutable ceiling is independent of its initially granted
// live headroom. Preserve the caller, task and encoded-work limits when a GUI
// worker later refreshes its private quota; this helper grants no allocations.
inline uint64_t gpu_paint_entry_private_hard_limit(
    uint64_t node_upper_bound, uint64_t node_bytes,
    uint64_t root_limit, uint64_t original_task_cap) noexcept
{
    constexpr uint64_t mib = 1ull << 20u;
    const uint64_t estimate = gpu_paint_entry_add(16u * mib,
        gpu_paint_entry_add(gpu_paint_entry_mul(node_upper_bound, node_bytes),
            gpu_paint_entry_mul(root_limit, gpu_paint_entry_mul(node_bytes, 3u))));
    return std::min({original_task_cap, kGpuPaintEntryTaskCap, estimate});
}

// Input and the live private candidate are ALREADY charged in the ledger and
// reflected by the current OS sample. Grant only new headroom after the same
// minimum downstream reserve. Add private LIVE bytes solely to express that
// remaining allowance as this producer's total quota, never as free RAM.
inline GpuPaintEntryBudgetPlan gpu_paint_plan_entry_continuation(
    const SurfacePaintHostMemoryTelemetry& telemetry,
    const SurfacePaintHostMemoryStats& ledger, uint64_t facets,
    uint64_t private_live_bytes, uint64_t hard_limit,
    uint64_t gpu_headroom = UINT64_MAX) noexcept
{
    auto p = gpu_paint_plan_entry_publication(telemetry, ledger, facets,
        {}, gpu_headroom, false);
    const uint64_t room = telemetry.available_valid && p.host_admitted &&
        p.gpu_admitted ? p.host_headroom - p.downstream_host_reserve : 0u;
    p.private_limit = std::min({hard_limit, kGpuPaintEntryTaskCap,
        gpu_paint_entry_add(private_live_bytes, room)});
    p.host_admitted = telemetry.available_valid && hard_limit != 0u &&
        p.host_admitted && private_live_bytes <= p.private_limit;
    return p;
}

// Stage one grants only a finite private decoder quota and the unavoidable
// minimum projection reserve. Encoded nodes bound decoder work and quota,
// not retained output: equal children may fold and default roots may vanish.
// A successful decoder MUST pass publication admission with its actual node
// and root counts before any candidate is exposed to the owner thread.
inline GpuPaintEntryBudgetPlan gpu_paint_plan_entry_preparation(
    const SurfacePaintHostMemoryTelemetry& telemetry,
    const SurfacePaintHostMemoryStats& ledger, uint64_t input_bytes,
    uint64_t facets, uint64_t /*encoded_roots*/, uint64_t node_upper_bound,
    uint64_t node_bytes, uint64_t root_limit, uint64_t task_cap,
    uint64_t gpu_headroom = UINT64_MAX, bool history_identity_only = false) noexcept
{
    constexpr uint64_t mib = 1ull << 20u;
    auto p = gpu_paint_plan_entry_publication(telemetry, ledger, facets,
        {}, gpu_headroom, history_identity_only);
    p.input_bytes = input_bytes;
    const uint64_t fixed = gpu_paint_entry_add(input_bytes, p.downstream_host_reserve);
    const uint64_t room = p.host_headroom > fixed ? p.host_headroom - fixed : 0u;
    // Exact allocation charges enforce this quota. This bound merely avoids
    // granting a tiny annotation the entire task cap; it does not preallocate.
    const uint64_t estimate = gpu_paint_entry_add(16u * mib,
        gpu_paint_entry_add(gpu_paint_entry_mul(node_upper_bound, node_bytes),
            gpu_paint_entry_mul(root_limit, gpu_paint_entry_mul(node_bytes, 3u))));
    p.private_limit = std::min(room, gpu_paint_entry_private_hard_limit(
        node_upper_bound, node_bytes, root_limit, task_cap));
    p.host_admitted = p.private_limit >= std::min(estimate, uint64_t(8u * mib));
    return p;
}

// A serialization callback may observe an exact Model annotation before its
// native importer is allowed to start. That is a deferred native entry, never
// evidence that a new legacy Selector expansion is required.
enum class GpuPaintEntrySelectorDisposition : uint8_t {
    Restored, ImportPending, SerializationDeferred, LegacyFallback
};
inline GpuPaintEntrySelectorDisposition gpu_paint_entry_selector_disposition(
    bool restored, bool importing, bool serialization_deferred) noexcept
{
    return importing ? GpuPaintEntrySelectorDisposition::ImportPending :
        serialization_deferred ? GpuPaintEntrySelectorDisposition::SerializationDeferred :
        restored ? GpuPaintEntrySelectorDisposition::Restored :
                   GpuPaintEntrySelectorDisposition::LegacyFallback;
}

inline bool gpu_paint_entry_deferred_import_may_resume(
    bool deferred, bool owner_callback_allows_import) noexcept
{
    return deferred && owner_callback_allows_import;
}

// The compatibility renderer reuses one bounded VBO when a resident image
// would not fit. Leave the fixed allowance for contours and other GL state.
inline constexpr uint64_t kGpuPaintLegacyBatchBytes = 16ull << 20u;
inline uint64_t gpu_paint_legacy_stream_bytes(uint64_t selectors) noexcept
{
    // Each active selector owns its buffer, even when draws are sequential.
    return gpu_paint_entry_add(64ull << 20u, gpu_paint_entry_mul(selectors, kGpuPaintLegacyBatchBytes));
}
struct GpuPaintEntryFallbackPlan {
    uint64_t host_bytes = 0u, gpu_bytes = 0u;
    bool host_admitted = false, gpu_admitted = false;
    bool stream_display = false;
    bool admitted = false;
};
// A legacy fallback is a NEW allocation plan, not an unconditional escape
// from GPU admission. Nibbles bound nodes even with extended material codes.
inline GpuPaintEntryFallbackPlan gpu_paint_plan_entry_fallback(
    const SurfacePaintHostMemoryTelemetry& telemetry,
    const SurfacePaintHostMemoryStats& ledger, uint64_t facets,
    uint64_t source_vertices, uint64_t encoded_nibbles,
    uint64_t gpu_headroom = UINT64_MAX, bool asynchronous_recovery = false,
    bool allow_stream_display = false) noexcept
{
    constexpr uint64_t mib = 1ull << 20u;
    GpuPaintEntryFallbackPlan p;
    const uint64_t triangles = gpu_paint_entry_add(facets, encoded_nibbles);
    // Triangle(36), worst-case growing vertex storage, traversal/mirror and
    // staging. Deliberately conservative; this path is only for modest values.
    p.host_bytes = gpu_paint_entry_add(64u * mib, gpu_paint_entry_add(
        gpu_paint_entry_mul(triangles, 160u), gpu_paint_entry_mul(source_vertices, 32u)));
    p.gpu_bytes = gpu_paint_entry_add(64u * mib, gpu_paint_entry_mul(triangles, 48u));
    const auto budget = surface_paint_select_host_memory_budget(telemetry, ledger.used_bytes);
    const uint64_t limit = std::min(budget.limit_bytes, ledger.limit_bytes);
    const uint64_t room = limit > ledger.used_bytes ? limit - ledger.used_bytes : 0u;
    // Old synchronous tool adapters retain the modest task cap. Explicit
    // recovery runs one private worker under a reservation after the rejected
    // importer retires, so its cap follows real headroom instead of 1 GiB.
    const uint64_t cap = asynchronous_recovery ? room / 2u : std::min(room / 2u, uint64_t(1u) << 30u);
    p.host_admitted = telemetry.available_valid && p.host_bytes != UINT64_MAX && p.host_bytes <= cap;
    if (allow_stream_display && asynchronous_recovery && gpu_headroom != UINT64_MAX &&
        p.gpu_bytes != UINT64_MAX && p.gpu_bytes > gpu_headroom) {
        p.stream_display = true;
        p.gpu_bytes = gpu_paint_legacy_stream_bytes(1u);
    }
    p.gpu_admitted = p.gpu_bytes <= (gpu_headroom == UINT64_MAX ? 256u * mib : gpu_headroom);
    p.admitted = p.host_admitted && p.gpu_admitted;
    return p;
}
} // namespace Slic3r::GUI
#endif
