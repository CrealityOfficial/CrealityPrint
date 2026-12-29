// Private implementation included once by SurfacePaintCompatibilityMaterialization.cpp.
namespace {
constexpr uint64_t fragment_cache_process_limit = 32ull << 20;
std::atomic<uint64_t> fragment_cache_process_bytes{0u};

// Cache allocations persist across workers. Their one shared-ledger charge
// must not release allocations from an earlier thread-local preparation scope.
struct FragmentCachePersistentScope {
    SurfacePaintHostMemoryScope* previous = surface_paint_host_memory_scope();
    FragmentCachePersistentScope() { surface_paint_host_memory_scope() = nullptr; }
    ~FragmentCachePersistentScope() { surface_paint_host_memory_scope() = previous; }
};
struct FragmentCacheOptionalRejections {
    uint64_t previous = surface_paint_host_memory_thread_rejections();
    ~FragmentCacheOptionalRejections() { surface_paint_host_memory_thread_rejections() = previous; }
};
struct FragmentCacheAccounting {
    explicit FragmentCacheAccounting(uint64_t maximum) : limit(std::min(maximum, fragment_cache_process_limit)) {}
    const uint64_t limit;
    std::atomic<uint64_t> charged{0u}, hits{0u}, misses{0u};
    std::atomic<uint64_t> retained_roots{0u}, retained_nodes{0u};
    std::atomic<uint64_t> value_evicted_roots{0u}, value_evicted_nodes{0u}, value_rejected_roots{0u};
    std::atomic<uint64_t> audit_retired_roots{0u}, audit_retired_nodes{0u}, audit_retired_bytes{0u};
    std::atomic<uint64_t> audit_active_leases{0u};
};
struct FragmentCacheCharge {
    std::shared_ptr<FragmentCacheAccounting> accounting;
    uint64_t bytes = 0u;
    bool reserved = false, ledger_acquired = false;
    ~FragmentCacheCharge() {
        if (!reserved) return;
        if (ledger_acquired) {
            FragmentCachePersistentScope scope;
            surface_paint_host_memory().release(size_t(bytes), SurfacePaintHostMemoryKind::Scratch);
        }
        accounting->charged.fetch_sub(bytes, std::memory_order_relaxed);
        fragment_cache_process_bytes.fetch_sub(bytes, std::memory_order_relaxed);
    }
};
struct CompatibilityCachedFragment {
    // First member is released last, after its separately owned exact arrays.
    std::shared_ptr<FragmentCacheCharge> charge;
    uint32_t snapshot_version = 0u, facet_count = 0u;
    SurfacePaintState default_state = SurfacePaintState::Unpainted;
    uint64_t node_count = 0u, facet_size = 0u, nibble_size = 0u;
    uint64_t leaf_count = 0u, stitch_count = 0u, proof_hash = 0u;
    uint64_t value_units = 0u;
    SurfacePaintCompatibilityMemoryUsage usage;
    SurfacePaintCompatibilityStateMask state_mask{};
    std::unique_ptr<SurfacePaintHierarchyNodeSnapshot[]> input;
    std::unique_ptr<SurfacePaintCompatibilityFacet[]> facets;
    std::unique_ptr<uint8_t[]> nibbles;
};
}

struct SurfacePaintCompatibilityFragmentCache::Impl {
    explicit Impl(uint64_t maximum) : accounting(std::make_shared<FragmentCacheAccounting>(maximum)) {}
    std::shared_ptr<FragmentCacheAccounting> accounting;
    std::mutex mutex;
    using Key = std::tuple<uint32_t, uint32_t, uint8_t, uint32_t, uint32_t, uint64_t>;
    using Entries = std::list<std::shared_ptr<const CompatibilityCachedFragment>>;
    Entries entries;
    std::map<Key, Entries::iterator> index;
    struct Rank {
        uint64_t work = 0u, bytes = 1u;
        Key key;
    };
    struct RankLess {
        bool operator()(const Rank& a, const Rank& b) const noexcept {
            const uint64_t left = a.work * b.bytes, right = b.work * a.bytes;
            return left != right ? left < right : a.key < b.key;
        }
    };
    // Cache-sized only. The second tree node fits the existing per-entry
    // metadata reservation; complete model directories remain unretained.
    std::map<Rank, Entries::iterator, RankLess> ranked;
    using Scope = std::tuple<uint32_t, uint32_t, uint8_t>;
    struct Coverage { uint64_t roots = 0u, nodes = 0u; };
    std::map<Scope, Coverage> coverage;
    static Scope scope(const CompatibilityCachedFragment& value) {
        return {value.snapshot_version, value.facet_count, uint8_t(value.default_state)};
    }
    void remembered(const CompatibilityCachedFragment& value) {
        auto& total = coverage[scope(value)]; ++total.roots; total.nodes += value.node_count;
        accounting->retained_roots.fetch_add(1u, std::memory_order_relaxed);
        accounting->retained_nodes.fetch_add(value.node_count, std::memory_order_relaxed);
    }
    void forgotten(const CompatibilityCachedFragment& value) noexcept {
        ranked.erase(rank(value));
        const auto found = coverage.find(scope(value));
        if (found == coverage.end()) return;
        --found->second.roots; found->second.nodes -= value.node_count;
        if (found->second.roots == 0u) coverage.erase(found);
        accounting->retained_roots.fetch_sub(1u, std::memory_order_relaxed);
        accounting->retained_nodes.fetch_sub(value.node_count, std::memory_order_relaxed);
    }
    static Key key(const CompatibilityCachedFragment& value) {
        return {value.snapshot_version, value.facet_count, uint8_t(value.default_state),
            value.input[0].key.facet_id, value.input[value.node_count - 1u].key.facet_id, value.node_count};
    }
    static Key key(const SurfacePaintHierarchySnapshot& snapshot, uint32_t facet_count, size_t begin, size_t end) {
        return {snapshot.snapshot_version, facet_count, uint8_t(snapshot.default_state),
            snapshot.nodes[begin].key.facet_id, snapshot.nodes[end - 1u].key.facet_id, end - begin};
    }
    static Rank rank(const CompatibilityCachedFragment& value) {
        return {value.value_units, value.charge->bytes, key(value)};
    }
    static uint64_t work(uint64_t nodes, uint64_t leaves, uint64_t stitches) noexcept {
        // Reference conversion traverses nodes, emits three edges per leaf,
        // and resolves both ends of each internal stitch. This is a retention
        // estimate only; cap it so integer density comparisons cannot overflow.
        return std::min(saturating_add(nodes, saturating_add(saturating_multiply(leaves, 3u),
            saturating_multiply(stitches, 2u))), std::numeric_limits<uint64_t>::max() / fragment_cache_process_limit);
    }
    void retire(Entries::iterator entry, Entries& retired) noexcept {
        index.erase(key(**entry)); forgotten(**entry);
        retired.splice(retired.end(), entries, entry);
    }
};

