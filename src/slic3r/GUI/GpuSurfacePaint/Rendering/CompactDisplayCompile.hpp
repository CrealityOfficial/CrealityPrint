#ifndef slic3r_GUI_CompactDisplayCompile_hpp_
#define slic3r_GUI_CompactDisplayCompile_hpp_
#include "CompactDisplayReuse.hpp"
#include "../Archive/CanonicalPageSource.hpp"
#include "CompactGroupDedup.hpp"
#include "CompactSubdivision.hpp"
#include "CompactDisplayPreparationPolicy.hpp"
#include <cstring>
#include "libslic3r/SurfacePaint/SurfacePaintTypes.hpp"
namespace Slic3r::GUI {
static_assert(kCompactDisplayRootWindowWords == GpuPaintCompactGroupDedup::root_word_limit,
    "Streaming root workspace must match the deduplicator scratch bound");
inline bool read_compact_display_node(
    GpuPaintArchiveReadCursor& reader,
    const GpuPaintArchiveNode& node,
    uint32_t depth,
    uint32_t& max_material,
    GpuPaintArchivePage& page,
    bool& branch,
    const std::atomic<bool>& cancelled,
    uint64_t& visited,
    const char*& failure_reason)
{
    if ((++visited & 4095u) == 0u &&
        cancelled.load(std::memory_order_relaxed)) {
        failure_reason = "cancelled";
        return false;
    }
    if (depth > 30u) { failure_reason = "depth_limit"; return false; }
    const uint32_t kind = node[1] & 7u;
    if (!gpu_paint_sparse_node_tag_valid(node[1])) { failure_reason = "invalid_node_subdivision"; return false; }
    branch = kind == 3u;
    if (kind == 1u) {
        if (node[0] > kSurfacePaintMaterialCount ||
            node[2] != UINT32_MAX || node[3] != 0u) {
            failure_reason = "invalid_uniform_node";
            return false;
        }
        max_material = std::max(max_material, node[0]);
        return true;
    }
    if (kind != 3u ||
        node[0] != uint32_t(SurfacePaintState::Invalid) ||
        node[2] == UINT32_MAX || node[3] == 0u) {
        failure_reason = "invalid_branch_node";
        return false;
    }
    if (!reader.read_page(node[2], page)) {
        failure_reason = "page_read_failed";
        return false;
    }
    if (page[17] != node[3] || (page[18] & 7u) != 3u || page[19] != 0u) {
        failure_reason = "page_generation_or_header";
        return false;
    }
    if (!gpu_paint_archive_padding_valid(page, gpu_paint_sparse_subdivision(node[1]))) {
        failure_reason = "invalid_page_padding";
        return false;
    }
    return true;
}

// Every reserve credits the old capacity until the replacement allocation
// completes. The tracked allocator independently enforces global/TLS quotas.
inline bool ensure_compact_display_capacity(SurfacePaintHostVector<uint32_t>& words,
    size_t required, size_t word_limit,
    const GpuPaintCompactDisplayStreamingPlan* plan, const char*& failure_reason)
{
    if (required > word_limit) { failure_reason = "word_limit"; return false; }
    if (required <= words.capacity()) return true;
    if (!plan || !plan->admitted() || plan->work_word_limit != word_limit) {
        failure_reason = "physical_count_mismatch"; return false;
    }
    const uint64_t old_charge = uint64_t(words.capacity()) * sizeof(uint32_t) +
        (words.capacity() ? 32u : 0u);
    if (old_charge > UINT64_MAX - plan->fixed_host_bytes) {
        failure_reason = "compact_growth_overflow"; return false;
    }
    const auto capacity = gpu_paint_compact_display_growth_capacity(words.capacity(),
        required, word_limit, sizeof(uint32_t), plan->fixed_host_bytes + old_charge,
        plan->host_limit_bytes, 0u, UINT64_MAX);
    if (capacity < required) { failure_reason = "compact_growth_host_limit"; return false; }
    try { words.reserve(capacity); }
    catch (const SurfacePaintHostMemoryScopeExceeded&) {
        failure_reason = "private_host_limit"; return false;
    } catch (const SurfacePaintHostMemoryExceeded&) {
        failure_reason = "shared_host_limit"; return false;
    } catch (const std::bad_alloc&) {
        failure_reason = "allocation_failed"; return false;
    }
    return true;
}

inline bool append_compact_display_node(
    GpuPaintArchiveReadCursor& reader, const GpuPaintArchiveNode& node,
    uint32_t depth, SurfacePaintHostVector<uint32_t>& words,
    size_t word_limit, uint32_t& token, uint32_t& max_material,
    const std::atomic<bool>& cancelled, uint64_t& visited,
    const char*& failure_reason,
    const GpuPaintCompactDisplayStreamingPlan* growth_plan = nullptr)
{
    GpuPaintArchivePage page;
    bool branch = false;
    if (!read_compact_display_node(reader, node, depth, max_material,
            page, branch, cancelled, visited, failure_reason)) return false;
    if (!branch) { token = node[0]; return true; }
    if (words.size() > word_limit || word_limit - words.size() < 4u) {
        failure_reason = "physical_count_mismatch";
        return false;
    }
    if (!ensure_compact_display_capacity(words, words.size() + 4u,
            word_limit, growth_plan, failure_reason)) return false;
    const uint32_t group = static_cast<uint32_t>(words.size() / 4u);
    words.resize(words.size() + 4u);
    token = GpuPaintCompactGroupDedup::branch_bit | group;
    const auto split = gpu_paint_sparse_subdivision(node[1]);
    gpu_paint_compact_pad_row(words.data() + size_t(group) * 4u, split);
    for (uint32_t child = 0u; child < surface_paint_subdivision_child_count(split); ++child) {
        const size_t offset = size_t(child) * 4u;
        const GpuPaintArchiveNode child_node{{
            page[offset], page[offset + 1u],
            page[offset + 2u], page[offset + 3u]}};
        uint32_t child_token = UINT32_MAX;
        if (!append_compact_display_node(reader, child_node, depth + 1u,
                words, word_limit, child_token, max_material,
                cancelled, visited, failure_reason, growth_plan))
            return false;
        words[size_t(group) * 4u + child] = child_token;
    }
    return true;
}


// This complete mixed-root path is shared by the renderer and CPU regression.
// Raw callers reserve before entry; streaming callers grow within an exact quota.
// No CPU Page mirror is retained.
struct GpuPaintCompactDisplayCompile {
    enum class Result { Complete, Failed, Cancelled };
    using Roots = GpuPaintCompactDisplayReuse::Roots;
    using Words = GpuPaintCompactDisplayReuse::Words;
    static bool select_reused(const GpuPaintWorkingPageArchive& archive,
        const GpuPaintWorkingPageArchive& previous, const GpuPaintCompactDisplayReuse& seed,
        uint64_t groups, const std::atomic<bool>& cancelled, Roots& selected,
        uint64_t& reusable_groups)
    {
        reusable_groups = 0u;
        for (size_t i = 0u; i < archive.roots.size(); ++i) {
            if ((i & 4095u) == 0u && cancelled.load(std::memory_order_relaxed)) return false;
            const auto& root = archive.roots[i];
            uint32_t token = UINT32_MAX;
            if ((root.node[1] & 7u) != 3u || !seed.token(root.facet, token) ||
                !GpuPaintCompactDisplayReuse::same_root(previous, archive, root)) continue;
            uint64_t visits = 0u;
            for (const auto ref : *root.blocks) {
                if (ref.page_visits > groups - std::min(groups, visits)) {
                    selected.clear(); reusable_groups = 0u; return true;
                }
                visits += ref.page_visits;
            }
            if (visits > groups - std::min(groups, reusable_groups)) {
                selected.clear(); reusable_groups = 0u; return true;
            }
            reusable_groups += visits;
            selected.push_back({uint32_t(i), token});
        }
        return true;
    }

