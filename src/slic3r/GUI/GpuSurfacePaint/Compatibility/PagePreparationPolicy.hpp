#ifndef slic3r_GUI_PagePreparationPolicy_hpp_
#define slic3r_GUI_PagePreparationPolicy_hpp_

#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintTypes.hpp"
#include <tuple>
#include <algorithm>
#include <limits>

namespace Slic3r::GUI {

// A revision number alone is not unique after Undo followed by a new branch.
// Pointer identities refer to frozen owners retained by the preparation state.
struct GpuPaintPagePreparationKey {
    uint64_t generation = 0, project = 0, object = 0, volume = 0;
    uint64_t snapshot = 0, mesh_hash = 0, annotation_timestamp = 0;
    uint32_t annotation_target = 0;
    SurfacePaintRevision revision;
    uint64_t visible_hash = 0, structure_hash = 0, logical_nodes = 0;
    uint32_t roots = 0, default_state = 0;
    const void* mesh = nullptr;
    const void* archive = nullptr;
    const void* receipt = nullptr;
    const void* page_owner = nullptr;

    bool operator==(const GpuPaintPagePreparationKey& other) const noexcept {
        return std::tie(revision.mesh_revision, revision.domain_revision,
                   revision.commit_revision, revision.stroke_id) ==
               std::tie(other.revision.mesh_revision, other.revision.domain_revision,
                   other.revision.commit_revision, other.revision.stroke_id) &&
            std::tie(generation, project, object, volume, snapshot, mesh_hash,
                annotation_timestamp, annotation_target, visible_hash, structure_hash,
                logical_nodes, roots, default_state, mesh, archive, receipt, page_owner) ==
            std::tie(other.generation, other.project, other.object, other.volume,
                other.snapshot, other.mesh_hash, other.annotation_timestamp,
                other.annotation_target, other.visible_hash, other.structure_hash,
                other.logical_nodes, other.roots, other.default_state, other.mesh,
                other.archive, other.receipt, other.page_owner);
    }
};

enum class GpuPaintPagePreparationAdmission {
    Ready, InvalidEstimate, TaskLimit, OptionalRetentionLimit, MemoryUnavailable, PhysicalHeadroom, HostLedger
};

inline const char* gpu_paint_page_preparation_admission_name(GpuPaintPagePreparationAdmission reason) noexcept
{
    switch (reason) {
    case GpuPaintPagePreparationAdmission::Ready: return "ready";
    case GpuPaintPagePreparationAdmission::InvalidEstimate: return "invalid_estimate";
    case GpuPaintPagePreparationAdmission::TaskLimit: return "task_limit";
    case GpuPaintPagePreparationAdmission::OptionalRetentionLimit: return "optional_retention_limit";
    case GpuPaintPagePreparationAdmission::MemoryUnavailable: return "memory_unavailable";
    case GpuPaintPagePreparationAdmission::PhysicalHeadroom: return "physical_headroom";
    case GpuPaintPagePreparationAdmission::HostLedger: return "host_ledger";
    }
    return "invalid_estimate";
}

struct GpuPaintPagePreparationBudget {
    uint64_t store_bytes = 0, projection_bytes = 0, plan_bytes = 0, total_bytes = 0;
    uint64_t minimum_bytes = 0, ceiling_bytes = 0, available_bytes = 0;
    uint64_t system_reserve_bytes = 0, interaction_reserve_bytes = 0, ledger_available_bytes = 0;
    uint64_t optional_store_retention_limit_bytes = 0;
    uint64_t final_output_retention_limit_bytes = 0, final_output_already_charged_bytes = 0;
    uint64_t final_output_new_capacity_bytes = 0;
    GpuPaintPagePreparationAdmission reason = GpuPaintPagePreparationAdmission::InvalidEstimate;
    bool admitted = false;
    bool retryable() const noexcept {
        return reason == GpuPaintPagePreparationAdmission::MemoryUnavailable ||
            reason == GpuPaintPagePreparationAdmission::PhysicalHeadroom ||
            reason == GpuPaintPagePreparationAdmission::HostLedger;
    }
};

// Painting keeps Page authority; this speculative CPU projection is needed only
// by the later compatibility consumer. Bound its retained duplicate separately
// from the producer peak and mandatory close admission.
inline uint64_t gpu_paint_page_preparation_store_retention_limit(uint64_t total_bytes) noexcept
{
    constexpr uint64_t mib = 1ull << 20;
    return std::clamp(total_bytes / 64u, 256u * mib, 1024u * mib);
}

inline bool gpu_paint_page_preparation_limit_retained_store(
    GpuPaintPagePreparationBudget& budget, uint64_t limit_bytes) noexcept
{
    budget.optional_store_retention_limit_bytes = limit_bytes;
    if (budget.store_bytes > limit_bytes) {
        budget.reason = GpuPaintPagePreparationAdmission::OptionalRetentionLimit;
        budget.admitted = false;
        return false;
    }
    return true;
}

struct GpuPaintPagePreparationStageHeadroom {
    uint64_t available_bytes = 0, system_reserve_bytes = 0, interaction_reserve_bytes = 0;
    uint64_t ledger_available_bytes = 0, next_stage_bytes = 0;
    GpuPaintPagePreparationAdmission reason = GpuPaintPagePreparationAdmission::MemoryUnavailable;
    bool admitted = false;
};

// The projected Store is already in physical usage and the host ledger here.
// Charge only the next stage, never re-admit the complete task against its own
// retained Store. Zero demand checks whether an optional Ready value may stay.
inline GpuPaintPagePreparationStageHeadroom gpu_paint_page_preparation_stage_headroom(
    const SurfacePaintHostMemoryTelemetry& memory,
    const SurfacePaintHostMemoryStats& ledger, uint64_t next_stage_bytes) noexcept
{
    constexpr uint64_t gib = 1ull << 30;
    GpuPaintPagePreparationStageHeadroom result;
    result.available_bytes = memory.total_bytes ?
        std::min(memory.available_bytes, memory.total_bytes) : memory.available_bytes;
    result.system_reserve_bytes = std::max(gib, memory.total_bytes / 16u);
    result.interaction_reserve_bytes = gib;
    result.ledger_available_bytes = ledger.limit_bytes > ledger.used_bytes ?
        ledger.limit_bytes - ledger.used_bytes : 0u;
    result.next_stage_bytes = next_stage_bytes;
    if (!memory.available_valid) return result;
    if (ledger.used_bytes > ledger.limit_bytes || next_stage_bytes > result.ledger_available_bytes) {
        result.reason = GpuPaintPagePreparationAdmission::HostLedger;
        return result;
    }
    const uint64_t reserves = result.system_reserve_bytes + result.interaction_reserve_bytes;
    if (result.available_bytes <= reserves || next_stage_bytes > result.available_bytes - reserves) {
        result.reason = GpuPaintPagePreparationAdmission::PhysicalHeadroom;
        return result;
    }
    result.reason = GpuPaintPagePreparationAdmission::Ready;
    result.admitted = true;
    return result;
}

// A rejected full duplicate can still prepare a small number of independent
// roots. Reserve the two process-wide fragment caches as well as worker scratch
// so optional work never spends the foreground interaction reserve.
inline GpuPaintPagePreparationBudget gpu_paint_page_preparation_fragment_budget(
    const SurfacePaintHostMemoryTelemetry& memory,
    const SurfacePaintHostMemoryStats& ledger) noexcept
{
    constexpr uint64_t scratch_bytes = 24u << 20u;
    constexpr uint64_t cache_bytes = 64u << 20u;
    const auto headroom = gpu_paint_page_preparation_stage_headroom(
        memory, ledger, scratch_bytes + cache_bytes);
    GpuPaintPagePreparationBudget result;
    result.projection_bytes = scratch_bytes;
    result.plan_bytes = 16u << 20u;
    result.minimum_bytes = result.total_bytes = scratch_bytes + cache_bytes;
    result.available_bytes = headroom.available_bytes;
    result.system_reserve_bytes = headroom.system_reserve_bytes;
    result.interaction_reserve_bytes = headroom.interaction_reserve_bytes;
    result.ledger_available_bytes = headroom.ledger_available_bytes;
    result.ceiling_bytes = result.total_bytes;
    result.reason = headroom.reason;
    result.admitted = headroom.admitted;
    return result;
}

// Final encoded roots and move-ready selector values share a process quota.
// Existing values (including retired leases) are already in physical usage and
// the host ledger. Admit only the remaining capacity plus this worker's scratch;
// logical node count and the optional whole-Store estimate do not participate.
inline GpuPaintPagePreparationBudget gpu_paint_page_preparation_final_budget(
    const SurfacePaintHostMemoryTelemetry& memory,
    const SurfacePaintHostMemoryStats& ledger,
    uint64_t retained_limit_bytes, uint64_t already_charged_bytes) noexcept
{
    constexpr uint64_t scratch_bytes = 24u << 20u;
    constexpr uint64_t maximum_retention_bytes = 512u << 20u;
    GpuPaintPagePreparationBudget result;
    result.final_output_retention_limit_bytes = retained_limit_bytes;
    result.final_output_already_charged_bytes = already_charged_bytes;
    if (!retained_limit_bytes || retained_limit_bytes > maximum_retention_bytes)
        return result;
    if (already_charged_bytes > retained_limit_bytes) {
        result.reason = GpuPaintPagePreparationAdmission::OptionalRetentionLimit;
        return result;
    }
    result.final_output_new_capacity_bytes = retained_limit_bytes - already_charged_bytes;
    const auto headroom = gpu_paint_page_preparation_stage_headroom(memory, ledger,
        scratch_bytes + result.final_output_new_capacity_bytes);
    result.projection_bytes = scratch_bytes;
    result.plan_bytes = result.final_output_new_capacity_bytes;
    result.minimum_bytes = result.total_bytes = headroom.next_stage_bytes;
    result.ceiling_bytes = result.total_bytes;
    result.available_bytes = headroom.available_bytes;
    result.system_reserve_bytes = headroom.system_reserve_bytes;
    result.interaction_reserve_bytes = headroom.interaction_reserve_bytes;
    result.ledger_available_bytes = headroom.ledger_available_bytes;
    result.reason = headroom.reason;
    result.admitted = headroom.admitted;
    return result;
}

struct GpuPaintPagePreparationResourceQuiet {
    static constexpr uint64_t quiet_us = 1'000'000u;
    static constexpr uint64_t growth_tolerance_bytes = 8u << 20u;
    uint64_t not_before_us = 0, observed_used_bytes = 0, observed_at_us = 0;
    bool observed = false;