SurfacePaintCompatibilityFragmentCache::SurfacePaintCompatibilityFragmentCache(uint64_t maximum_bytes)
    : m_impl(std::make_unique<Impl>(maximum_bytes)) {}
SurfacePaintCompatibilityFragmentCache::~SurfacePaintCompatibilityFragmentCache() = default;
SurfacePaintCompatibilityFragmentCacheStats SurfacePaintCompatibilityFragmentCache::stats() const noexcept
{
    const auto& a = *m_impl->accounting;
    return {a.limit, a.charged.load(std::memory_order_relaxed),
        fragment_cache_process_bytes.load(std::memory_order_relaxed),
        a.hits.load(std::memory_order_relaxed), a.misses.load(std::memory_order_relaxed),
        a.retained_roots.load(std::memory_order_relaxed), a.retained_nodes.load(std::memory_order_relaxed),
        a.value_evicted_roots.load(std::memory_order_relaxed), a.value_evicted_nodes.load(std::memory_order_relaxed),
        a.value_rejected_roots.load(std::memory_order_relaxed),
        a.audit_retired_roots.load(std::memory_order_relaxed), a.audit_retired_nodes.load(std::memory_order_relaxed),
        a.audit_retired_bytes.load(std::memory_order_relaxed), a.audit_active_leases.load(std::memory_order_relaxed)};
}
void SurfacePaintCompatibilityFragmentCache::clear() noexcept
{
    try {
        decltype(m_impl->entries) retired;
        {
            std::lock_guard<std::mutex> lock(m_impl->mutex);
            m_impl->index.clear(); m_impl->ranked.clear(); m_impl->coverage.clear();
            m_impl->accounting->retained_roots.store(0u, std::memory_order_relaxed);
            m_impl->accounting->retained_nodes.store(0u, std::memory_order_relaxed);
            retired.swap(m_impl->entries);
        }
    } catch (...) {}
}
std::shared_ptr<SurfacePaintCompatibilityFragmentCache> surface_paint_shared_compatibility_fragment_cache()
{
    static auto shared = std::make_shared<SurfacePaintCompatibilityFragmentCache>();
    return shared;
}

