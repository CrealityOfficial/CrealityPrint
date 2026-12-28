#ifndef slic3r_GUI_GpuPaintFillContourCache_hpp_
#define slic3r_GUI_GpuPaintFillContourCache_hpp_

#include "libslic3r/Point.hpp"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

namespace Slic3r::GUI {

struct GpuPaintFillContourSliceResult {
    size_t visited_nodes = 0u;
    bool complete = false;
};

// Continue across many small blocks within one GUI slice. The callback owns
// exact traversal and returns the next node; no live data crosses threads.
// A deeply subdivided source root is atomic, so the deadline is deliberately
// soft. Checking every 64 nodes avoids a clock query for every ordinary facet.
template<class VisitNode, class Clock>
GpuPaintFillContourSliceResult gpu_paint_fill_contour_slice(
    uint32_t& cursor, VisitNode&& visit, Clock&& clock, uint64_t budget_us = 2000u)
{
    const uint64_t started = clock();
    GpuPaintFillContourSliceResult result;
    while (cursor != std::numeric_limits<uint32_t>::max()) {
        cursor = visit(cursor);
        ++result.visited_nodes;
        if ((result.visited_nodes & 63u) == 0u && clock() - started >= budget_us)
            break;
    }
    result.complete = cursor == std::numeric_limits<uint32_t>::max();
    return result;
}

// Owner-thread only, with no GL dependency or metadata allocation. Callers must
// establish an exact, unclipped GPU selection before looking up a contour, and
// clear this cache on CPU fallback, deactivation or failed freshness checks.
class GpuPaintFillContourCache {
public:
    using Edges = std::vector<Vec2i32>;
    static constexpr size_t max_entries = 4u;
    static constexpr uint32_t invalid_component = std::numeric_limits<uint32_t>::max();
    static constexpr uint64_t default_byte_budget = uint64_t(16u) << 20u;

    struct Key {
        std::shared_ptr<const uint8_t> topology_owner;
        uint64_t content_revision = 0u;
        uint32_t component = invalid_component;
    };
    struct Value {
        Edges edges;
        uint64_t selected_roots = 0u;
    };

    GpuPaintFillContourCache() = default;
    GpuPaintFillContourCache(const GpuPaintFillContourCache&) = delete;
    GpuPaintFillContourCache& operator=(const GpuPaintFillContourCache&) = delete;

    // The dynamic budget counts actual edge-vector capacities, including spare
    // capacity and empty results. Fixed slots do not allocate metadata. Limits
    // may shrink immediately; zero entries or bytes disables/releases the cache.
    void set_limits(size_t entries, uint64_t bytes) noexcept
    {
        m_entry_limit = std::min(entries, max_entries);
        m_byte_budget = bytes;
        if (m_entry_limit == 0u || m_byte_budget == 0u) {
            clear();
            return;
        }
        while (m_size != 0u && (m_size > m_entry_limit || m_owned_bytes > m_byte_budget))
            evict_lru();
    }

    // A new graph identity or content revision releases every old component,
    // preventing reuse across recolors, history changes and topology rebuilds.
    const Value* find(const Key& key) noexcept
    {
        if (!use_epoch(key))
            return nullptr;
        for (size_t i = 0u; i < m_size; ++i) {
            const size_t slot = m_lru[i];
            if (m_entries[slot].component == key.component) {
                touch(i);
                return &m_entries[slot].value;
            }
        }
        return nullptr;
    }

    // Consume edges only after admission. Oversized/disabled entries leave the
    // caller's vector intact for an uncached contour. An existing exact key is
    // returned without consuming edges. Empty contours are ordinary hits.
    // Values/edges are never copied. A returned reference remains valid until
    // its entry is evicted, the epoch changes, or clear() is called.
    const Value* store(const Key& key, Edges& edges, uint64_t selected_roots) noexcept
    {
        if (!use_epoch(key))
            return nullptr;
        if (const Value* existing = find(key))
            return existing;
        if (edges.capacity() > std::numeric_limits<uint64_t>::max() / sizeof(Vec2i32))
            return nullptr;
        const uint64_t bytes = uint64_t(edges.capacity()) * sizeof(Vec2i32);
        if (bytes > m_byte_budget)
            return nullptr;
        while (m_size != 0u && (m_size >= m_entry_limit || bytes > m_byte_budget - m_owned_bytes))
            evict_lru();
        for (size_t slot = 0u; slot < max_entries; ++slot) {
            Entry& entry = m_entries[slot];
            if (entry.component != invalid_component)
                continue;
            entry.value.edges.swap(edges);
            entry.value.selected_roots = selected_roots;
            entry.component = key.component;
            m_lru[m_size++] = slot;
            m_owned_bytes += bytes;
            return &entry.value;
        }
        return nullptr;
    }

    void clear() noexcept
    {
        for (Entry& entry : m_entries) {
            Edges().swap(entry.value.edges);
            entry.value.selected_roots = 0u;
            entry.component = invalid_component;
        }
        m_size = 0u;
        m_owned_bytes = 0u;
        m_topology_owner.reset();
        m_content_revision = 0u;
    }

    uint64_t owned_bytes() const noexcept { return m_owned_bytes; }
    size_t entry_count() const noexcept { return m_size; }
    size_t entry_limit() const noexcept { return m_entry_limit; }
    uint64_t byte_budget() const noexcept { return m_byte_budget; }

private:
    struct Entry {
        Value value;
        uint32_t component = invalid_component;
    };
    std::array<Entry, max_entries> m_entries;
    std::array<size_t, max_entries> m_lru{}; // Oldest to newest; slot addresses stay fixed.
    std::shared_ptr<const uint8_t> m_topology_owner;
    uint64_t m_content_revision = 0u;
    uint64_t m_owned_bytes = 0u;
    uint64_t m_byte_budget = default_byte_budget;
    size_t m_size = 0u;
    size_t m_entry_limit = max_entries;

    bool use_epoch(const Key& key) noexcept
    {
        if (m_entry_limit == 0u || m_byte_budget == 0u || !key.topology_owner ||
            key.content_revision == 0u || key.component == invalid_component) {
            clear();
            return false;
        }
        if (m_topology_owner != key.topology_owner || m_content_revision != key.content_revision) {
            clear();
            m_topology_owner = key.topology_owner;
            m_content_revision = key.content_revision;
        }
        return true;
    }

    void touch(size_t position) noexcept
    {
        const size_t slot = m_lru[position];
        for (size_t i = position + 1u; i < m_size; ++i)
            m_lru[i - 1u] = m_lru[i];
        m_lru[m_size - 1u] = slot;
    }

    void evict_lru() noexcept
    {
        Entry& entry = m_entries[m_lru[0]];
        m_owned_bytes -= uint64_t(entry.value.edges.capacity()) * sizeof(Vec2i32);
        Edges().swap(entry.value.edges);
        entry.value.selected_roots = 0u;
        entry.component = invalid_component;
        for (size_t i = 1u; i < m_size; ++i)
            m_lru[i - 1u] = m_lru[i];
        --m_size;
    }
};

} // namespace Slic3r::GUI
#endif
