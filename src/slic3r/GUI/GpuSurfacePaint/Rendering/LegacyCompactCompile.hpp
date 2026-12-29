#ifndef slic3r_GUI_LegacyCompactCompile_hpp_
#define slic3r_GUI_LegacyCompactCompile_hpp_

// Exact legacy annotation -> display roots/groups. No GL, owner, worker or
// admission publisher. Flat-fit output retains its original byte ordering.
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintTypes.hpp"
#include "CompactGroupDedup.hpp"
#include "CompactDisplayPreparationPolicy.hpp"
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>

namespace Slic3r::GUI {
namespace legacy_compact_compile_detail {
constexpr uint32_t kBranchBit = 0x80000000u;
constexpr size_t kSegmentWordLimit = size_t(128u) << 20u;
constexpr size_t kGroupWordLimit = 2u * kSegmentWordLimit;

inline bool add_groups(uint64_t& groups, uint64_t amount) noexcept
{
    if (amount > UINT64_MAX - groups) return false;
    groups += amount;
    return true;
}

// Only the dense cold root array and the existing bounded dedup workspace
// contribute fixed bytes. Old vector capacity is still live during reserve.
struct LegacyCompactGrowth {
    size_t word_limit = 0u, work_word_limit = 0u;
    uint64_t fixed_host_bytes = 0u, host_limit_bytes = 0u;

    bool ensure(SurfacePaintHostVector<uint32_t>& words, size_t required,
        const char*& failure) const
    {
        if (required > work_word_limit) { failure = "word_limit"; return false; }
        if (required <= words.capacity()) return true;
        const uint64_t old_charge = uint64_t(words.capacity()) * sizeof(uint32_t) +
            (words.capacity() ? 32u : 0u);
        if (old_charge > UINT64_MAX - fixed_host_bytes) {
            failure = "compact_growth_overflow"; return false;
        }
        const size_t capacity = gpu_paint_compact_display_growth_capacity(
            words.capacity(), required, work_word_limit, sizeof(uint32_t),
            fixed_host_bytes + old_charge, host_limit_bytes, 0u, UINT64_MAX);
        if (capacity < required) { failure = "compact_growth_host_limit"; return false; }
        try { words.reserve(capacity); }
        catch (const SurfacePaintHostMemoryScopeExceeded&) {
            failure = "private_host_limit"; return false;
        } catch (const SurfacePaintHostMemoryExceeded&) {
            failure = "shared_host_limit"; return false;
        } catch (const std::bad_alloc&) {
            failure = "allocation_failed"; return false;
        }
        return true;
    }
};

template<class Data>
struct LegacyCompactParser {
    const Data& data;
    SurfacePaintHostVector<uint32_t>* groups;
    const std::atomic<bool>& cancelled;
    size_t cursor = 0u, end = 0u;
    uint64_t visited = 0u, group_count = 0u;
    uint32_t max_material = 0u;
    const char* failure = "invalid_stream";
    uint64_t peak_root_groups = 0u;
    size_t first_word = 0u;
    const LegacyCompactGrowth* growth = nullptr;
    GpuPaintCompactGroupDedup* dedup = nullptr;

    bool nibble(uint32_t& value)
    {
        if (cursor > end || end - cursor < 4u) return false;
        value = 0u;
        for (uint32_t bit = 0u; bit < 4u; ++bit)
            if (data.bitstream[cursor++]) value |= 1u << bit;
        return true;
    }

