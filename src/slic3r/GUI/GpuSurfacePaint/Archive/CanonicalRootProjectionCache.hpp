#ifndef slic3r_GUI_CanonicalRootProjectionCache_hpp_
#define slic3r_GUI_CanonicalRootProjectionCache_hpp_

#include "WorkingPageArchive.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintCompatibilityMaterialization.hpp"
#include <type_traits>
#include <map>
#include <mutex>

namespace Slic3r::GUI {

using GpuPaintRootProjectionNode = SurfacePaintCompatibilityRootNode;
static_assert(std::is_standard_layout<GpuPaintRootProjectionNode>::value &&
    std::is_trivially_copyable<GpuPaintRootProjectionNode>::value,
    "root projections must remain a plain non-owning encoder input");
namespace root_projection_layout_detail {
// Preserve the original POD's ABI on every supported target, including targets
// whose uint64_t alignment differs from the Windows x64 development machine.
struct PreviousNodeLayout {
    uint16_t level = 0u;
    uint64_t child_path = 0u;
    uint32_t kind = 0u;
    uint32_t state = UINT32_MAX;
};
static_assert(sizeof(GpuPaintRootProjectionNode) == sizeof(PreviousNodeLayout) &&
    alignof(GpuPaintRootProjectionNode) == alignof(PreviousNodeLayout) &&
    offsetof(GpuPaintRootProjectionNode, level) == offsetof(PreviousNodeLayout, level) &&
    offsetof(GpuPaintRootProjectionNode, child_path) == offsetof(PreviousNodeLayout, child_path) &&
    offsetof(GpuPaintRootProjectionNode, kind) == offsetof(PreviousNodeLayout, kind) &&
    offsetof(GpuPaintRootProjectionNode, state) == offsetof(PreviousNodeLayout, state) &&
    std::is_same<decltype(GpuPaintRootProjectionNode::level), decltype(PreviousNodeLayout::level)>::value &&
    std::is_same<decltype(GpuPaintRootProjectionNode::child_path), decltype(PreviousNodeLayout::child_path)>::value &&
    std::is_same<decltype(GpuPaintRootProjectionNode::kind), decltype(PreviousNodeLayout::kind)>::value &&
    std::is_same<decltype(GpuPaintRootProjectionNode::state), decltype(PreviousNodeLayout::state)>::value,
    "the existing root projection layout and scalar types must not change");
}

// Optional CPU root results shared by one immutable canonical-source lineage.
// Every dependency is weak: a small result cannot retain an archive, a Page
// block, the source hierarchy, or another revision. All lineages together have
// a 32 MiB cap, including conservatively charged entry/container metadata.
// Calls are CPU-only and run on the materialization worker, never on mouse-up.
class GpuPaintCanonicalRootProjectionCache {
public:
    static constexpr uint64_t budget_bytes = 32ull << 20u;
    static constexpr size_t max_entries = 4096u;

    GpuPaintCanonicalRootProjectionCache() { charge(overhead_bytes); }
    ~GpuPaintCanonicalRootProjectionCache() { clear(); uncharge(overhead_bytes); }
    GpuPaintCanonicalRootProjectionCache(const GpuPaintCanonicalRootProjectionCache&) = delete;
    GpuPaintCanonicalRootProjectionCache& operator=(const GpuPaintCanonicalRootProjectionCache&) = delete;

    bool find(const GpuPaintWorkingPageArchive& archive, const GpuPaintArchiveRoot& root,
              SurfacePaintHostVector<GpuPaintRootProjectionNode>& out,
              size_t scratch_limit, uint64_t& reused_nodes)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto found = m_entries.find(root.facet);
        if (found == m_entries.end()) return false;
        auto& entry = *found->second;
        // Digest is a diagnostic guard, not the reuse proof. Exact node words
        // and every transitive immutable payload owner must also match.
        if (entry.node != root.node || entry.digest != root.logical_digest ||
            entry.source_page_capacity != archive.source_page_capacity ||
            !matches_dependencies(entry, archive, root)) return false;
        if (entry.nodes.size() > scratch_limit) return false;
        out.assign(entry.nodes.begin(), entry.nodes.end());
        reused_nodes = entry.nodes.size();
        touch(entry);
        return true;
    }