class SurfacePaintCompatibilityFragmentCacheAccess {
public:
    using Entry = CompatibilityCachedFragment;
    using Impl = SurfacePaintCompatibilityFragmentCache::Impl;
    static bool valid_hint_scope(const SurfacePaintCompatibilityResidentFacetHintRequest& request) noexcept
    {
        return request.snapshot_version == kSurfacePaintHierarchySnapshotVersion &&
            request.facet_count > 0u && request.facet_count <= uint32_t(INT_MAX) &&
            surface_paint_hierarchy_state_code_is_valid(uint64_t(request.default_state));
    }
    static SurfacePaintCompatibilityResidentFacetHints collect_hints(
        const SurfacePaintCompatibilityResidentFacetHintRequest& request,
        const SurfacePaintCompatibilityFragmentCache& cache, const std::atomic<bool>* cancel,
        const SurfacePaintBackgroundWorkControl* work) noexcept
    {
        using Status = SurfacePaintCompatibilityResidentFacetHintStatus;
        SurfacePaintCompatibilityResidentFacetHints result;
        result.request = request;
        const auto started = std::chrono::steady_clock::now();
        const auto stopped = [&] { return (cancel && cancel->load(std::memory_order_relaxed)) ||
            (work && !work->wait(cancel)); };
        const auto finish = [&](Status status, bool completed) {
            result.status = status; result.completed = completed;
            result.accounted_bytes = result.facets.capacity() == 0u ? 0u :
                result.facets.capacity() * sizeof(uint32_t) + 32u;
            result.elapsed_us = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - started).count());
        };
        FragmentCacheOptionalRejections optional_rejections;
        try {
            if (!valid_hint_scope(request)) { finish(Status::InvalidInput, false); return result; }
            if (stopped()) { finish(Status::Cancelled, false); return result; }
            auto& impl = *cache.m_impl;
            Impl::Key cursor{request.snapshot_version, request.facet_count, uint8_t(request.default_state), 0u, 0u, 0u};
            Impl::Key last{};
            size_t remaining = 0u;
            const size_t capacity = std::min(request.max_facets, size_t(4096u));
            {
                std::lock_guard<std::mutex> lock(impl.mutex);
                remaining = impl.index.size();
                if (!impl.index.empty()) last = impl.index.rbegin()->first;
            }
            // This is the only allocation: no shared payload owners, current
            // model directory or input blocks are acquired. It belongs to the
            // caller's active worker scope and is freed in that same scope.
            result.facets.reserve(std::min(remaining, capacity));
            bool have_cursor = false;
            for (;;) {
                if (stopped()) { finish(Status::Cancelled, false); break; }
                Impl::Key key;
                {
                    std::lock_guard<std::mutex> lock(impl.mutex);
                    const auto next = have_cursor ? impl.index.upper_bound(cursor) : impl.index.lower_bound(cursor);
                    if (next == impl.index.end() || last < next->first ||
                        std::get<0>(next->first) != request.snapshot_version ||
                        std::get<1>(next->first) != request.facet_count ||
                        std::get<2>(next->first) != uint8_t(request.default_state)) {
                        finish(Status::Ready, true); break;
                    }
                    // Concurrent writers cannot extend the observation beyond
                    // the initial cache-sized index or its final key.
                    if (remaining == 0u) { finish(Status::Truncated, false); break; }
                    --remaining; key = next->first;
                }
                cursor = key; have_cursor = true; ++result.examined_entries;
                const auto facet = std::get<3>(key);
                if (facet != std::get<4>(key) || facet >= request.facet_count || std::get<5>(key) == 0u ||
                    (!result.facets.empty() && result.facets.back() == facet)) continue;
                if (result.facets.size() == capacity) { finish(Status::Truncated, false); break; }
                result.facets.push_back(facet);
            }
        } catch (const SurfacePaintHostMemoryExceeded&) { finish(Status::MemoryRejected, false); }
          catch (const SurfacePaintHostMemoryScopeExceeded&) { finish(Status::MemoryRejected, false); }
          catch (const std::bad_alloc&) { finish(Status::MemoryRejected, false); }
          catch (...) { finish(Status::Exception, false); }
        if (result.status != Status::Ready && result.status != Status::Truncated) {
            SurfacePaintHostVector<uint32_t>().swap(result.facets);
            result.accounted_bytes = 0u;
        }
        return result;
    }
    static SurfacePaintCompatibilityFragmentCacheAuditReport audit(
        SurfacePaintCompatibilityFragmentCache& cache, const SurfacePaintHierarchySnapshot& snapshot,
        uint32_t facet_count, bool single_root, bool retire_mismatches,
        const std::atomic<bool>* cancel, const SurfacePaintBackgroundWorkControl* work,
        const SurfacePaintHierarchyNodeSnapshot* uniform_metadata = nullptr,
        uint64_t metadata_node_count = 0u) noexcept
    {
        using Count = SurfacePaintCompatibilityFragmentCacheAuditCount;
        SurfacePaintCompatibilityFragmentCacheAuditReport report;
        report.valid_input = true; // Private callers have already proved canonical grammar.
        const auto started = std::chrono::steady_clock::now();
        const auto stopped = [&] {
            if ((cancel && cancel->load(std::memory_order_relaxed)) || (work && !work->wait(cancel))) {
                report.cancelled = true; return true;
            }
            return false;
        };
        const auto count = [](Count& out, const Entry& entry) {
            ++out.roots; out.nodes += entry.node_count; out.bytes += entry.charge->bytes;
        };
        FragmentCacheOptionalRejections optional_rejections;
        try {
            auto& impl = *cache.m_impl;
            Impl::Key cursor{}, last{};
            size_t remaining = 0u;
            bool have_cursor = false;
            const auto facet = single_root ? uniform_metadata ? uniform_metadata->key.facet_id :
                snapshot.nodes.front().key.facet_id : 0u;
            {
                std::lock_guard<std::mutex> lock(impl.mutex);
                remaining = impl.index.size();
                if (!impl.index.empty()) last = impl.index.rbegin()->first;
                if (single_root) cursor = {snapshot.snapshot_version, facet_count,
                    uint8_t(snapshot.default_state), facet, facet, 0u};
            }
            for (;;) {
                if (cancel && cancel->load(std::memory_order_relaxed)) { report.cancelled = true; break; }
                std::shared_ptr<const Entry> entry;
                Impl::Key key;
                {
                    std::lock_guard<std::mutex> lock(impl.mutex);
                    const auto next = have_cursor ? impl.index.upper_bound(cursor) :
                        single_root ? impl.index.lower_bound(cursor) : impl.index.begin();
                    if (next == impl.index.end() || last < next->first ||
                        (single_root && (std::get<0>(next->first) != snapshot.snapshot_version ||
                         std::get<1>(next->first) != facet_count ||
                         std::get<2>(next->first) != uint8_t(snapshot.default_state) ||
                         std::get<3>(next->first) != facet || std::get<4>(next->first) != facet))) {
                        report.completed = true; break;
                    }
                    // Concurrent admission cannot turn this into an unbounded
                    // scan. No array of leases or complete-model keys is kept.
                    if (remaining == 0u) break;
                    --remaining; key = next->first; entry = *next->second;
                }
                cursor = key; have_cursor = true;
                struct ActiveLease {
                    FragmentCacheAccounting& accounting;
                    explicit ActiveLease(FragmentCacheAccounting& value) : accounting(value) {
                        accounting.audit_active_leases.fetch_add(1u, std::memory_order_relaxed);
                    }
                    ~ActiveLease() { accounting.audit_active_leases.fetch_sub(1u, std::memory_order_relaxed); }
                } active_lease(*impl.accounting);
                // Take at most one existing immutable lease before honoring a
                // pause. Exact scanning, retirement and allocation stay paused;
                // cancellation still stops before acquiring the index lock.
                if (stopped()) break;
                count(report.examined, *entry);
                Count* reason = nullptr;
                bool mismatch = false;
                if (entry->snapshot_version != snapshot.snapshot_version || entry->facet_count != facet_count ||
                    entry->default_state != snapshot.default_state) {
                    reason = &report.scope_skipped;
                } else if (entry->input[0].key.facet_id != entry->input[entry->node_count - 1u].key.facet_id) {
                    reason = &report.non_root_skipped;
                } else {
                    const auto retained_facet = entry->input[0].key.facet_id;
                    const auto first = uniform_metadata ? snapshot.nodes.end() :
                        std::lower_bound(snapshot.nodes.begin(), snapshot.nodes.end(), retained_facet,
                        [](const auto& node, uint32_t value) { return node.key.facet_id < value; });
                    const auto end = uniform_metadata ? first : std::upper_bound(first, snapshot.nodes.end(), retained_facet,
                        [](uint32_t value, const auto& node) { return value < node.key.facet_id; });
                    const uint64_t current_nodes = metadata_node_count != 0u ? metadata_node_count :
                        uniform_metadata ? 1u : uint64_t(end - first);
                    if (current_nodes == 0u) { reason = &report.missing_root; mismatch = true; }
                    else if (current_nodes != entry->node_count) {
                        reason = &report.node_count_changed; mismatch = true;
                        const auto kind = uniform_metadata ? uniform_metadata->kind : first->kind;
                        report.count_changed_current_nodes += current_nodes;
                        if (metadata_node_count != 0u) {
                            count(report.count_changed_kind_unknown, *entry);
                            report.count_changed_unknown_current_nodes += current_nodes;
                        } else if (kind == SurfacePaintHierarchyNodeKind::Uniform) {
                            count(report.count_changed_now_uniform, *entry);
                            report.count_changed_uniform_current_nodes += current_nodes;
                        } else {
                            count(report.count_changed_now_mixed, *entry);
                            report.count_changed_mixed_current_nodes += current_nodes;
                        }
                        if (report.count_changed_sample_count < report.count_changed_samples.size())
                            report.count_changed_samples[report.count_changed_sample_count++] =
                                {retained_facet, entry->node_count, current_nodes, kind, metadata_node_count == 0u};
                    } else if (metadata_node_count != 0u) {
                        // Matching canonical counts cannot prove categorical
                        // state, topology keys or kind, even for one node.
                        reason = &report.count_only_unchanged;
                    } else {
                        auto current = first;
                        for (size_t i = 0u; i < entry->node_count; ++i) {
                            if ((i & 4095u) == 0u && stopped()) break;
                            ++report.compared_nodes;
                            const auto& prior = entry->input[i];
                            const auto& value = uniform_metadata ? *uniform_metadata : *current;
                            if (prior.key != value.key) reason = &report.key_changed;
                            else if (prior.kind != value.kind || prior.subdivision != value.subdivision) reason = &report.kind_changed;
                            else if (prior.state != value.state) reason = &report.state_changed;
                            if (reason) { mismatch = true; break; }
                            if (!uniform_metadata) ++current;
                        }
                        if (report.cancelled) break;
                        if (!reason) reason = &report.exact_match;
                    }
                }
                count(*reason, *entry);
                if (mismatch && retire_mismatches) {
                    if (stopped()) break;
                    std::lock_guard<std::mutex> lock(impl.mutex);
                    const auto found = impl.index.find(key);
                    if (found != impl.index.end() && *found->second == entry) {
                        // Keep this local lease until after unlock, so payload
                        // destruction and persistent ledger release stay outside.
                        const auto victim = found->second;
                        impl.forgotten(*entry); impl.index.erase(found); impl.entries.erase(victim);
                        count(report.retired, *entry);
                        if (entry.use_count() > 1u) report.retired_leased_bytes += entry->charge->bytes;
                        impl.accounting->audit_retired_roots.fetch_add(1u, std::memory_order_relaxed);
                        impl.accounting->audit_retired_nodes.fetch_add(entry->node_count, std::memory_order_relaxed);
                        impl.accounting->audit_retired_bytes.fetch_add(entry->charge->bytes, std::memory_order_relaxed);
                    } else ++report.retire_raced_roots;
                }
            }
        } catch (...) { report.completed = false; }
        report.elapsed_us = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - started).count());
        return report;
    }
    static bool can_remember_fragment(const SurfacePaintCompatibilityFragmentCache& cache, uint64_t caller_limit,
        uint64_t nodes, size_t facets, size_t nibbles) noexcept
    {
        const auto& accounting = *cache.m_impl->accounting;
        const auto limit = std::min(caller_limit, accounting.limit);
        const auto bytes = saturating_add(sizeof(Entry) + 384u,
            saturating_add(saturating_multiply(nodes, sizeof(SurfacePaintHierarchyNodeSnapshot)),
            saturating_add(saturating_multiply(facets, sizeof(SurfacePaintCompatibilityFacet)), nibbles)));
        return nodes > 0u && bytes <= limit &&
            accounting.charged.load(std::memory_order_relaxed) <= limit - bytes &&
            fragment_cache_process_bytes.load(std::memory_order_relaxed) <= fragment_cache_process_limit - bytes;
    }
    // Sparse scans seek retained facet keys, rather than locking once for
    // every cold root. This is only a lookup hint: each actual hit still uses
    // find() and compares its complete immutable input outside the lock.
    static uint32_t next_cached_facet(const SurfacePaintCompatibilityFragmentCache& cache,
        const SurfacePaintHierarchySnapshot& snapshot, uint32_t facet_count, uint32_t first_facet) noexcept
    {
        try {
            auto& impl = *cache.m_impl;
            std::lock_guard<std::mutex> lock(impl.mutex);
            const auto found = impl.index.lower_bound(Impl::Key{snapshot.snapshot_version, facet_count,
                uint8_t(snapshot.default_state), first_facet, 0u, 0u});
            if (found == impl.index.end()) return kSurfacePaintCompatibilityInvalidIndex;
            const auto& key = found->first;
            return std::get<0>(key) == snapshot.snapshot_version && std::get<1>(key) == facet_count &&
                std::get<2>(key) == uint8_t(snapshot.default_state) ? std::get<3>(key) :
                kSurfacePaintCompatibilityInvalidIndex;
        } catch (...) { return kSurfacePaintCompatibilityInvalidIndex; }
    }
    static void trim(SurfacePaintCompatibilityFragmentCache& cache, uint64_t limit) noexcept
    {
        FragmentCacheOptionalRejections optional_rejections;
        try {
            auto& impl = *cache.m_impl;
            std::unique_lock<std::mutex> lock(impl.mutex);
            while (impl.accounting->charged.load(std::memory_order_relaxed) > limit && !impl.entries.empty()) {
                const auto victim = impl.ranked.begin()->second;
                auto retired = std::move(*victim); impl.forgotten(*retired);
                impl.index.erase(Impl::key(*retired)); impl.entries.erase(victim);
                lock.unlock(); retired.reset(); lock.lock();
            }
        } catch (...) {}
    }
    static bool worthwhile(const SurfacePaintHierarchySnapshot& snapshot, uint32_t facet_count,
        const SurfacePaintCompatibilityFragmentCache& cache) noexcept
    {
        try {
            const size_t size = snapshot.nodes.size();
            if (size <= 320u) return true;
            auto& impl = *cache.m_impl;
            std::array<std::shared_ptr<const Entry>, 8u> samples;
            std::array<SurfacePaintHierarchyNodeSnapshot, 8u> values;
            {
                std::lock_guard<std::mutex> lock(impl.mutex);
                const Impl::Scope scope{snapshot.snapshot_version, facet_count, uint8_t(snapshot.default_state)};
                const auto total = impl.coverage.find(scope);
                if (total == impl.coverage.end() || total->second.nodes < size / 2u + size % 2u) return false;
                for (size_t i = 0u; i < samples.size(); ++i) {
                    const size_t offset = (size - 1u) / 7u * i + ((size - 1u) % 7u) * i / 7u;
                    values[i] = snapshot.nodes[offset];
                    const auto facet = values[i].key.facet_id;
                    const auto found = impl.index.lower_bound(Impl::Key{snapshot.snapshot_version, facet_count,
                        uint8_t(snapshot.default_state), facet, facet, 0u});
                    if (found != impl.index.end()) {
                        const auto& key = found->first;
                        if (std::get<0>(key) == snapshot.snapshot_version && std::get<1>(key) == facet_count &&
                            std::get<2>(key) == uint8_t(snapshot.default_state) &&
                            std::get<3>(key) == facet && std::get<4>(key) == facet)
                            samples[i] = *found->second;
                    }
                }
            }
            size_t matches = 0u;
            for (size_t i = 0u; i < samples.size(); ++i) {
                if (!samples[i]) continue;
                const auto* begin = samples[i]->input.get();
                const auto* end = begin + samples[i]->node_count;
                const auto* value = std::lower_bound(begin, end, values[i].key,
                    [](const auto& node, const SurfacePaintCellKey& key) { return node.key < key; });
                matches += value != end && *value == values[i];
            }
            return matches >= 6u;
        } catch (...) { return false; }
    }
    static std::shared_ptr<const Entry> find(SurfacePaintCompatibilityFragmentCache& cache,
        const SurfacePaintHierarchySnapshot& snapshot, uint32_t facet_count, size_t begin, size_t end,
        const std::atomic<bool>* cancel, const SurfacePaintBackgroundWorkControl* work) noexcept
    {
        try {
            auto& impl = *cache.m_impl;
            std::shared_ptr<const Entry> entry;
            {
                std::lock_guard<std::mutex> lock(impl.mutex);
                const auto found = impl.index.find(Impl::key(snapshot, facet_count, begin, end));
                if (found != impl.index.end()) {
                    entry = *found->second;
                    impl.entries.splice(impl.entries.end(), impl.entries, found->second);
                }
            }
            // Deep immutable input proves equality, including state changes
            // whose structure/root count/hash supplied by a caller is unchanged.
            if (entry) {
                auto cursor = snapshot.nodes.begin() + begin;
                for (size_t i = 0u; i < entry->node_count; ++i, ++cursor) {
                    if ((i & 4095u) == 0u && ((cancel && cancel->load(std::memory_order_relaxed)) ||
                        (work && !work->wait(cancel)))) return {};
                    if (entry->input[i] != *cursor) { entry.reset(); break; }
                }
            }
            (entry ? impl.accounting->hits : impl.accounting->misses).fetch_add(1u, std::memory_order_relaxed);
            return entry;
        } catch (...) { return {}; }
    }
    static void remember(SurfacePaintCompatibilityFragmentCache& cache, uint64_t caller_limit,
        const SurfacePaintHierarchySnapshot& snapshot, uint32_t facet_count, size_t begin, size_t end,
        const SurfacePaintCompatibilityMaterializationPlan& proof,
        const SurfacePaintCompatibilityBuildReport& report, uint64_t proof_hash, bool allow_eviction,
        const std::atomic<bool>* cancel, const SurfacePaintBackgroundWorkControl* work,
        SurfacePaintCompatibilityRootWarmReport* admission = nullptr) noexcept
    {
        remember_fragment(cache, caller_limit, snapshot, facet_count, begin, end,
            proof.facets.data(), proof.facets.size(), proof.selector_nibbles.data(), proof.selector_nibbles.size(),
            proof.leaf_node_indices.size(), proof.internal_stitches.size(), report.required,
            proof.used_state_mask, proof_hash, allow_eviction, cancel, work, true, admission);
    }
    // A verified root slice from a batch proof needs no root-sized expanded
    // plan or extra compact-output copy before its bounded retention copy.
    static void remember_fragment(SurfacePaintCompatibilityFragmentCache& cache, uint64_t caller_limit,
        const SurfacePaintHierarchySnapshot& snapshot, uint32_t facet_count, size_t begin, size_t end,
        const SurfacePaintCompatibilityFacet* facets, size_t facet_size,
        const uint8_t* nibbles, size_t nibble_size, uint64_t leaf_count, uint64_t stitch_count,
        const SurfacePaintCompatibilityMemoryUsage& usage, const SurfacePaintCompatibilityStateMask& state_mask,
        uint64_t proof_hash, bool allow_eviction,
        const std::atomic<bool>* cancel, const SurfacePaintBackgroundWorkControl* work,
        bool value_admission = false, SurfacePaintCompatibilityRootWarmReport* admission = nullptr) noexcept
    {
        using Outcome = SurfacePaintCompatibilityRootWarmOutcome;
        if (admission) admission->outcome = Outcome::CapacityRejected;
        FragmentCacheOptionalRejections optional_rejections;
        try {
            auto& impl = *cache.m_impl;
            const uint64_t limit = std::min(caller_limit, impl.accounting->limit);
            const uint64_t count = end - begin;
            const uint64_t bytes = saturating_add(sizeof(Entry) + 384u,
                saturating_add(saturating_multiply(count, sizeof(SurfacePaintHierarchyNodeSnapshot)),
                saturating_add(saturating_multiply(facet_size, sizeof(SurfacePaintCompatibilityFacet)), nibble_size)));
            if (count == 0u || bytes > limit || bytes > std::numeric_limits<size_t>::max()) return;
            const uint64_t value_units = Impl::work(count, leaf_count, stitch_count);
            const auto stopped = [&] {
                const bool stop = (cancel && cancel->load(std::memory_order_relaxed)) || (work && !work->wait(cancel));
                if (stop && admission) { admission->outcome = Outcome::Cancelled; admission->cancelled = true; }
                return stop;
            };
            if (stopped()) return;
            // A non-evicting full scan should stop allocation attempts once
            // retention is full, rather than malloc on every remaining miss.
            if (!value_admission && !allow_eviction && (impl.accounting->charged.load(std::memory_order_relaxed) > limit - bytes ||
                fragment_cache_process_bytes.load(std::memory_order_relaxed) > fragment_cache_process_limit - bytes)) return;
            auto charge = std::make_shared<FragmentCacheCharge>();
            charge->accounting = impl.accounting; charge->bytes = bytes;
            {
                std::unique_lock<std::mutex> lock(impl.mutex);
                // Replace only this logical root's obsolete exact input. A
                // full scan cannot evict unrelated warmed roots on misses.
                const auto key = Impl::key(snapshot, facet_count, begin, end);
                const auto prior = impl.index.find(key);
                if (prior != impl.index.end()) {
                    auto retired = std::move(*prior->second);
                    impl.forgotten(*retired);
                    impl.entries.erase(prior->second); impl.index.erase(prior);
                    lock.unlock(); retired.reset(); lock.lock();
                }
                uint64_t replaced_work = 0u;
                unsigned replacement_rounds = 0u;
                for (;;) {
                    uint64_t process = fragment_cache_process_bytes.load(std::memory_order_relaxed);
                    if (impl.accounting->charged.load(std::memory_order_relaxed) <= limit - bytes &&
                        process <= fragment_cache_process_limit - bytes) {
                        if (fragment_cache_process_bytes.compare_exchange_strong(process, process + bytes,
                                std::memory_order_relaxed)) {
                            impl.accounting->charged.fetch_add(bytes, std::memory_order_relaxed);
                            charge->reserved = true;
                            break;
                        }
                        continue;
                    }
                    // A full conversion scans more roots than fit in retention.
                    // Do not evict warmed roots before that scan reaches them.
                    if (value_admission) {
                        const auto reject_value = [&](Outcome reason) {
                            impl.accounting->value_rejected_roots.fetch_add(1u, std::memory_order_relaxed);
                            if (admission) admission->outcome = reason;
                        };
                        if (++replacement_rounds > 4u) { reject_value(Outcome::CapacityRejected); return; }
                        const auto local = impl.accounting->charged.load(std::memory_order_relaxed);
                        const uint64_t needed = std::max(local > limit - bytes ? local - (limit - bytes) : 0u,
                            process > fragment_cache_process_limit - bytes ? process - (fragment_cache_process_limit - bytes) : 0u);
                        uint64_t recoverable = 0u, lost_work = replaced_work;
                        // Plan first, without retiring anything. Pinned leases
                        // cannot supply recoverable bytes; other cache instances
                        // and in-flight reservations cannot be reclaimed here.
                        for (const auto& ranked : impl.ranked) {
                            const auto& candidate = *ranked.second;
                            if (value_units * candidate->charge->bytes <= candidate->value_units * bytes) break;
                            if (candidate.use_count() != 1u || candidate->value_units >= value_units - lost_work) continue;
                            recoverable += candidate->charge->bytes; lost_work += candidate->value_units;
                            if (recoverable >= needed) break;
                        }
                        if (recoverable < needed) {
                            // A lower-density candidate loses a value contest;
                            // pinned retired leases, other caches and physical
                            // reservations instead leave no reclaimable space.
                            // Both remain successful optional proof calls, but
                            // their per-call admission reasons are distinct.
                            uint64_t reclaimable = 0u;
                            for (const auto& candidate : impl.entries)
                                if (candidate.use_count() == 1u) reclaimable += candidate->charge->bytes;
                            reject_value(reclaimable >= needed ? Outcome::ValueRejected : Outcome::CapacityRejected);
                            return;
                        }
                        Impl::Entries retired;
                        recoverable = 0u;
                        for (auto ranked = impl.ranked.begin(); ranked != impl.ranked.end() && recoverable < needed;) {
                            const auto victim = ranked++->second;
                            const auto& candidate = *victim;
                            if (value_units * candidate->charge->bytes <= candidate->value_units * bytes) break;
                            if (candidate.use_count() != 1u || candidate->value_units >= value_units - replaced_work) continue;
                            recoverable += candidate->charge->bytes; replaced_work += candidate->value_units;
                            impl.accounting->value_evicted_roots.fetch_add(1u, std::memory_order_relaxed);
                            impl.accounting->value_evicted_nodes.fetch_add(candidate->node_count, std::memory_order_relaxed);
                            impl.retire(victim, retired);
                        }
                        lock.unlock(); retired.clear();
                        if (stopped()) return;
                        lock.lock();
                    } else {
                        if (!allow_eviction || impl.entries.empty()) return;
                        auto retired = std::move(impl.entries.front()); impl.forgotten(*retired);
                        impl.index.erase(Impl::key(*retired)); impl.entries.pop_front();
                        lock.unlock(); retired.reset();
                        if (stopped()) return;
                        lock.lock();
                    }
                }
            }
            {
                FragmentCachePersistentScope scope;
                surface_paint_host_memory().acquire(size_t(bytes), SurfacePaintHostMemoryKind::Scratch);
                charge->ledger_acquired = true;
            }
            auto entry = std::make_shared<Entry>(); entry->charge = charge;
            entry->snapshot_version = snapshot.snapshot_version; entry->facet_count = facet_count;
            entry->default_state = snapshot.default_state; entry->node_count = count;
            entry->facet_size = facet_size; entry->nibble_size = nibble_size;
            entry->leaf_count = leaf_count; entry->stitch_count = stitch_count;
            entry->value_units = value_units;
            entry->proof_hash = proof_hash; entry->usage = usage; entry->state_mask = state_mask;
            entry->input = std::make_unique<SurfacePaintHierarchyNodeSnapshot[]>(size_t(count));
            entry->facets = std::make_unique<SurfacePaintCompatibilityFacet[]>(size_t(entry->facet_size));
            entry->nibbles = std::make_unique<uint8_t[]>(size_t(entry->nibble_size));
            auto cursor = snapshot.nodes.begin() + begin;
            for (size_t i = 0u; i < count; ++i, ++cursor) {
                if ((i & 4095u) == 0u && stopped()) return;
                entry->input[i] = *cursor;
            }
            for (size_t i = 0u; i < entry->facet_size; ++i) {
                if ((i & 4095u) == 0u && stopped()) return;
                entry->facets[i] = facets[i];
                entry->facets[i].first_selector_nibble -= facets[0].first_selector_nibble;
                entry->facets[i].root_node_index = kSurfacePaintCompatibilityInvalidIndex;
            }
            for (size_t i = 0u; i < entry->nibble_size; ++i) {
                if ((i & 4095u) == 0u && stopped()) return;
                entry->nibbles[i] = nibbles[i];
            }
            std::shared_ptr<const Entry> retired;
            {
                std::lock_guard<std::mutex> lock(impl.mutex);
                const auto key = Impl::key(*entry);
                auto found = impl.index.find(key);
                if (found != impl.index.end()) {
                    retired = std::move(*found->second);
                    impl.forgotten(*retired);
                    impl.entries.erase(found->second); impl.index.erase(found);
                }
                impl.remembered(*entry);
                const auto rollback_coverage = [&] { impl.forgotten(*entry); };
                try { impl.entries.emplace_back(entry); }
                catch (...) { rollback_coverage(); throw; }
                const auto appended = std::prev(impl.entries.end());
                try {
                    impl.index.emplace(key, appended);
                    impl.ranked.emplace(Impl::rank(*entry), appended);
                } catch (...) {
                    impl.index.erase(key); rollback_coverage(); impl.entries.pop_back(); throw;
                }
                if (admission) {
                    admission->outcome = Outcome::Stored;
                    admission->stored_roots = 1u; admission->stored_nodes = count;
                }
            }
        } catch (const SurfacePaintHostMemoryExceeded&) {
            if (admission) admission->outcome = Outcome::MemoryRejected;
        } catch (const SurfacePaintHostMemoryScopeExceeded&) {
            if (admission) admission->outcome = Outcome::MemoryRejected;
        } catch (const std::bad_alloc&) {
            if (admission) admission->outcome = Outcome::AllocationRejected;
        } catch (...) {
            if (admission) admission->outcome = Outcome::AllocationRejected;
        } // Optional retention cannot reject a proved root.
    }
};