    bool observe(uint64_t now, uint64_t ledger_used_bytes, bool resource_busy) noexcept {
        const bool grew = observed && ledger_used_bytes > observed_used_bytes &&
            ledger_used_bytes - observed_used_bytes > growth_tolerance_bytes;
        if (!observed || resource_busy || grew || now < observed_at_us) {
            not_before_us = now + std::min(quiet_us, std::numeric_limits<uint64_t>::max() - now);
            observed_used_bytes = ledger_used_bytes;
        } else if (ledger_used_bytes < observed_used_bytes) {
            observed_used_bytes = ledger_used_bytes;
        }
        observed = true;
        observed_at_us = now;
        return !resource_busy && now >= not_before_us;
    }
};

enum class GpuPaintPagePreparationInteraction { Input, History };

// Keep only interaction cadence, never Page owners or retired jobs. A stable
// value still prepares eagerly; short bursts postpone the optional full copy.
struct GpuPaintPagePreparationCadence {
    static constexpr uint64_t initial_quiet_us = 1'000'000u;
    static constexpr uint64_t history_quiet_us = 30'000'000u;
    static constexpr uint64_t maximum_quiet_us = 12'000'000u;
    static constexpr uint64_t stable_us = 30'000'000u;
    static constexpr uint64_t duplicate_us = 250'000u;
    uint64_t last_interaction_us = 0, selected_quiet_us = initial_quiet_us;
    uint32_t interactions = 0;
    bool observed = false;
    GpuPaintPagePreparationInteraction last_kind = GpuPaintPagePreparationInteraction::Input;

