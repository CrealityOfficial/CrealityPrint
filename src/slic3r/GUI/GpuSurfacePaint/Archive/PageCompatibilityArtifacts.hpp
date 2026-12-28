#ifndef slic3r_GUI_PageCompatibilityArtifacts_hpp_
#define slic3r_GUI_PageCompatibilityArtifacts_hpp_

#include "WorkingPageArchive.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintCompatibilityMaterialization.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <map>
#include <mutex>

namespace Slic3r::GUI {

// Derived packed root output only. Page/history remain authoritative. Payload
// is charged by the core encoded owner; our process cap also includes every
// retired entry still leased by a reader, and our own conservative metadata.
class GpuPaintPageCompatibilityArtifacts {
public:
    static constexpr uint64_t limit_bytes = 256ull << 20u;
    static constexpr size_t max_entries = 262144u;
    static constexpr size_t admission_scan_limit = 64u;
    struct Options {
        uint64_t maximum_bytes = limit_bytes;
        size_t maximum_entries = max_entries;
    };
    enum class AdmissionPolicy { PreserveResident, ValueAware };
    enum class AdmissionOutcome {
        NotCalled, Stored, ExactReused, InvalidInput, DependencyRejected,
        OversizedRejected, EntryLimitRejected, CapacityRejected, PoolRejected,
        AllocationRejected, ValueRejected
    };
    struct AdmissionReport {
        AdmissionOutcome outcome = AdmissionOutcome::NotCalled;
        uint64_t requested_bytes = 0u, cost_nodes = 0u, candidate_examined = 0u;
        uint64_t evicted_roots = 0u, evicted_nodes = 0u, evicted_charged_bytes = 0u;
        uint64_t leased_candidate_skipped = 0u;
    };
    struct Stats {
        uint64_t entry_count = 0u, resident_bytes = 0u, resident_nodes = 0u;
        uint64_t retained_bytes = 0u, retained_nodes = 0u, payload_bytes = 0u, metadata_bytes = 0u;
        uint64_t process_retained_bytes = 0u, maximum_bytes = 0u, maximum_entries = 0u;
        uint64_t hits = 0u, missing_roots = 0u, proof_mismatch_roots = 0u;
        uint64_t stored_roots = 0u, stored_nodes = 0u, exact_reused = 0u;
        uint64_t invalid_rejected = 0u, dependency_rejected = 0u, oversized_rejected = 0u;
        uint64_t entry_limit_rejected = 0u, capacity_rejected = 0u, pool_rejected = 0u;
        uint64_t allocation_rejected = 0u, value_rejected = 0u, candidate_examined = 0u;
        uint64_t evicted_roots = 0u, evicted_nodes = 0u, evicted_charged_bytes = 0u;
        uint64_t leased_candidate_skipped = 0u, pruned_roots = 0u, pruned_nodes = 0u, pruned_charged_bytes = 0u;
    };
    struct PruneReport {
        uint64_t next_facet = 0u, examined = 0u, pruned_roots = 0u, pruned_nodes = 0u, pruned_charged_bytes = 0u;
        bool done = false, cancelled = false;
    };
    GpuPaintPageCompatibilityArtifacts() : GpuPaintPageCompatibilityArtifacts(Options{}) {}
    explicit GpuPaintPageCompatibilityArtifacts(const Options& options)
        : m_maximum_bytes(std::min(options.maximum_bytes, limit_bytes)),
          m_maximum_entries(std::min(options.maximum_entries, max_entries)),
          m_accounting(std::make_shared<Accounting>()) {}
private:
    // Survives the cache only while a retired entry is leased. This small scalar
    // owner has no Page/cache back-reference and keeps local test quotas exact.
    struct Accounting {
        std::atomic<uint64_t> bytes{0u}, nodes{0u}, payload{0u}, metadata{0u};
    };
    struct Dependency {
        enum Kind { Raw, Cold, Lazy } kind = Raw;
        uint32_t block = 0u;
        std::weak_ptr<const GpuPaintWorkingPageArchive::Block> raw;
        const GpuPaintWorkingPageArchive::Block* raw_address = nullptr;
        std::weak_ptr<const GpuPaintColdArchiveBlock> cold;
        std::weak_ptr<const CanonicalPageSource> source;
    };
    struct Entry {
        uint32_t facet = 0u, source_capacity = 0u, source_roots = 0u;
        std::weak_ptr<const CanonicalPageSource> source_lineage;
        std::weak_ptr<const uint8_t> origin_token;
        GpuPaintArchiveNode words{};
        GpuPaintCanonicalRootDigest digest;
        std::vector<Dependency> dependencies;
        std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot> encoded;
        std::shared_ptr<SurfacePaintCompatibilityEncodedMemoryLease> metadata_lease;
        uint64_t charged = 0u, metadata = 0u, cost_nodes = 0u;
        Entry* previous = nullptr;
        Entry* next = nullptr;
    };
    struct IndependentScope {
        SurfacePaintHostMemoryScope* saved = surface_paint_host_memory_scope();
        IndependentScope() { surface_paint_host_memory_scope() = nullptr; }
        ~IndependentScope() { surface_paint_host_memory_scope() = saved; }
    };
    static std::atomic<uint64_t>& process_bytes() noexcept {
        static std::atomic<uint64_t> bytes{0u}; return bytes;
    }
    static bool reserve_global(uint64_t bytes) noexcept {
        auto used = process_bytes().load(std::memory_order_relaxed);
        do {
            if (bytes > limit_bytes || used > limit_bytes - bytes) return false;
        } while (!process_bytes().compare_exchange_weak(used, used + bytes, std::memory_order_relaxed));
        return true;
    }
    static bool matches(const Entry& e, const GpuPaintWorkingPageArchive& a,
                        const GpuPaintArchiveRoot& root) {
        IndependentScope independent;
        if (e.words != root.node || e.digest != root.logical_digest ||
            e.source_capacity != a.source_page_capacity || e.source_roots != a.source_root_count ||
            e.source_lineage.owner_before(a.canonical_source) || a.canonical_source.owner_before(e.source_lineage) ||
            e.source_lineage.lock() != a.canonical_source ||
            e.origin_token.owner_before(a.canonical_origin_token) || a.canonical_origin_token.owner_before(e.origin_token) ||
            !root.blocks ||
            e.dependencies.size() != root.blocks->size()) return false;
        for (size_t i = 0u; i < e.dependencies.size(); ++i) {
            const auto& d = e.dependencies[i];
            if ((*root.blocks)[i].block != d.block) return false;
            if (d.kind == Dependency::Raw) {
                if (d.block < a.blocks.size() && a.blocks[d.block]) {
                    if (d.raw_address != a.blocks[d.block].get() || d.raw.owner_before(a.blocks[d.block]) ||
                        a.blocks[d.block].owner_before(d.raw)) return false;
                } else if (d.block >= a.cold_blocks.size() || !a.cold_blocks[d.block] ||
                           !a.cold_blocks[d.block]->verified_exact_raw_origin(d.raw, d.raw_address)) return false;
            } else if (d.kind == Dependency::Cold) {
                const auto owner = d.cold.lock();
                if (!owner || (d.block < a.blocks.size() && a.blocks[d.block]) ||
                    d.block >= a.cold_blocks.size() || a.cold_blocks[d.block] != owner) return false;
            } else {
                const auto owner = d.source.lock();
                if (!owner || owner != a.canonical_source ||
                    (d.block < a.blocks.size() && a.blocks[d.block]) ||
                    (d.block < a.cold_blocks.size() && a.cold_blocks[d.block]) ||
                    d.block >= a.canonical_live_blocks.size() || !a.canonical_live_blocks[d.block]) return false;
            }
        }
        return true;
    }
    using Entries = std::map<uint32_t, std::shared_ptr<Entry>>;
    void unlink(Entry& e) noexcept {
        if (e.previous) e.previous->next = e.next; else m_oldest = e.next;
        if (e.next) e.next->previous = e.previous; else m_newest = e.previous;
        e.previous = e.next = nullptr;
    }
    void touch(Entry& e) noexcept {
        if (&e == m_newest) return;
        if (e.previous || e.next || m_oldest == &e) unlink(e);
        e.previous = m_newest;
        if (m_newest) m_newest->next = &e; else m_oldest = &e;
        m_newest = &e;
    }
    void erase(Entries::iterator it) noexcept {
        m_stats.resident_bytes -= it->second->charged;
        m_stats.resident_nodes -= it->second->encoded->source_node_count();
        unlink(*it->second); m_entries.erase(it);
    }
    void prune(Entries::iterator it) noexcept {
        ++m_stats.pruned_roots;
        m_stats.pruned_nodes += it->second->encoded->source_node_count();
        m_stats.pruned_charged_bytes += it->second->charged;
        erase(it);
    }
    bool reserve(uint64_t bytes) noexcept {
        auto used = m_accounting->bytes.load(std::memory_order_relaxed);
        do {
            if (bytes > m_maximum_bytes || used > m_maximum_bytes - bytes) return false;
        } while (!m_accounting->bytes.compare_exchange_weak(used, used + bytes, std::memory_order_relaxed));
        if (reserve_global(bytes)) return true;
        m_accounting->bytes.fetch_sub(bytes, std::memory_order_relaxed); return false;
    }
    static uint64_t conversion_cost(const GpuPaintArchiveRoot& root, uint64_t nodes) noexcept {
        uint64_t pages = 0u;
        if (root.blocks) for (const auto& dependency : *root.blocks) {
            if (dependency.page_visits > (UINT64_MAX - 1u) / 4u - pages) return UINT64_MAX;
            pages += dependency.page_visits;
        }
        // A folded/default output may have zero nodes yet save substantial
        // verified Page traversal. Cost affects admission only, never proof.
        return std::max(nodes, 4u * pages + 1u);
    }
    static bool density_better(uint64_t cost, uint64_t bytes, uint64_t old_cost, uint64_t old_bytes) noexcept {
        return bytes && old_bytes && static_cast<long double>(cost) / bytes >
            1.25L * static_cast<long double>(old_cost) / old_bytes;
    }
public:
    class Lease {
        friend class GpuPaintPageCompatibilityArtifacts;
        std::shared_ptr<const Entry> m_entry;
    public:
        explicit operator bool() const noexcept { return bool(m_entry); }
        const SurfacePaintCompatibilityEncodedRoot& encoded() const { return *m_entry->encoded; }
    };
    static uint64_t globally_retained_bytes() noexcept {
        return process_bytes().load(std::memory_order_relaxed);
    }
    Stats stats() const noexcept {
        std::lock_guard<std::mutex> lock(m_mutex);
        Stats result = m_stats;
        result.entry_count = m_entries.size();
        result.retained_bytes = m_accounting->bytes.load(std::memory_order_relaxed);
        result.retained_nodes = m_accounting->nodes.load(std::memory_order_relaxed);
        result.payload_bytes = m_accounting->payload.load(std::memory_order_relaxed);
        result.metadata_bytes = m_accounting->metadata.load(std::memory_order_relaxed);
        result.process_retained_bytes = globally_retained_bytes();
        result.maximum_bytes = m_maximum_bytes; result.maximum_entries = m_maximum_entries;
        return result;
    }
    Lease find(const GpuPaintWorkingPageArchive& archive, const GpuPaintArchiveRoot& root) {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto found = m_entries.find(root.facet);
        if (found == m_entries.end()) { ++m_stats.missing_roots; return {}; }
        if (!matches(*found->second, archive, root)) {
            ++m_stats.proof_mismatch_roots; prune(found); return {};
        }
        ++m_stats.hits; touch(*found->second);
        Lease result; result.m_entry = found->second; return result;
    }
    void forget_mismatch(const GpuPaintWorkingPageArchive& archive, uint32_t facet) {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto found = m_entries.find(facet);
        if (found != m_entries.end()) {
            const auto* current = archive.root(facet);
            if (!current || !matches(*found->second, archive, *current)) prune(found);
        }
    }
    PruneReport prune_mismatches(const GpuPaintWorkingPageArchive& archive, uint64_t cursor_facet = 0u,
        size_t max_visits = 4096u, const std::atomic<bool>* cancel = nullptr) {
        PruneReport report; report.next_facet = cursor_facet;
        while (report.examined < max_visits) {
            if (cancel && cancel->load(std::memory_order_relaxed)) { report.cancelled = true; break; }
            std::lock_guard<std::mutex> lock(m_mutex);
            if (report.next_facet > UINT32_MAX) { report.done = true; break; }
            const auto found = m_entries.lower_bound(uint32_t(report.next_facet));
            if (found == m_entries.end()) { report.done = true; break; }
            report.next_facet = uint64_t(found->first) + 1u; ++report.examined;
            const auto* current = archive.root(found->first);
            if (!current || !matches(*found->second, archive, *current)) {
                ++report.pruned_roots; report.pruned_nodes += found->second->encoded->source_node_count();
                report.pruned_charged_bytes += found->second->charged; prune(found);
            }
        }
        return report;
    }
    // Worker-only pressure recovery. Retiring an entry never revokes an
    // existing reader lease. Its two quota charges remain until the actual
    // last owner releases it, so leased retirement cannot report freed bytes.
    uint64_t release_for_pressure() noexcept {
        uint64_t released = 0u;
        size_t remaining = 0u;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            remaining = m_entries.size();
        }
        while (remaining--) {
            std::shared_ptr<Entry> retired;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (!m_oldest) break;
                const auto found = m_entries.find(m_oldest->facet);
                retired = found->second;
                erase(found);
            }
            const uint64_t releasable = retired.use_count() == 1u ?
                retired->metadata_lease->bytes() + (retired->encoded.use_count() == 1u ?
                    retired->encoded->capacity_bytes() : 0u) : 0u;
            const auto before = SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes();
            {
                IndependentScope independent;
                retired.reset();
            }
            const auto after = SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes();
            // Concurrent producers may consume reclaimed room immediately.
            // Report conservatively, and never credit another thread's release
            // beyond this entry's actually releasable allocation ownership.
            released += std::min(releasable, before > after ? before - after : 0u);
        }
        return released;
    }
    bool remember(const GpuPaintWorkingPageArchive& archive, const GpuPaintArchiveRoot& root,
        std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot> encoded, bool allow_eviction = false,
        AdmissionPolicy policy = AdmissionPolicy::PreserveResident, AdmissionReport* out_report = nullptr) noexcept {
        AdmissionReport report;
        const auto rejection_start = surface_paint_host_memory_thread_rejections();
        try {
            std::lock_guard<std::mutex> lock(m_mutex);
            const auto reject = [&](AdmissionOutcome outcome) {
                report.outcome = outcome;
                switch (outcome) {
                case AdmissionOutcome::InvalidInput: ++m_stats.invalid_rejected; break;
                case AdmissionOutcome::DependencyRejected: ++m_stats.dependency_rejected; break;
                case AdmissionOutcome::OversizedRejected: ++m_stats.oversized_rejected; break;
                case AdmissionOutcome::EntryLimitRejected: ++m_stats.entry_limit_rejected; break;
                case AdmissionOutcome::CapacityRejected: ++m_stats.capacity_rejected; break;
                case AdmissionOutcome::PoolRejected: ++m_stats.pool_rejected; break;
                case AdmissionOutcome::AllocationRejected: ++m_stats.allocation_rejected; break;
                case AdmissionOutcome::ValueRejected: ++m_stats.value_rejected; break;
                default: break;
                }
                if (out_report) *out_report = report;
                return false;
            };
            if (!encoded || (root.node[1] & 7u) != 3u || !root.blocks || root.blocks->empty())
                return reject(AdmissionOutcome::InvalidInput);
            if (root.blocks->size() > 4096u) return reject(AdmissionOutcome::DependencyRejected);
            const auto old = m_entries.find(root.facet);
            if (old != m_entries.end()) {
                if (matches(*old->second, archive, root)) {
                    ++m_stats.exact_reused; touch(*old->second);
                    report.outcome = AdmissionOutcome::ExactReused;
                    if (out_report) *out_report = report; return true;
                }
                prune(old);
            }
            const uint64_t requested_metadata = sizeof(Entry) + 256u +
                uint64_t(root.blocks->size()) * sizeof(Dependency);
            const uint64_t requested_charge = requested_metadata + encoded->capacity_bytes();
            report.requested_bytes = requested_charge;
            report.cost_nodes = conversion_cost(root, encoded->source_node_count());
            if (requested_charge > m_maximum_bytes) return reject(AdmissionOutcome::OversizedRejected);
            const auto room = [&] {
                return m_entries.size() < m_maximum_entries &&
                    m_accounting->bytes.load(std::memory_order_relaxed) <= m_maximum_bytes - requested_charge &&
                    globally_retained_bytes() <= limit_bytes - requested_charge;
            };
            if (!room() && allow_eviction) {
                std::array<Entries::iterator, admission_scan_limit> candidates;
                size_t count = 0u;
                uint64_t unleased_bytes = 0u;
                for (auto* current = m_oldest; current && report.candidate_examined < admission_scan_limit;
                        current = current->next) {
                    ++report.candidate_examined; ++m_stats.candidate_examined;
                    const auto found = m_entries.find(current->facet);
                    if (found->second.use_count() != 1u) {
                        ++report.leased_candidate_skipped; ++m_stats.leased_candidate_skipped; continue;
                    }
                    unleased_bytes += current->charged;
                    if (policy == AdmissionPolicy::ValueAware &&
                        !density_better(report.cost_nodes, requested_charge, current->cost_nodes, current->charged)) continue;
                    candidates[count++] = found;
                }
                if (policy == AdmissionPolicy::ValueAware) std::sort(candidates.begin(), candidates.begin() + count,
                    [](const auto& lhs, const auto& rhs) {
                        const auto& a = *lhs->second; const auto& b = *rhs->second;
                        return static_cast<long double>(a.cost_nodes) / a.charged <
                               static_cast<long double>(b.cost_nodes) / b.charged;
                    });
                uint64_t reclaimed = 0u;
                size_t victims = 0u;
                const auto local_used = m_accounting->bytes.load(std::memory_order_relaxed);
                const auto global_used = globally_retained_bytes();
                const auto sufficient = [&] {
                    return m_entries.size() - victims < m_maximum_entries &&
                        local_used - std::min(local_used, reclaimed) <= m_maximum_bytes - requested_charge &&
                        global_used - std::min(global_used, reclaimed) <= limit_bytes - requested_charge;
                };
                while (victims < count && !sufficient()) reclaimed += candidates[victims++]->second->charged;
                if (!sufficient()) {
                    const bool value_limited = policy == AdmissionPolicy::ValueAware && unleased_bytes > reclaimed;
                    return reject(value_limited ? AdmissionOutcome::ValueRejected :
                        (m_entries.size() >= m_maximum_entries ? AdmissionOutcome::EntryLimitRejected : AdmissionOutcome::CapacityRejected));
                }
                // Plan first: a bounded scan that cannot make room never evicts
                // useful roots. Live reader leases remain charged and untouched.
                for (size_t i = 0u; i < victims; ++i) {
                    ++report.evicted_roots;
                    report.evicted_nodes += candidates[i]->second->encoded->source_node_count();
                    report.evicted_charged_bytes += candidates[i]->second->charged;
                    erase(candidates[i]);
                }
                m_stats.evicted_roots += report.evicted_roots; m_stats.evicted_nodes += report.evicted_nodes;
                m_stats.evicted_charged_bytes += report.evicted_charged_bytes;
            }
            if (m_entries.size() >= m_maximum_entries) return reject(AdmissionOutcome::EntryLimitRejected);
            if (!reserve(requested_charge)) return reject(AdmissionOutcome::CapacityRejected);
            struct Reservation {
                uint64_t bytes;
                std::shared_ptr<Accounting> accounting;
                ~Reservation() { if (bytes) {
                    process_bytes().fetch_sub(bytes, std::memory_order_relaxed);
                    accounting->bytes.fetch_sub(bytes, std::memory_order_relaxed);
                } }
            } reservation{requested_charge, m_accounting};
            // Persistent metadata and every old/new/leased payload remain in
            // both hard limits. The producer's transient scope stays separate.
            IndependentScope independent;
            auto metadata_lease = SurfacePaintCompatibilityEncodedMemoryLease::try_acquire(requested_metadata);
            if (!metadata_lease) return reject(AdmissionOutcome::PoolRejected);
            auto e = std::make_unique<Entry>();
            e->facet = root.facet; e->words = root.node; e->digest = root.logical_digest;
            e->source_capacity = archive.source_page_capacity; e->source_roots = archive.source_root_count;
            e->source_lineage = archive.canonical_source; e->origin_token = archive.canonical_origin_token;
            e->encoded = std::move(encoded); e->metadata_lease = std::move(metadata_lease); e->cost_nodes = report.cost_nodes;
            e->dependencies.reserve(root.blocks->size());
            for (const auto ref : *root.blocks) {
                Dependency d; d.block = ref.block;
                if (ref.block < archive.blocks.size() && archive.blocks[ref.block]) {
                    d.kind = Dependency::Raw; d.raw = archive.blocks[ref.block];
                    d.raw_address = archive.blocks[ref.block].get();
                } else if (ref.block < archive.cold_blocks.size() && archive.cold_blocks[ref.block]) {
                    d.kind = Dependency::Cold; d.cold = archive.cold_blocks[ref.block];
                } else if (archive.canonical_source && ref.block < archive.canonical_live_blocks.size() &&
                           archive.canonical_live_blocks[ref.block]) {
                    d.kind = Dependency::Lazy; d.source = archive.canonical_source;
                } else return reject(AdmissionOutcome::DependencyRejected);
                e->dependencies.push_back(std::move(d));
            }
            e->metadata = sizeof(Entry) + 256u + uint64_t(e->dependencies.capacity()) * sizeof(Dependency);
            e->charged = e->metadata + e->encoded->capacity_bytes();
            if (e->charged > requested_charge) {
                const auto extra = e->charged - requested_charge;
                if (!reserve(extra)) return reject(AdmissionOutcome::CapacityRejected);
                reservation.bytes += extra;
                if (!e->metadata_lease->try_resize(e->metadata)) return reject(AdmissionOutcome::PoolRejected);
            }
            m_accounting->nodes.fetch_add(e->encoded->source_node_count(), std::memory_order_relaxed);
            m_accounting->payload.fetch_add(e->encoded->capacity_bytes(), std::memory_order_relaxed);
            m_accounting->metadata.fetch_add(e->metadata, std::memory_order_relaxed);
            Entry* raw = e.release();
            reservation.bytes = 0u; // A throwing shared_ptr constructor calls its deleter.
            const auto accounting = m_accounting;
            std::shared_ptr<Entry> shared(raw, [accounting](Entry* item) {
                IndependentScope independent;
                const auto charged = item->charged, nodes = item->encoded->source_node_count();
                const auto payload = item->encoded->capacity_bytes(), metadata = item->metadata;
                delete item;
                process_bytes().fetch_sub(charged, std::memory_order_relaxed);
                accounting->bytes.fetch_sub(charged, std::memory_order_relaxed);
                accounting->nodes.fetch_sub(nodes, std::memory_order_relaxed);
                accounting->payload.fetch_sub(payload, std::memory_order_relaxed);
                accounting->metadata.fetch_sub(metadata, std::memory_order_relaxed);
            });
            auto added = m_entries.emplace(root.facet, std::move(shared));
            touch(*added.first->second);
            m_stats.resident_bytes += raw->charged; m_stats.resident_nodes += raw->encoded->source_node_count();
            ++m_stats.stored_roots; m_stats.stored_nodes += raw->encoded->source_node_count();
            report.outcome = AdmissionOutcome::Stored; if (out_report) *out_report = report;
            return true;
        } catch (...) {
            surface_paint_host_memory_thread_rejections() = rejection_start;
            std::lock_guard<std::mutex> lock(m_mutex); ++m_stats.allocation_rejected;
            report.outcome = AdmissionOutcome::AllocationRejected; if (out_report) *out_report = report;
            return false;
        }
    }
    // Scheduling hint only. A new immutable revision may rotate its explicit
    // root scan here, but must still prove every cache hit with find().
    size_t priority_root_hint() const noexcept { return m_priority_root_hint.load(std::memory_order_relaxed); }
    void set_priority_root_hint(size_t index) noexcept { m_priority_root_hint.store(index, std::memory_order_relaxed); }
    void collect_facets(SurfacePaintHostVector<uint32_t>& out, size_t maximum = 4096u) const {
        std::lock_guard<std::mutex> lock(m_mutex);
        out.clear(); out.reserve(std::min({maximum, size_t(4096u), m_entries.size()}));
        for (const auto& item : m_entries) {
            if (out.size() >= std::min(maximum, size_t(4096u))) break;
            out.push_back(item.first);
        }
    }
private:
    std::mutex mutable m_mutex;
    const uint64_t m_maximum_bytes;
    const size_t m_maximum_entries;
    std::shared_ptr<Accounting> m_accounting;
    Stats m_stats;
    Entries m_entries;
    std::atomic<size_t> m_priority_root_hint{0u};
    Entry* m_oldest = nullptr;
    Entry* m_newest = nullptr;
};
} // namespace Slic3r::GUI
#endif