const char* surface_paint_compatibility_resident_facet_hint_status_name(
    SurfacePaintCompatibilityResidentFacetHintStatus status) noexcept
{
    using Status = SurfacePaintCompatibilityResidentFacetHintStatus;
    switch (status) {
    case Status::Ready: return "ready";
    case Status::Truncated: return "truncated";
    case Status::Cancelled: return "cancelled";
    case Status::InvalidInput: return "invalid_input";
    case Status::MemoryRejected: return "memory_rejected";
    case Status::Exception: return "exception";
    }
    return "unknown";
}

SurfacePaintCompatibilityResidentFacetHints surface_paint_collect_compatibility_resident_facet_hints(
    const SurfacePaintCompatibilityResidentFacetHintRequest& request,
    const SurfacePaintCompatibilityFragmentCache& cache, const std::atomic<bool>* cancel,
    const SurfacePaintBackgroundWorkControl* work) noexcept
{
    return SurfacePaintCompatibilityFragmentCacheAccess::collect_hints(request, cache, cancel, work);
}

SurfacePaintCompatibilityFragmentCacheAuditReport surface_paint_refresh_compatibility_uniform_root_fragments(
    const SurfacePaintCompatibilityResidentFacetHintRequest& scope, uint32_t facet,
    SurfacePaintState current_state, SurfacePaintCompatibilityFragmentCache& cache,
    const std::atomic<bool>* cancel, const SurfacePaintBackgroundWorkControl* work) noexcept
{
    if (!SurfacePaintCompatibilityFragmentCacheAccess::valid_hint_scope(scope) || facet >= scope.facet_count ||
        !surface_paint_hierarchy_state_code_is_valid(uint64_t(current_state))) return {};
    // This stack metadata came from the current Page's validated root. Default
    // uniform roots require no explicit Snapshot node and allocate no block.
    // No cache proof or output is created by this eviction-only observation.
    SurfacePaintHierarchySnapshot snapshot;
    snapshot.snapshot_version = scope.snapshot_version; snapshot.default_state = scope.default_state;
    const SurfacePaintHierarchyNodeSnapshot uniform{
        surface_paint_root_cell_key(facet), SurfacePaintHierarchyNodeKind::Uniform, current_state};
    return SurfacePaintCompatibilityFragmentCacheAccess::audit(cache, snapshot, scope.facet_count,
        true, true, cancel, work, &uniform);
}

