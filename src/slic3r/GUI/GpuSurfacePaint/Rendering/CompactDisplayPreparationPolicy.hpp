#ifndef slic3r_GUI_CompactDisplayPreparationPolicy_hpp_
#define slic3r_GUI_CompactDisplayPreparationPolicy_hpp_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace Slic3r::GUI {

inline constexpr uint64_t kCompactHistoryBudgetBytes = 512ull << 20u;
// Covers the existing Page history horizon only when all real bytes fit.
inline constexpr size_t kCompactHistoryEntryLimit = 8u;

// All consumers of one mesh (including recursive baseline captures) share
// this allowance. A slow driver call cannot be preempted; after such a call
// wait for a new scheduling window instead of immediately spending again.
struct GpuPaintDisplayUploadBudget {
    static constexpr size_t batch_bytes = size_t(4u) << 20u;
    static constexpr size_t window_bytes = size_t(8u) << 20u;
    static constexpr uint64_t work_limit_us = 8000u;
    static constexpr uint64_t window_us = 16000u;
    uint64_t started_us = 0u, next_window_us = 0u, work_us = 0u;
    size_t used_bytes = 0u;

    size_t allowance(uint64_t now_us, size_t remaining) noexcept
    {
        if (next_window_us == 0u || now_us < started_us || now_us >= next_window_us) {
            started_us = now_us;
            next_window_us = now_us + window_us;
            work_us = 0u;
            used_bytes = 0u;
        }
        if (work_us >= work_limit_us || used_bytes >= window_bytes) return 0u;
        return std::min(remaining, std::min(batch_bytes, window_bytes - used_bytes));
    }

    void account(size_t bytes, uint64_t begin_us, uint64_t end_us) noexcept
    {
        used_bytes += std::min(bytes, window_bytes - used_bytes);
        const uint64_t elapsed = end_us >= begin_us ? end_us - begin_us : work_limit_us;
        work_us += std::min(elapsed, work_limit_us - std::min(work_us, work_limit_us));
        if (work_us >= work_limit_us)
            next_window_us = std::max(next_window_us, end_us + window_us);
    }
};

// This is the committed layer's actual AA mode. Accepted Pending input is a
// separate layer and must not change the baseline's capture/reuse signature.
// Keep active-stroke, height and wireframe behavior, including small meshes.
inline bool gpu_paint_committed_display_aa_enabled(bool sparse_preview,
    bool configured_aa, bool lightweight_overlay, size_t source_facets,
    uint64_t stroke_id, bool inherited_overlay, bool immediate_height,
    bool show_wireframe) noexcept
{
    const bool large_display = sparse_preview && lightweight_overlay &&
        source_facets >= 2000000u && (stroke_id == 0u || inherited_overlay) &&
        !immediate_height && !show_wireframe;
    return !sparse_preview || (configured_aa && !large_display);
}

inline bool gpu_paint_compact_history_fits(uint64_t active_bytes,
    uint64_t inactive_bytes, size_t inactive_entries) noexcept
{
    return inactive_entries <= kCompactHistoryEntryLimit &&
        active_bytes <= kCompactHistoryBudgetBytes &&
        inactive_bytes <= kCompactHistoryBudgetBytes - active_bytes;
}

// Publication serials are deliberately absent. Only a current qualified
// residency can supply a new serial after this immutable value key matches.
template<class Key, class Baseline>
bool gpu_paint_compact_display_value_matches(const Key& key,
    const Baseline& baseline, int mesh_idx, uint64_t mesh_revision,
    uint64_t domain_revision, uint32_t root_count) noexcept
{
    return key.valid && key.mesh_idx == mesh_idx &&
        key.revision.mesh_revision == mesh_revision &&
        key.revision.domain_revision == domain_revision && key.root_count == root_count &&
        !key.archive.expired() && !key.receipt.expired() && !key.canonical_source.expired() &&
        key.revision == baseline.revision && key.identity == baseline.semantic_identity &&
        key.root_count == baseline.root_count && key.default_state == baseline.default_state &&
        key.archive.lock() == baseline.archive && key.receipt.lock() == baseline.receipt &&
        key.canonical_source.lock() == baseline.canonical_source;
}

enum class GpuPaintCompactDisplayAllocationStatus {
    Ready, InvalidCounts, WordLimit, Overflow, HostLimit, GpuLimit
};

inline const char* gpu_paint_compact_display_allocation_status_name(
    GpuPaintCompactDisplayAllocationStatus status) noexcept
{
    switch (status) {
    case GpuPaintCompactDisplayAllocationStatus::Ready: return "ready";
    case GpuPaintCompactDisplayAllocationStatus::InvalidCounts: return "invalid_counts";
    case GpuPaintCompactDisplayAllocationStatus::WordLimit: return "word_limit";
    case GpuPaintCompactDisplayAllocationStatus::Overflow: return "overflow";
    case GpuPaintCompactDisplayAllocationStatus::HostLimit: return "host_limit";
    case GpuPaintCompactDisplayAllocationStatus::GpuLimit: return "gpu_limit";
    }
    return "unknown";
}