    bool insert(const GpuPaintWorkingPageArchive& archive, const GpuPaintArchiveRoot& root,
                const SurfacePaintHostVector<GpuPaintRootProjectionNode>& nodes,
                bool allow_evict = true) noexcept
    {
        // Uniform roots have no expensive physical traversal to reuse.
        if ((root.node[1] & 7u) != 3u || !root.blocks || root.blocks->empty() || nodes.empty()) return false;
        const uint64_t dependency_bytes = uint64_t(root.blocks->size()) * sizeof(Dependency);
        const uint64_t node_bytes = uint64_t(nodes.size()) * sizeof(GpuPaintRootProjectionNode);
        const uint64_t bytes = entry_overhead_bytes + dependency_bytes + node_bytes;
        if (bytes > budget_bytes - overhead_bytes) return false;
        const auto rejections = surface_paint_host_memory_thread_rejections();
        try {
            std::lock_guard<std::mutex> lock(m_mutex);
            const auto old = m_entries.find(root.facet);
            if (old != m_entries.end()) erase(old);
            // A whole-model scan must not flush the previous scan's useful
            // fragments before it reaches them. Only directed prewarm may evict.
            if (!allow_evict && (m_entries.size() >= max_entries || !budget_available(bytes))) return false;
            while (!m_entries.empty() &&
                   (m_entries.size() >= max_entries || !budget_available(bytes))) evict_oldest();
            charge(bytes); // Includes allocation overlap; failures leave no entry.
            struct ChargeRollback {
                uint64_t bytes;
                ~ChargeRollback() { if (bytes) uncharge(bytes); }
            } rollback{bytes};
            auto entry = std::make_unique<Entry>();
            entry->facet = root.facet;
            entry->node = root.node;
            entry->digest = root.logical_digest;
            entry->source_page_capacity = archive.source_page_capacity;
            entry->nodes.assign(nodes.begin(), nodes.end());
            entry->dependencies.reserve(root.blocks->size());
            for (const auto reference : *root.blocks) {
                Dependency dependency;
                dependency.block = reference.block;
                if (reference.block < archive.blocks.size() && archive.blocks[reference.block]) {
                    dependency.kind = Dependency::Raw;
                    dependency.raw = archive.blocks[reference.block];
                } else if (reference.block < archive.cold_blocks.size() && archive.cold_blocks[reference.block]) {
                    dependency.kind = Dependency::Cold;
                    dependency.cold = archive.cold_blocks[reference.block];
                } else if (archive.canonical_source && reference.block < archive.canonical_live_blocks.size() &&
                           archive.canonical_live_blocks[reference.block]) {
                    dependency.kind = Dependency::Lazy;
                    dependency.source = archive.canonical_source;
                } else return false;
                entry->dependencies.push_back(std::move(dependency));
            }
            // Standard vector capacity need not equal the requested count.
            // Charge any implementation-specific spare capacity as well.
            const uint64_t actual = entry_overhead_bytes +
                uint64_t(entry->nodes.capacity()) * sizeof(GpuPaintRootProjectionNode) +
                uint64_t(entry->dependencies.capacity()) * sizeof(Dependency);
            if (actual > bytes) { charge(actual - bytes); rollback.bytes = actual; }
            entry->bytes = actual;
            Entry* added = entry.get();
            m_entries.emplace(root.facet, std::move(entry));
            touch(*added);
            rollback.bytes = 0u;
            m_retained += actual;
            return true;
        } catch (...) {
            // Optional retention never changes the producer's failure cause.
            surface_paint_host_memory_thread_rejections() = rejections;
            return false;
        }
    }

    void clear() noexcept
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        while (!m_entries.empty()) erase(m_entries.begin());
    }
    uint64_t retained_bytes() const noexcept
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return overhead_bytes + m_retained;
    }
    static uint64_t globally_retained_bytes() noexcept { return global().used.load(std::memory_order_relaxed); }