    static Result compile(const GpuPaintWorkingPageArchive& archive,
        GpuPaintArchiveReadCursor& reader, const GpuPaintCompactDisplayReuse* seed,
        const Roots& reused, uint64_t reused_groups, uint64_t groups,
        size_t mixed_count, size_t word_limit, Words& words, Roots& roots,
        uint32_t& max_material, GpuPaintCompactGroupDedup* dedup,
        const std::atomic<bool>& cancelled, uint64_t& visited,
        uint64_t& physical_words, const char*& failure_reason,
        const GpuPaintCompactDisplayStreamingPlan* growth_plan = nullptr)
    {
        if (groups > UINT64_MAX / 4u || reused_groups > groups ||
            (growth_plan && (!growth_plan->admitted() ||
             growth_plan->word_limit != word_limit || growth_plan->mixed_root_count != mixed_count))) {
            failure_reason = "invalid_streaming_plan"; return Result::Failed;
        }
        const size_t work_word_limit = growth_plan ? growth_plan->work_word_limit : word_limit;
        physical_words = reused_groups * 4u;
        size_t reuse_cursor = 0u;
        if (!reused.empty()) {
            if (!seed || seed->words().size() > word_limit) {
                failure_reason = "compact_seed_limit"; return Result::Failed;
            }
            if (!ensure_compact_display_capacity(words, seed->words().size(),
                    work_word_limit, growth_plan, failure_reason)) return Result::Failed;
            words.insert(words.end(), seed->words().begin(), seed->words().end());
            if (dedup) {
                const auto status = dedup->seed_groups(words, cancelled);
                if (status == GpuPaintCompactGroupDedup::Result::Cancelled) return Result::Cancelled;
                if (status != GpuPaintCompactGroupDedup::Result::Complete) {
                    failure_reason = "compact_seed_invalid"; return Result::Failed;
                }
            }
        }
        for (size_t i = 0u; i < archive.roots.size(); ++i) {
            if ((i & 4095u) == 0u && cancelled.load(std::memory_order_relaxed)) return Result::Cancelled;
            const auto& root = archive.roots[i];
            if ((root.node[1] & 7u) != 3u) continue;
            uint32_t token = UINT32_MAX;
            if (roots.size() == mixed_count) {
                failure_reason = "physical_count_mismatch"; return Result::Failed;
            }
            if (reuse_cursor < reused.size() && reused[reuse_cursor][0] == i) {
                roots.push_back({root.facet, reused[reuse_cursor++][1]});
                continue;
            }
            const size_t first_word = words.size();
            // Canonical direct encoding needs one full raw root, never the
            // whole archive. Its exact dependency visits bound that temporary.
            auto direct = reader.append_canonical_compact_root(root, words,
                growth_plan ? std::min(words.capacity(), work_word_limit) : word_limit, token, max_material,
                cancelled, failure_reason);
            if (growth_plan && direct == GpuPaintCanonicalCompactStatus::Failed &&
                std::strcmp(failure_reason, "physical_count_mismatch") == 0) {
                if (words.size() != first_word) {
                    failure_reason = "canonical_compact_non_atomic_failure"; return Result::Failed;
                }
                uint64_t root_groups = 0u;
                if (!root.blocks) { failure_reason = "missing_root_visits"; return Result::Failed; }
                for (const auto& block : *root.blocks) {
                    if (block.page_visits > groups - std::min(groups, root_groups)) {
                        failure_reason = "physical_count_mismatch"; return Result::Failed;
                    }
                    root_groups += block.page_visits;
                }
                if (root_groups > (work_word_limit - std::min(work_word_limit, first_word)) / 4u ||
                    !ensure_compact_display_capacity(words, first_word + size_t(root_groups * 4u),
                        work_word_limit, growth_plan, failure_reason)) return Result::Failed;
                failure_reason = "none";
                direct = reader.append_canonical_compact_root(root, words, std::min(words.capacity(), work_word_limit),
                    token, max_material, cancelled, failure_reason);
            }
            if (direct == GpuPaintCanonicalCompactStatus::Failed ||
                (direct == GpuPaintCanonicalCompactStatus::NotApplicable &&
                !append_compact_display_node(reader, root.node, 0u, words, work_word_limit,
                    token, max_material, cancelled, visited, failure_reason, growth_plan))) return Result::Failed;
            const size_t appended_words = words.size() - first_word;
            const uint64_t physical_word_limit = groups * 4u;
            if (physical_words > physical_word_limit || appended_words > physical_word_limit - physical_words) {
                failure_reason = "physical_count_mismatch"; return Result::Failed;
            }
            physical_words += appended_words;
            if (dedup) {
                const auto status = dedup->compact_root(words, first_word, token, cancelled);
                if (status == GpuPaintCompactGroupDedup::Result::Cancelled) return Result::Cancelled;
                if (status == GpuPaintCompactGroupDedup::Result::Invalid) {
                    failure_reason = "compact_group_relocation"; return Result::Failed;
                }
            }
            if (growth_plan && words.size() > word_limit) {
                failure_reason = "word_limit"; return Result::Failed;
            }
            roots.push_back({root.facet, token});
        }
        if (physical_words != groups * 4u || roots.size() != mixed_count || reuse_cursor != reused.size()) {
            failure_reason = "physical_count_mismatch"; return Result::Failed;
        }
        return Result::Complete;
    }
};
} // namespace Slic3r::GUI
#endif
