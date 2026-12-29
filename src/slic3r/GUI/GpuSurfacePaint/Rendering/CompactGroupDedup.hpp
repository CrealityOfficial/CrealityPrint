#ifndef slic3r_GUI_CompactGroupDedup_hpp_
#define slic3r_GUI_CompactGroupDedup_hpp_

#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include "CompactSubdivision.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace Slic3r::GUI {

// Only display tokens are shared. The immutable Page tree, facet identities and
// every lookup level remain unchanged; hash collisions always compare all words.
class GpuPaintCompactGroupDedup {
public:
    static constexpr uint32_t branch_bit = kGpuPaintCompactBranchBit;
    static constexpr size_t table_slots = size_t(1u) << 18u;
    static constexpr size_t root_word_limit = size_t(1u) << 20u;
    static constexpr uint64_t scratch_limit_bytes =
        (table_slots + root_word_limit + root_word_limit / 4u) * sizeof(uint32_t) + 96u;
    enum class Result { Complete, Skipped, Invalid, Cancelled };

    bool initialize(size_t slots = table_slots) noexcept
    {
        if (slots == 0u || slots > table_slots || (slots & (slots - 1u)) != 0u) return false;
        try {
            m_table.assign(slots, UINT32_MAX);
            m_root.reserve(root_word_limit);
            m_relocated.reserve(root_word_limit / 4u);
            return true;
        } catch (...) {
            release();
            return false;
        }
    }

    // Seed the exact four-token table from an already verified display pool.
    // Existing tokens keep their indices, including large roots skipped by the
    // per-root deduplicator; only subsequently compiled local trees relocate.
    Result seed_groups(const SurfacePaintHostVector<uint32_t>& words,
        const std::atomic<bool>& cancelled) noexcept
    {
        if (m_table.empty() || (words.size() & 3u) != 0u) return Result::Invalid;
        if (words.size() / 4u > branch_bit) return Result::Invalid;
        for (size_t group = 0u; group < words.size() / 4u; ++group) {
            if ((group & 4095u) == 0u && cancelled.load(std::memory_order_relaxed))
                return Result::Cancelled;
            SurfacePaintSubdivision split;
            if (!gpu_paint_compact_row_subdivision(words.data() + group * 4u, split, uint32_t(words.size()/4u)))
                return Result::Invalid;
            uint32_t hash = 2166136261u;
            for (size_t child = 0u; child < 4u; ++child) {
                const uint32_t token = words[group * 4u + child];
                hash = (hash ^ token) * 16777619u;
                hash ^= hash >> 16u;
            }
            m_table[hash & (m_table.size() - 1u)] = uint32_t(group);
        }
        return Result::Complete;
    }

    void release() noexcept
    {
        SurfacePaintHostVector<uint32_t>().swap(m_table);
        SurfacePaintHostVector<uint32_t>().swap(m_root);
        SurfacePaintHostVector<uint32_t>().swap(m_relocated);
    }

    Result compact_root(SurfacePaintHostVector<uint32_t>& words, size_t first_word,
        uint32_t& root_token, const std::atomic<bool>& cancelled) noexcept
    {
        if (m_table.empty()) return Result::Skipped;
        if ((first_word & 3u) != 0u || (words.size() & 3u) != 0u || first_word > words.size())
            return Result::Invalid;
        const size_t root_words = words.size() - first_word;
        if (root_words > root_word_limit) { ++skipped_roots; return Result::Skipped; }
        const size_t first_group = first_word / 4u, groups = root_words / 4u;
        const size_t end_group = first_group + groups;
        if (groups == 0u || end_group > branch_bit ||
            (root_token & branch_bit) == 0u ||
            (root_token & ~branch_bit) < first_group || (root_token & ~branch_bit) >= end_group)
            return Result::Invalid;

        // Both archive compilers write parents before children. Verify this
        // complete local relocation contract before changing any output token.
        for (size_t group = first_group; group < end_group; ++group) {
            if ((group & 4095u) == 0u && cancelled.load(std::memory_order_relaxed))
                return Result::Cancelled;
            SurfacePaintSubdivision split;
            if (!gpu_paint_compact_row_subdivision(words.data() + group * 4u, split, uint32_t(end_group)))
                return Result::Invalid;
            for (size_t child = 0u; child < surface_paint_subdivision_child_count(split); ++child) {
                const uint32_t token = words[group * 4u + child];
                if ((token & branch_bit) && (token & ~branch_bit) <= group) return Result::Invalid;
            }
        }
        m_root.resize(root_words);
        std::copy(words.begin() + first_word, words.end(), m_root.begin());
        m_relocated.resize(groups);
        const size_t root_index = (root_token & ~branch_bit) - first_group;
        words.resize(first_word);
        for (size_t remaining = groups; remaining != 0u; --remaining) {
            const size_t local_group = remaining - 1u;
            if ((local_group & 4095u) == 0u && cancelled.load(std::memory_order_relaxed))
                return Result::Cancelled;
            std::array<uint32_t, 4u> children;
            uint32_t hash = 2166136261u;
            for (size_t child = 0u; child < 4u; ++child) {
                uint32_t token = m_root[local_group * 4u + child];
                if ((token & branch_bit) != 0u)
                    token = branch_bit | m_relocated[(token & ~branch_bit) - first_group];
                children[child] = token;
                hash = (hash ^ token) * 16777619u;
                hash ^= hash >> 16u;
            }
            uint32_t& cached = m_table[hash & (m_table.size() - 1u)];
            if (cached != UINT32_MAX && size_t(cached) * 4u + 4u <= words.size() &&
                std::equal(children.begin(), children.end(), words.begin() + size_t(cached) * 4u)) {
                m_relocated[local_group] = cached;
                ++reused_groups;
            } else {
                cached = uint32_t(words.size() / 4u);
                m_relocated[local_group] = cached;
                words.insert(words.end(), children.begin(), children.end());
            }
        }
        root_token = branch_bit | m_relocated[root_index];
        physical_groups += groups;
        ++processed_roots;
        return Result::Complete;
    }

    uint64_t physical_groups = 0u, reused_groups = 0u;
    uint64_t processed_roots = 0u, skipped_roots = 0u;

private:
    SurfacePaintHostVector<uint32_t> m_table, m_root, m_relocated;
};

} // namespace Slic3r::GUI
#endif
