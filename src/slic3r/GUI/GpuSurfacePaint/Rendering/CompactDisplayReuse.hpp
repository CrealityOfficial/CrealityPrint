#ifndef slic3r_GUI_CompactDisplayReuse_hpp_
#define slic3r_GUI_CompactDisplayReuse_hpp_

#include "../Archive/WorkingPageArchive.hpp"
#include <algorithm>
#include <mutex>

namespace Slic3r::GUI {

// Only the encoded display survives upload, never a decoded Page/Store mirror.
// The process cap includes active outputs and every worker lease during replacement.
class GpuPaintCompactDisplayReuse {
public:
    static constexpr uint64_t process_limit_bytes = 32ull << 20u;
    using Roots = SurfacePaintHostVector<std::array<uint32_t, 2>>;
    using Words = SurfacePaintHostVector<uint32_t>;

    static std::shared_ptr<const GpuPaintCompactDisplayReuse> create(
        const std::shared_ptr<const GpuPaintWorkingPageArchive>& archive,
        Roots& roots, Words& words, uint32_t max_material) noexcept
    {
        if (roots.capacity() > process_limit_bytes / 8u || words.capacity() > process_limit_bytes / 4u) return {};
        const uint64_t bytes = overhead_bytes + sizeof(GpuPaintWorkingPageArchive) + 64u +
            uint64_t(roots.capacity()) * 8u +
            uint64_t(words.capacity()) * 4u + (roots.capacity() ? 32u : 0u) +
            (words.capacity() ? 32u : 0u);
        if (!archive || bytes > process_limit_bytes) return {};
        uint64_t used = process_bytes().load(std::memory_order_relaxed);
        do {
            if (used > process_limit_bytes - bytes) return {};
        } while (!process_bytes().compare_exchange_weak(used, used + bytes,
            std::memory_order_relaxed));
        IndependentScope independent;
        const uint64_t rejections = surface_paint_host_memory_thread_rejections();
        bool attached = false;
        try {
            auto out = std::shared_ptr<GpuPaintCompactDisplayReuse>(new GpuPaintCompactDisplayReuse);
            // Existing vectors remain charged by their real allocators. Charge
            // only this object's/control block's conservative extra overhead.
            surface_paint_host_memory().acquire(size_t(overhead_bytes), SurfacePaintHostMemoryKind::Scratch);
            out->m_bytes = bytes;
            attached = true;
            out->m_archive = archive;
            out->m_max_material = max_material;
            std::sort(roots.begin(), roots.end(), [](const auto& a, const auto& b) { return a[0] < b[0]; });
            out->m_roots = std::move(roots);
            out->m_words = std::move(words);
            return out;
        } catch (...) {
            if (!attached) process_bytes().fetch_sub(bytes, std::memory_order_relaxed);
            surface_paint_host_memory_thread_rejections() = rejections;
            return {};
        }
    }

    ~GpuPaintCompactDisplayReuse()
    {
        // Last weak control blocks and tracked vector payloads may retire on a
        // different producer thread. Their charges belong to no private scope.
        IndependentScope independent;
        Roots().swap(m_roots);
        Words().swap(m_words);
        m_archive.reset();
        if (m_bytes) {
            surface_paint_host_memory().release(size_t(overhead_bytes), SurfacePaintHostMemoryKind::Scratch);
            process_bytes().fetch_sub(m_bytes, std::memory_order_relaxed);
        }
    }
    const Roots& roots() const noexcept { return m_roots; }
    const Words& words() const noexcept { return m_words; }
    uint64_t retained_bytes() const noexcept { return m_bytes; }
    uint32_t max_material() const noexcept { return m_max_material; }
    static uint64_t globally_retained_bytes() noexcept { return process_bytes().load(std::memory_order_relaxed); }

    std::shared_ptr<const GpuPaintWorkingPageArchive> source() const noexcept
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_archive.lock();
    }
    // The caller supplies the already committed, exact same-value cold proof.
    // Owner-kind comparisons for later revisions are never relaxed here.
    bool rebind_cold(const std::shared_ptr<const GpuPaintWorkingPageArchive>& before,
        const std::shared_ptr<const GpuPaintWorkingPageArchive>& after) const noexcept
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!before || !after || m_archive.lock() != before || after->cold_origin.lock() != before ||
            after->revision != before->revision || after->source_root_count != before->source_root_count ||
            after->source_page_capacity != before->source_page_capacity ||
            after->page_semantic_tree != before->page_semantic_tree ||
            after->canonical_source != before->canonical_source) return false;
        IndependentScope independent;
        m_archive = after;
        return true;
    }

    bool token(uint32_t facet, uint32_t& out) const noexcept
    {
        const auto found = std::lower_bound(m_roots.begin(), m_roots.end(), facet,
            [](const auto& root, uint32_t value) { return root[0] < value; });
        if (found == m_roots.end() || (*found)[0] != facet) return false;
        out = (*found)[1];
        return (out & 0x80000000u) != 0u &&
            uint64_t(out & 0x7fffffffu) * 4u < m_words.size();
    }

    static bool same_root(const GpuPaintWorkingPageArchive& previous,
        const GpuPaintWorkingPageArchive& current, const GpuPaintArchiveRoot& root) noexcept
    {
        if (previous.source_root_count != current.source_root_count ||
            previous.source_page_capacity != current.source_page_capacity || !root.blocks)
            return false;
        const uint32_t index = previous.root_offset(root.facet);
        if (index >= previous.roots.size()) return false;
        const auto& old = previous.roots[index];
        if (old.facet != root.facet || old.node != root.node ||
            old.logical_digest != root.logical_digest || !old.blocks ||
            old.blocks->size() != root.blocks->size()) return false;
        for (size_t i = 0u; i < root.blocks->size(); ++i) {
            const auto a = (*old.blocks)[i], b = (*root.blocks)[i];
            if (a.block != b.block || a.page_visits != b.page_visits) return false;
            const uint32_t block = a.block;
            const auto raw = block < previous.blocks.size() ? previous.blocks[block] : nullptr;
            const auto next_raw = block < current.blocks.size() ? current.blocks[block] : nullptr;
            if (raw || next_raw) { if (!raw || raw != next_raw) return false; continue; }
            const auto cold = block < previous.cold_blocks.size() ? previous.cold_blocks[block] : nullptr;
            const auto next_cold = block < current.cold_blocks.size() ? current.cold_blocks[block] : nullptr;
            if (cold || next_cold) { if (!cold || cold != next_cold) return false; continue; }
            if (!previous.canonical_source || previous.canonical_source != current.canonical_source ||
                block >= previous.canonical_live_blocks.size() || !previous.canonical_live_blocks[block] ||
                block >= current.canonical_live_blocks.size() || !current.canonical_live_blocks[block])
                return false;
        }
        return !root.blocks->empty();
    }

private:
    struct IndependentScope {
        SurfacePaintHostMemoryScope* saved = surface_paint_host_memory_scope();
        IndependentScope() { surface_paint_host_memory_scope() = nullptr; }
        ~IndependentScope() { surface_paint_host_memory_scope() = saved; }
    };
    static constexpr uint64_t overhead_bytes = 512u;
    static std::atomic<uint64_t>& process_bytes() noexcept { static std::atomic<uint64_t> bytes{0u}; return bytes; }
    GpuPaintCompactDisplayReuse() = default;
    mutable std::mutex m_mutex;
    mutable std::weak_ptr<const GpuPaintWorkingPageArchive> m_archive;
    Roots m_roots;
    Words m_words;
    uint64_t m_bytes = 0u;
    uint32_t m_max_material = 0u;
};

} // namespace Slic3r::GUI
#endif