const char* surface_paint_compatibility_root_warm_outcome_name(SurfacePaintCompatibilityRootWarmOutcome outcome) noexcept
{
    using Outcome = SurfacePaintCompatibilityRootWarmOutcome;
    switch (outcome) {
    case Outcome::NotCalled: return "not_called";
    case Outcome::UniformNoRetention: return "uniform_no_retention";
    case Outcome::ExactReused: return "exact_reused";
    case Outcome::Stored: return "stored";
    case Outcome::ValueRejected: return "value_rejected";
    case Outcome::CapacityRejected: return "capacity_rejected";
    case Outcome::MemoryRejected: return "memory_rejected";
    case Outcome::AllocationRejected: return "allocation_rejected";
    case Outcome::Cancelled: return "cancelled";
    case Outcome::InvalidInput: return "invalid_input";
    case Outcome::InvalidSnapshot: return "invalid_snapshot";
    case Outcome::ProofBudgetRejected: return "proof_budget_rejected";
    case Outcome::ProofMismatch: return "proof_mismatch";
    case Outcome::ProofRejected: return "proof_rejected";
    }
    return "unknown";
}

SurfacePaintCompatibilityFragmentCacheAuditReport surface_paint_refresh_compatibility_root_count_fragments(
    const SurfacePaintCompatibilityResidentFacetHintRequest& scope, uint32_t facet,
    uint64_t current_nodes, SurfacePaintCompatibilityFragmentCache& cache,
    const std::atomic<bool>* cancel, const SurfacePaintBackgroundWorkControl* work) noexcept
{
    if (!SurfacePaintCompatibilityFragmentCacheAccess::valid_hint_scope(scope) || facet >= scope.facet_count ||
        current_nodes == 0u) return {};
    SurfacePaintHierarchySnapshot snapshot;
    snapshot.snapshot_version = scope.snapshot_version; snapshot.default_state = scope.default_state;
    // This key selects the exact resident facet. Its kind/state are not used:
    // a metadata count deliberately cannot certify the current root's kind.
    const SurfacePaintHierarchyNodeSnapshot metadata{
        surface_paint_root_cell_key(facet), SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid};
    return SurfacePaintCompatibilityFragmentCacheAccess::audit(cache, snapshot, scope.facet_count,
        true, true, cancel, work, &metadata, current_nodes);
}