    bool node(uint32_t depth, uint32_t& token)
    {
        if ((++visited & 4095u) == 0u && cancelled.load(std::memory_order_relaxed)) {
            failure = "cancelled"; return false;
        }
        uint32_t code = 0u;
        if (!nibble(code)) return false;
        if ((code & 3u) == 0u) {
            uint32_t state = code >> 2u;
            if (state == 3u) {
                uint32_t extra = 0u;
                do {
                    if (!nibble(extra) || state > kSurfacePaintMaterialCount - extra) return false;
                    state += extra;
                } while (extra == 15u);
            }
            if (state > kSurfacePaintMaterialCount) { failure = "material_unsupported"; return false; }
            max_material = std::max(max_material, state);
            token = state;
            return true;
        }
        SurfacePaintSubdivision split;
        if (!surface_paint_subdivision_from_selector(code & 3u, code >> 2u, split)) return false;
        if (depth >= 31u) { failure = "tree_limit"; return false; }
        // G is complete source work, never a shared storage address.
        if (!add_groups(group_count, 1u)) { failure = "group_count_overflow"; return false; }
        uint32_t group = 0u;
        if (groups) {
            if (groups->size() / 4u >= kBranchBit) { failure = "tree_limit"; return false; }
            if (growth) {
                if (groups->size() < first_word ||
                    groups->size() - first_word >= GpuPaintCompactGroupDedup::root_word_limit) {
                    failure = "root_window_limit"; return false;
                }
                if (!growth->ensure(*groups, groups->size() + 4u, failure)) return false;
            } else if (groups->size() > groups->capacity() ||
                groups->capacity() - groups->size() < 4u) {
                failure = "count_mismatch"; return false;
            }
            group = uint32_t(groups->size() / 4u);
            groups->resize(groups->size() + 4u);
        }
        token = kBranchBit | group;
        if (groups) gpu_paint_compact_pad_row(groups->data() + size_t(group) * 4u, split);
        for (int child = surface_paint_subdivision_child_count(split) - 1; child >= 0; --child) {
            uint32_t child_token = 0u;
            if (!node(depth + 1u, child_token)) return false;
            if (groups) (*groups)[size_t(group) * 4u + size_t(child)] = child_token;
        }
        return true;
    }