struct GpuPaintCompactDisplayAllocationPlan {
    size_t word_count = 0u, mixed_root_count = 0u;
    uint64_t payload_bytes = 0u, host_peak_bytes = 0u;
    GpuPaintCompactDisplayAllocationStatus status =
        GpuPaintCompactDisplayAllocationStatus::InvalidCounts;
    bool admitted() const noexcept
    {
        return status == GpuPaintCompactDisplayAllocationStatus::Ready;
    }
};

// Physical reachable groups are counted before either empty vector reserves.
// Retained host charges include the bounded reader's full preparation demand.
inline GpuPaintCompactDisplayAllocationPlan gpu_paint_compact_display_allocation_plan(
    uint64_t groups, uint64_t mixed_roots, size_t word_limit,
    uint64_t retained_host_bytes, uint64_t host_limit_bytes,
    uint64_t gpu_limit_bytes, bool shared_groups = false) noexcept
{
    using Status = GpuPaintCompactDisplayAllocationStatus;
    GpuPaintCompactDisplayAllocationPlan plan;
    if ((!shared_groups && groups < mixed_roots) ||
        ((groups == 0u) != (mixed_roots == 0u)))
        return plan;
    const uint64_t max_bytes = std::numeric_limits<uint64_t>::max();
    const size_t max_allocation = std::numeric_limits<size_t>::max() - 32u;
    if (groups > max_bytes / 4u) {
        plan.status = Status::Overflow;
        return plan;
    }
    const uint64_t words = groups * 4u;
    if (words > word_limit) {
        plan.status = Status::WordLimit;
        return plan;
    }
    if (words > max_allocation / sizeof(uint32_t) ||
        mixed_roots > max_allocation / (2u * sizeof(uint32_t)) ||
        groups > max_bytes / 16u || mixed_roots > max_bytes / 8u) {
        plan.status = Status::Overflow;
        return plan;
    }
    plan.word_count = static_cast<size_t>(words);
    plan.mixed_root_count = static_cast<size_t>(mixed_roots);
    const uint64_t word_bytes = groups * 16u;
    const uint64_t root_bytes = mixed_roots * 8u;
    if (root_bytes > max_bytes - word_bytes) {
        plan.status = Status::Overflow;
        return plan;
    }
    plan.payload_bytes = word_bytes + root_bytes;
    const uint64_t overhead = (words != 0u ? 32u : 0u) +
        (mixed_roots != 0u ? 32u : 0u);
    if (retained_host_bytes > max_bytes - plan.payload_bytes ||
        overhead > max_bytes - (retained_host_bytes + plan.payload_bytes)) {
        plan.status = Status::Overflow;
        return plan;
    }
    plan.host_peak_bytes = retained_host_bytes + plan.payload_bytes + overhead;
    if (plan.host_peak_bytes > host_limit_bytes) {
        plan.status = Status::HostLimit;
        return plan;
    }
    if (plan.payload_bytes > gpu_limit_bytes) {
        plan.status = Status::GpuLimit;
        return plan;
    }
    plan.status = Status::Ready;
    return plan;
}

// A physical Page visit is work, not a word in the shared display pool.
// Reserve only a small initial output and grow under the same private quota.
// The old allocator remains the exact final-output/raw-stream admission API.
inline constexpr size_t kCompactDisplayRootWindowWords = size_t(1u) << 20u;
struct GpuPaintCompactDisplayStreamingPlan {
    size_t word_count = 0u, word_limit = 0u, work_word_limit = 0u, mixed_root_count = 0u;
    uint64_t fixed_host_bytes = 0u, host_limit_bytes = 0u, gpu_limit_bytes = 0u;
    uint64_t host_peak_bytes = 0u;
    GpuPaintCompactDisplayAllocationStatus status =
        GpuPaintCompactDisplayAllocationStatus::InvalidCounts;
    bool admitted() const noexcept
    { return status == GpuPaintCompactDisplayAllocationStatus::Ready; }
};