SurfacePaintCompatibilityFragmentCacheAuditReport surface_paint_audit_compatibility_fragment_cache(
    const SurfacePaintSparseStructuralSnapshotReceipt& receipt, uint32_t facet_count,
    SurfacePaintCompatibilityFragmentCache& cache, bool retire_mismatches,
    const std::atomic<bool>* cancel, const SurfacePaintBackgroundWorkControl* work) noexcept
{
    if (!receipt.valid() || facet_count == 0u || facet_count > uint32_t(INT_MAX)) return {};
    // Out-of-domain nodes are not a usable current value. The canonical receipt
    // orders facets, so this check needs just its last node, not another scan.
    const auto& snapshot = receipt.snapshot();
    if (!snapshot.nodes.empty() && snapshot.nodes.back().key.facet_id >= facet_count) return {};
    return SurfacePaintCompatibilityFragmentCacheAccess::audit(cache, snapshot, facet_count,
        false, retire_mismatches, cancel, work);
}

bool surface_paint_compatibility_fragment_cache_worthwhile(
    const SurfacePaintHierarchySnapshot& snapshot, uint32_t facet_count,
    const SurfacePaintCompatibilityFragmentCache& cache) noexcept
{
    return SurfacePaintCompatibilityFragmentCacheAccess::worthwhile(snapshot, facet_count, cache);
}
bool surface_paint_compatibility_fragment_cache_worthwhile(
    const SurfacePaintSparseStructuralSnapshotReceipt& receipt, uint32_t facet_count,
    const SurfacePaintCompatibilityFragmentCache& cache) noexcept
{
    return receipt.valid() && SurfacePaintCompatibilityFragmentCacheAccess::worthwhile(receipt.snapshot(), facet_count, cache);
}