    bool parse(uint32_t source_facets, SurfacePaintHostVector<uint32_t>* roots)
    {
        if (data.triangles_to_split.empty() || data.bitstream.empty() ||
            data.bitstream.size() > size_t(std::numeric_limits<int>::max()) ||
            data.triangles_to_split.front().bitstream_start_idx != 0)
            return false;
        int previous_facet = -1;
        for (size_t i = 0u; i < data.triangles_to_split.size(); ++i) {
            if (cancelled.load(std::memory_order_relaxed)) {
                failure = "cancelled"; return false;
            }
            const auto& entry = data.triangles_to_split[i];
            const int finish = i + 1u < data.triangles_to_split.size() ?
                data.triangles_to_split[i + 1u].bitstream_start_idx : int(data.bitstream.size());
            if (entry.triangle_idx <= previous_facet || entry.triangle_idx < 0 ||
                uint32_t(entry.triangle_idx) >= source_facets ||
                entry.bitstream_start_idx < 0 || finish <= entry.bitstream_start_idx ||
                size_t(finish) > data.bitstream.size()) return false;
            cursor = size_t(entry.bitstream_start_idx); end = size_t(finish);
            first_word = groups ? groups->size() : 0u;
            const uint64_t before_groups = group_count;
            uint32_t token = 0u;
            if (!node(0u, token) || cursor != end) return false;
            peak_root_groups = std::max(peak_root_groups, group_count - before_groups);
            if (dedup && (token & kBranchBit) != 0u) {
                const auto status = dedup->compact_root(*groups, first_word, token, cancelled);
                if (status != GpuPaintCompactGroupDedup::Result::Complete) {
                    failure = status == GpuPaintCompactGroupDedup::Result::Cancelled ?
                        "cancelled" : "dedup_root_invalid";
                    return false;
                }
                if (!growth || groups->size() > growth->word_limit) {
                    failure = "shared_word_limit"; return false;
                }
            }
            if (roots) (*roots)[size_t(entry.triangle_idx)] = token;
            previous_facet = entry.triangle_idx;
        }
        return !cancelled.load(std::memory_order_relaxed);
    }
};

} // namespace legacy_compact_compile_detail

struct GpuPaintLegacyCompactCompileReport {
    uint64_t planned_groups = 0u, planned_gpu_bytes = 0u;
    uint32_t max_material = 0u;
    const char* failure_reason = "none";
    uint64_t stored_groups = 0u;
    bool streaming = false;
};

// host_output_limit is the caller's existing worker quota after owned input.
// The caller retains its SurfacePaintHostMemoryScope and exception handling.
// Failure does not replace either output; no alternate allocation grant exists.
template<class Data>
bool gpu_paint_compile_legacy_compact(const Data& data, uint32_t source_facets,
    const std::atomic<bool>& cancelled, uint64_t host_output_limit,
    uint64_t gpu_output_limit, GpuPaintLegacyCompactCompileReport& out_report,
    SurfacePaintHostVector<uint32_t>& out_roots,
    SurfacePaintHostVector<uint32_t>& out_groups)
{
    using namespace legacy_compact_compile_detail;
    out_report = {};
    LegacyCompactParser<Data> count {data, nullptr, cancelled};
    if (!count.parse(source_facets, nullptr)) {
        out_report.failure_reason = count.failure;
        return false;
    }
    const uint64_t root_bytes = uint64_t(source_facets) * sizeof(uint32_t);
    out_report.planned_groups = count.group_count;
    const bool raw_sizes_valid = count.group_count <= (UINT64_MAX - root_bytes - 64u) / 16u;
    const uint64_t group_bytes = raw_sizes_valid ? count.group_count * 16u : UINT64_MAX;
    const uint64_t raw_gpu_bytes = raw_sizes_valid ?
        root_bytes + std::max<uint64_t>(16u, group_bytes) : UINT64_MAX;
    out_report.planned_gpu_bytes = raw_gpu_bytes;
    const bool flat_fit = raw_sizes_valid && count.group_count <= kGroupWordLimit / 4u &&
        count.group_count <= (std::numeric_limits<size_t>::max() - 32u) / 16u &&
        root_bytes + group_bytes + 64u <= host_output_limit && raw_gpu_bytes <= gpu_output_limit;
    if (flat_fit) {
        // Preserve the original flat parent-first ordering and allocation path.
        SurfacePaintHostVector<uint32_t> roots(source_facets, 0u);
        SurfacePaintHostVector<uint32_t> groups;
        groups.reserve(size_t(count.group_count) * 4u);
        LegacyCompactParser<Data> fill {data, &groups, cancelled};
        if (!fill.parse(source_facets, &roots) ||
            fill.group_count != count.group_count || fill.max_material != count.max_material) {
            out_report.failure_reason = fill.failure;
            return false;
        }
        out_roots = std::move(roots);
        out_groups = std::move(groups);
        out_report.max_material = fill.max_material;
        out_report.stored_groups = count.group_count;
        out_report.failure_reason = "none";
        return true;
    }

    out_report.streaming = true;
    if (root_bytes + 64u > host_output_limit) {
        out_report.failure_reason = "host_plan_rejected"; return false;
    }
    if (root_bytes + 16u > gpu_output_limit) {
        out_report.failure_reason = "gpu_plan_rejected"; return false;
    }
    if (count.peak_root_groups > GpuPaintCompactGroupDedup::root_word_limit / 4u) {
        out_report.failure_reason = "root_window_limit"; return false;
    }
    // Dense roots use 4 bytes each, not the Page compiler's 8-byte mixed rows.
    const uint64_t fixed_host = root_bytes + 32u + GpuPaintCompactGroupDedup::scratch_limit_bytes;
    if (fixed_host > host_output_limit || host_output_limit - fixed_host < 48u) {
        out_report.failure_reason = "host_plan_rejected"; return false;
    }
    const uint64_t allocation_words = (std::numeric_limits<size_t>::max() - 32u) / 4u;
    const uint64_t final_words = std::min({uint64_t(kGroupWordLimit),
        (gpu_output_limit - root_bytes) / 4u, allocation_words}) & ~uint64_t(3u);
    const uint64_t host_words = (host_output_limit - fixed_host - 32u) / 4u;
    const uint64_t work_words = std::min({host_words, allocation_words,
        final_words + GpuPaintCompactGroupDedup::root_word_limit}) & ~uint64_t(3u);
    if (final_words < 4u || work_words < 4u) {
        out_report.failure_reason = "host_plan_rejected"; return false;
    }
    LegacyCompactGrowth growth {size_t(final_words), size_t(work_words), fixed_host, host_output_limit};
    SurfacePaintHostVector<uint32_t> roots(source_facets, 0u);
    SurfacePaintHostVector<uint32_t> groups;
    GpuPaintCompactGroupDedup dedup;
    if (!dedup.initialize()) { out_report.failure_reason = "dedup_workspace_rejected"; return false; }
    LegacyCompactParser<Data> fill {data, &groups, cancelled};
    fill.growth = &growth;
    fill.dedup = &dedup;
    if (!fill.parse(source_facets, &roots) || fill.group_count != count.group_count ||
        fill.max_material != count.max_material || dedup.physical_groups != count.group_count) {
        out_report.failure_reason = fill.failure;
        return false;
    }
    out_report.stored_groups = groups.size() / 4u;
    out_report.planned_gpu_bytes = root_bytes + std::max<uint64_t>(16u, uint64_t(groups.size()) * 4u);
    out_report.max_material = fill.max_material;
    out_roots = std::move(roots);
    out_groups = std::move(groups);
    out_report.failure_reason = "none";
    return true;
}
} // namespace Slic3r::GUI
#endif