    void observe(uint64_t now, GpuPaintPagePreparationInteraction kind,
        bool interrupted_worker) noexcept {
        if (observed && (now < last_interaction_us || now - last_interaction_us >= stable_us))
            reset();
        const bool duplicate = observed && now - last_interaction_us <= duplicate_us;
        if (!duplicate && interactions < 4u) ++interactions;
        if (interrupted_worker && interactions < 2u) interactions = 2u;
        const uint64_t next_quiet_us = interactions >= 4u ? maximum_quiet_us :
            interactions == 3u ? 8'000'000u : interactions == 2u ? 4'000'000u : initial_quiet_us;
        selected_quiet_us = duplicate ? std::max(selected_quiet_us, next_quiet_us) : next_quiet_us;
        if (kind == GpuPaintPagePreparationInteraction::History)
            selected_quiet_us = std::max(selected_quiet_us, history_quiet_us);
        if (!duplicate || kind == GpuPaintPagePreparationInteraction::History) last_kind = kind;
        last_interaction_us = now;
        observed = true;
    }
    uint64_t delay_us(uint64_t now) const noexcept {
        return !observed || (now >= last_interaction_us && now - last_interaction_us >= stable_us) ?
            initial_quiet_us : selected_quiet_us;
    }
    uint64_t deadline_us(uint64_t now, uint64_t interrupted_not_before_us = 0u) const noexcept {
        // Cold migration changes storage, not interaction cadence. Keep the
        // interrupted request's deadline instead of adding its full quiet
        // interval again; resource quiet and exact-value admission still apply.
        if (interrupted_not_before_us != 0u)
            return std::max(now, interrupted_not_before_us);
        return now + std::min(delay_us(now), std::numeric_limits<uint64_t>::max() - now);
    }
    uint64_t final_output_delay_us(uint64_t now) const noexcept {
        // Completed root encodings survive a cancelled incremental producer.
        // Continuous brush input need not repeat the whole-Store backoff; a
        // short history delay still avoids decoding every intermediate Undo.
        const bool recent_history = observed && last_kind == GpuPaintPagePreparationInteraction::History &&
            (now < last_interaction_us || now - last_interaction_us < stable_us);
        return recent_history ? 4'000'000u : initial_quiet_us;
    }
    uint64_t final_output_deadline_us(uint64_t now, uint64_t interrupted_not_before_us = 0u) const noexcept {
        if (interrupted_not_before_us != 0u)
            return std::max(now, interrupted_not_before_us);
        return now + std::min(final_output_delay_us(now), std::numeric_limits<uint64_t>::max() - now);
    }
    const char* reason(uint64_t now) const noexcept {
        if (delay_us(now) == initial_quiet_us) return "stable_value";
        return last_kind == GpuPaintPagePreparationInteraction::History ? "history_navigation" : "continuous_input";
    }
    void reset() noexcept {
        last_interaction_us = 0; selected_quiet_us = initial_quiet_us;
        interactions = 0; observed = false;
    }
};

// Roots remain cancellable at the existing traversal boundaries. A single
// worker advances bounded slices and publishes scalar progress; GUI polling
// observes work without launching the next root or retaining another output.
struct GpuPaintPagePreparationFragmentWork {
    static constexpr size_t maximum_slice_roots = 256u;
    static constexpr size_t maximum_metadata_visits = 4096u;
    static constexpr int poll_ms = 50;
    static constexpr uint64_t slice_us = 25'000u;
    static constexpr uint64_t progress_interval_us = 50'000u;
    static constexpr uint32_t reader_cache_blocks = 2u;
};

// v5 already accounts for streamed plan output, BOTH packed encoding copies
// and the concurrent batch workspace inside max_accounted_bytes. Projection
// scratch is retired before that phase. Existing shared inputs are not new RAM.
// These are conservative accounting limits, not a process RSS promise.
inline GpuPaintPagePreparationBudget gpu_paint_page_preparation_budget(
    const SurfacePaintHostMemoryTelemetry& memory,
    const SurfacePaintHostMemoryStats& ledger,
    uint64_t logical_nodes, uint64_t node_bytes) noexcept
{
    constexpr uint64_t mib = 1ull << 20, gib = 1ull << 30;
    constexpr uint64_t task_limit = 4u * gib, projection_scratch = 128u * mib;
    constexpr uint64_t minimum_plan = 64u * mib, maximum_plan = 768u * mib;
    GpuPaintPagePreparationBudget result;
    result.system_reserve_bytes = std::max(gib, memory.total_bytes / 16u);
    result.interaction_reserve_bytes = gib; // Separate headroom for foreground edits.
    result.available_bytes = memory.total_bytes ?
        std::min(memory.available_bytes, memory.total_bytes) : memory.available_bytes;
    result.ledger_available_bytes = ledger.limit_bytes > ledger.used_bytes ?
        ledger.limit_bytes - ledger.used_bytes : 0u;
    if (!logical_nodes || !node_bytes || node_bytes > 1024u ||
        logical_nodes > (std::numeric_limits<uint64_t>::max() - projection_scratch) / (node_bytes + 4u))
        return result;
    result.store_bytes = logical_nodes * (node_bytes + 4u); // Immutable blocks + directories.
    result.projection_bytes = result.store_bytes + projection_scratch;
    result.minimum_bytes = std::max(result.projection_bytes, result.store_bytes + minimum_plan);
    if (result.minimum_bytes > task_limit) {
        result.reason = GpuPaintPagePreparationAdmission::TaskLimit;
        return result; // Waiting for RAM cannot make a fixed task limit larger.
    }
    if (!memory.available_valid) {
        result.reason = GpuPaintPagePreparationAdmission::MemoryUnavailable;
        return result;
    }
    const uint64_t reserves = result.system_reserve_bytes + result.interaction_reserve_bytes;
    const uint64_t headroom = result.available_bytes > reserves ? result.available_bytes - reserves : 0u;
    result.ceiling_bytes = std::min({task_limit, headroom, result.ledger_available_bytes});
    if (result.ceiling_bytes < result.minimum_bytes) {
        result.reason = result.ledger_available_bytes < result.minimum_bytes ?
            GpuPaintPagePreparationAdmission::HostLedger : GpuPaintPagePreparationAdmission::PhysicalHeadroom;
        return result;
    }
    result.plan_bytes = std::min(maximum_plan, result.ceiling_bytes - result.store_bytes);
    result.total_bytes = std::max(result.projection_bytes, result.store_bytes + result.plan_bytes);
    result.reason = GpuPaintPagePreparationAdmission::Ready;
    result.admitted = true;
    return result;
}

// A probe predicts the host policy at a possible launch boundary. It never
// publishes that limit: waiting for RAM must not shrink another worker's live
// ledger, and a stale small limit must not prevent detecting recovered RAM.
// The projected budget is NOT allocation authority. Launch must refresh the
// real ledger and re-evaluate with fresh usage/telemetry before owning a slot.
struct GpuPaintPagePreparationProbe {
    GpuPaintPagePreparationBudget budget;
    uint64_t observed_ledger_limit_bytes = 0;
    uint64_t projected_ledger_limit_bytes = 0;
};

inline GpuPaintPagePreparationProbe gpu_paint_page_preparation_probe(
    const SurfacePaintHostMemoryTelemetry& memory,
    const SurfacePaintHostMemoryStats& ledger,
    uint64_t logical_nodes, uint64_t node_bytes) noexcept
{
    GpuPaintPagePreparationProbe result;
    result.observed_ledger_limit_bytes = ledger.limit_bytes;
    result.projected_ledger_limit_bytes =
        surface_paint_select_host_memory_budget(memory, ledger.used_bytes).limit_bytes;
    auto projected_ledger = ledger;
    projected_ledger.limit_bytes = result.projected_ledger_limit_bytes;
    result.budget = gpu_paint_page_preparation_budget(memory, projected_ledger, logical_nodes, node_bytes);
    return result;
}

// A denied admission owns only a request: no Store, captured Page lease or
// worker slot. Recheck with bounded backoff; a started/failed worker is never
// automatically rebuilt by this policy. History/input cancellation drops it.
struct GpuPaintPagePreparationMemoryWait {
    uint32_t attempts = 0;
    uint64_t next_probe_us = 0;
    uint64_t last_log_us = 0;
    GpuPaintPagePreparationAdmission last_reason = GpuPaintPagePreparationAdmission::Ready;
    bool due(uint64_t now) const noexcept { return attempts == 0u || now >= next_probe_us; }
    int remaining_ms(uint64_t now) const noexcept {
        if (due(now)) return 0;
        const uint64_t remaining = std::min<uint64_t>(5'000'000u, next_probe_us - now);
        return static_cast<int>((remaining + 999u) / 1000u);
    }
    int defer(uint64_t now) noexcept {
        const uint64_t delay = attempts == 0u ? 1'000'000u :
            attempts == 1u ? 2'000'000u : attempts == 2u ? 4'000'000u : 5'000'000u;
        if (attempts != std::numeric_limits<uint32_t>::max()) ++attempts;
        next_probe_us = now + std::min(delay, std::numeric_limits<uint64_t>::max() - now);
        return static_cast<int>(delay / 1000u);
    }
    bool should_log(uint64_t now, GpuPaintPagePreparationAdmission reason) noexcept {
        if (attempts != 1u && reason == last_reason && now >= last_log_us && now - last_log_us < 30'000'000u)
            return false;
        last_log_us = now; last_reason = reason;
        return true;
    }
};

} // namespace Slic3r::GUI
#endif