inline GpuPaintCompactDisplayStreamingPlan gpu_paint_compact_display_streaming_plan(
    uint64_t physical_groups, uint64_t mixed_roots, size_t hard_word_limit,
    uint64_t retained_host_bytes, uint64_t host_limit_bytes,
    uint64_t gpu_limit_bytes, size_t seed_word_count = 0u) noexcept
{
    using Status = GpuPaintCompactDisplayAllocationStatus;
    GpuPaintCompactDisplayStreamingPlan plan;
    if (physical_groups < mixed_roots ||
        ((physical_groups == 0u) != (mixed_roots == 0u)) ||
        (seed_word_count & 3u) != 0u) return plan;
    constexpr uint64_t max_bytes = std::numeric_limits<uint64_t>::max();
    if (physical_groups > max_bytes / 4u || mixed_roots > (max_bytes - 64u) / 8u ||
        mixed_roots > (std::numeric_limits<size_t>::max() - 32u) / 8u) {
        plan.status = Status::Overflow; return plan;
    }
    const uint64_t root_bytes = mixed_roots * 8u;
    const uint64_t root_charge = root_bytes + (mixed_roots ? 32u : 0u);
    if (retained_host_bytes > max_bytes - root_charge) {
        plan.status = Status::Overflow; return plan;
    }
    plan.fixed_host_bytes = retained_host_bytes + root_charge;
    plan.host_limit_bytes = host_limit_bytes;
    plan.gpu_limit_bytes = gpu_limit_bytes;
    plan.mixed_root_count = static_cast<size_t>(mixed_roots);
    if (plan.fixed_host_bytes > host_limit_bytes) {
        plan.status = Status::HostLimit; return plan;
    }
    if (root_bytes > gpu_limit_bytes) {
        plan.status = Status::GpuLimit; return plan;
    }
    if (!physical_groups) {
        plan.host_peak_bytes = plan.fixed_host_bytes;
        plan.status = Status::Ready; return plan;
    }
    const uint64_t host_free = host_limit_bytes - plan.fixed_host_bytes;
    const uint64_t host_words = host_free > 32u ? (host_free - 32u) / 4u : 0u;
    const uint64_t gpu_words = (gpu_limit_bytes - root_bytes) / 4u;
    const uint64_t physical_words = physical_groups * 4u;
    const uint64_t work_bound = seed_word_count > max_bytes - physical_words ?
        max_bytes : physical_words + seed_word_count;
    const uint64_t allocation_words = std::min<uint64_t>(
        (std::numeric_limits<size_t>::max() - 32u) / 4u, uint64_t(0x80000000u) * 4u);
    plan.word_limit = static_cast<size_t>(std::min({uint64_t(hard_word_limit),
        host_words, gpu_words, work_bound, allocation_words}) & ~uint64_t(3u));
    const size_t minimum = std::max<size_t>(4u, seed_word_count);
    if (plan.word_limit < minimum) {
        plan.status = hard_word_limit < minimum ? Status::WordLimit :
            host_words < minimum ? Status::HostLimit :
            gpu_words < minimum ? Status::GpuLimit : Status::InvalidCounts;
        return plan;
    }
    // A raw root is temporary CPU workspace, not an uploaded GPU payload.
    // Its bounded append window lets a full shared pool accept another equal
    // root, without ever expanding the final output's hard/GPU allowance.
    constexpr uint64_t root_words = kCompactDisplayRootWindowWords;
    const uint64_t temporary_words = uint64_t(plan.word_limit) > max_bytes - root_words ?
        max_bytes : uint64_t(plan.word_limit) + root_words;
    plan.work_word_limit = static_cast<size_t>(std::min({host_words, work_bound,
        temporary_words, allocation_words}) & ~uint64_t(3u));
    plan.word_count = std::min(plan.work_word_limit,
        std::max(seed_word_count, std::min<size_t>(4096u, plan.word_limit)));
    plan.host_peak_bytes = plan.fixed_host_bytes + uint64_t(plan.word_count) * 4u + 32u;
    plan.status = Status::Ready;
    return plan;
}

// Reserve only reachable demand. The old allocation remains charged while
// reserve() copies it, and the complete GPU payload needs its own grant.
inline size_t gpu_paint_compact_display_growth_capacity(
    size_t capacity, size_t required, size_t limit, size_t element_bytes,
    uint64_t retained_host_bytes, uint64_t host_limit_bytes,
    uint64_t other_gpu_bytes, uint64_t gpu_limit_bytes) noexcept
{
    if (capacity > limit || required > limit || element_bytes == 0u ||
        retained_host_bytes > host_limit_bytes ||
        other_gpu_bytes > gpu_limit_bytes)
        return 0u;
    if (required <= capacity)
        return capacity;
    const uint64_t host_remaining = host_limit_bytes - retained_host_bytes;
    if (host_remaining < 32u) return 0u;
    const uint64_t host_capacity = (host_remaining - 32u) / element_bytes;
    const uint64_t gpu_capacity = (gpu_limit_bytes - other_gpu_bytes) / element_bytes;
    const size_t allocation_capacity =
        (std::numeric_limits<size_t>::max() - 32u) / element_bytes;
    const size_t growth = std::max<size_t>(4096u, capacity / 2u);
    const size_t preferred = std::max(required,
        capacity > limit - std::min(limit, growth) ? limit : capacity + growth);
    // Spend the remaining admitted growth in one reserve. Falling back to
    // required would repeatedly copy a large vector for every next Page node.
    const uint64_t admitted = std::min({uint64_t(preferred), host_capacity,
        gpu_capacity, uint64_t(allocation_capacity)});
    return admitted >= required ? static_cast<size_t>(admitted) : 0u;
}

} // namespace Slic3r::GUI
#endif