private:
    struct Dependency {
        enum Kind { Raw, Cold, Lazy } kind = Raw;
        uint32_t block = 0u;
        std::weak_ptr<const GpuPaintWorkingPageArchive::Block> raw;
        std::weak_ptr<const GpuPaintColdArchiveBlock> cold;
        std::weak_ptr<const CanonicalPageSource> source;
    };
    struct Entry {
        GpuPaintArchiveNode node{};
        GpuPaintCanonicalRootDigest digest;
        uint32_t source_page_capacity = 0u;
        std::vector<GpuPaintRootProjectionNode> nodes;
        std::vector<Dependency> dependencies;
        uint64_t bytes = 0u;
        uint32_t facet = 0u;
        Entry* previous = nullptr;
        Entry* next = nullptr;
    };
    // std::map node/control-block allocator overhead is conservatively included.
    static constexpr uint64_t entry_overhead_bytes = sizeof(Entry) + 256u;
    static constexpr uint64_t overhead_bytes = 512u;
    struct Global { std::atomic<uint64_t> used{0u}; };
    static Global& global() noexcept { static Global value; return value; }
    // Global optional owners are independent of a producer TLS quota. Evicting
    // an older result must not release an allocation into the new quota.
    struct IndependentScope {
        SurfacePaintHostMemoryScope* saved = surface_paint_host_memory_scope();
        IndependentScope() { surface_paint_host_memory_scope() = nullptr; }
        ~IndependentScope() { surface_paint_host_memory_scope() = saved; }
    };
    static bool budget_available(uint64_t bytes) noexcept
    {
        const uint64_t used = global().used.load(std::memory_order_relaxed);
        return bytes <= budget_bytes && used <= budget_bytes - bytes;
    }
    static void charge(uint64_t bytes)
    {
        uint64_t used = global().used.load(std::memory_order_relaxed);
        do {
            if (bytes > budget_bytes || used > budget_bytes - bytes) throw std::bad_alloc();
        } while (!global().used.compare_exchange_weak(used, used + bytes, std::memory_order_relaxed));
        try {
            IndependentScope scope;
            surface_paint_host_memory().acquire(size_t(bytes), SurfacePaintHostMemoryKind::Scratch);
        } catch (...) { global().used.fetch_sub(bytes, std::memory_order_relaxed); throw; }
    }
    static void uncharge(uint64_t bytes) noexcept
    {
        IndependentScope scope;
        surface_paint_host_memory().release(size_t(bytes), SurfacePaintHostMemoryKind::Scratch);
        global().used.fetch_sub(bytes, std::memory_order_relaxed);
    }
    static bool matches_dependencies(const Entry& entry, const GpuPaintWorkingPageArchive& archive,
                                     const GpuPaintArchiveRoot& root)
    {
        // lock() may briefly become the last strong owner of an obsolete
        // payload while another worker retires it. Its destruction belongs to
        // the persistent owner ledger, never the caller's scratch quota.
        IndependentScope independent;
        if (!root.blocks || root.blocks->size() != entry.dependencies.size()) return false;
        for (size_t i = 0u; i < entry.dependencies.size(); ++i) {
            const auto& dependency = entry.dependencies[i];
            const uint32_t block = dependency.block;
            if ((*root.blocks)[i].block != block) return false;
            if (dependency.kind == Dependency::Raw) {
                const auto owner = dependency.raw.lock();
                if (!owner || block >= archive.blocks.size() || owner != archive.blocks[block]) return false;
            } else if (dependency.kind == Dependency::Cold) {
                const auto owner = dependency.cold.lock();
                if (!owner || (block < archive.blocks.size() && archive.blocks[block]) ||
                    block >= archive.cold_blocks.size() || owner != archive.cold_blocks[block]) return false;
            } else {
                const auto owner = dependency.source.lock();
                if (!owner || owner != archive.canonical_source ||
                    (block < archive.blocks.size() && archive.blocks[block]) ||
                    (block < archive.cold_blocks.size() && archive.cold_blocks[block]) ||
                    block >= archive.canonical_live_blocks.size() || !archive.canonical_live_blocks[block]) return false;
            }
        }
        return true;
    }
    using Entries = std::map<uint32_t, std::unique_ptr<Entry>>;
    void erase(Entries::iterator entry) noexcept
    {
        // An expired weak dependency can own the last allocator-backed
        // shared_ptr control block from an earlier archive/worker. Isolate the
        // complete entry destruction, not only our manual cache charge.
        IndependentScope independent;
        const uint64_t bytes = entry->second->bytes;
        unlink(*entry->second);
        m_entries.erase(entry);
        m_retained -= bytes;
        uncharge(bytes);
    }
    void evict_oldest() noexcept
    {
        erase(m_entries.find(m_oldest->facet));
    }
    void unlink(Entry& entry) noexcept
    {
        if (entry.previous) entry.previous->next = entry.next;
        else if (m_oldest == &entry) m_oldest = entry.next;
        if (entry.next) entry.next->previous = entry.previous;
        else if (m_newest == &entry) m_newest = entry.previous;
        entry.previous = entry.next = nullptr;
    }
    void touch(Entry& entry) noexcept
    {
        unlink(entry);
        entry.previous = m_newest;
        if (m_newest) m_newest->next = &entry;
        else m_oldest = &entry;
        m_newest = &entry;
    }
    mutable std::mutex m_mutex;
    Entries m_entries;
    Entry* m_oldest = nullptr;
    Entry* m_newest = nullptr;
    uint64_t m_retained = 0u;
};

} // namespace Slic3r::GUI
#endif
