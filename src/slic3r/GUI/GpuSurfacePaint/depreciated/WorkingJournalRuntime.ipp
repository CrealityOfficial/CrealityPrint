// Retired Journal runtime reference, archived 2026-09-28.
// NOT A TRANSLATION UNIT: never include this file in active source or CMake.
// Extracted verbatim from the pre-retirement Working/PersistentHierarchyWorkingRuntime.cpp.
// The fragments retain their former names and dependencies for design/history reference;
// they are intentionally not independently compilable. Page receipt, dirty-bitmap,
// archive/cache, and CPU painting implementations remain in active modules.

// Worker inputs, logical folding, and ordered private-next worker
// Original source line: 59
constexpr size_t kPrivateNextCpuRetireQueueCapacity = 2u;
constexpr size_t kPrivateNextDescendantIndexMaxRuns = 8u;

static_assert(kSurfacePaintMaxLevel != 0u &&
              kSurfacePaintMaxLevel <= 31u,
              "descendant prefix interval must fit in uint64_t");

struct PrivateNextStoreInputBlock {
    GpuPaintPersistentHierarchyJournalConsumedBlock consumption;
    GpuPaintHostJournalRecords records;
    uint64_t update_serial = 0u;
};

struct alignas(16) CanonicalRebasePage {
    GpuPaintSparseChildBlock child_block;
    GpuPaintSparsePoolSlot pool_slot;
};

static_assert(sizeof(CanonicalRebasePage) ==
              sizeof(GpuPaintSparseChildBlock) +
                  sizeof(GpuPaintSparsePoolSlot));

// CPU-prepared, touched-root-only renderer normalization. Handles are already
// relocated into the next child layer's virtual page range, so activation
// after Store publication is a noexcept vector move and first-dispatch upload
// never scans the model or rewrites an all-root payload.
struct CanonicalRebasePatch {
    bool prepared = false;
    uint64_t expected_update_serial = 0u;
    uint32_t expected_base_page_capacity = 0u;
    SurfacePaintSparseStructuralIdentity source_identity;
    SurfacePaintSparseStructuralIdentity target_identity;
    std::vector<uint32_t> root_facets;
    std::vector<GpuPaintPersistentHierarchyRoot> root_nodes;
    SurfacePaintHostVector<CanonicalRebasePage> pages;
};

// Scalar, immutable publication context captured on the GL owner thread.
// The CPU worker never receives live GL state or a pointer into the runtime.
struct CanonicalRebaseContext {
    uint64_t mesh_revision = 0u;
    uint64_t domain_revision = 0u;
    uint64_t base_commit_revision = 0u;
    uint64_t stroke_id = 0u;
    uint64_t ready_update_serial = 0u;
    uint64_t base_page_capacity = 0u;
    uint32_t root_count = 0u;
    bool publication_verified = false;
    bool direct_rebase_eligible = false;
};

CanonicalRebaseContext canonical_rebase_context(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    CanonicalRebaseContext context;
    context.mesh_revision = runtime.mesh_revision;
    context.domain_revision = runtime.domain_revision;
    context.base_commit_revision = runtime.base_commit_revision;
    context.stroke_id = runtime.stroke_id;
    context.ready_update_serial = runtime.ready.update_serial;
    context.base_page_capacity = uint64_t(runtime.source.page_capacity) +
        runtime.ready.cow_override_page_capacity;
    context.root_count = runtime.source.root_count;
    context.publication_verified = runtime.ready.publication_verified;
    const auto view = gpu_paint_persistent_hierarchy_working_last_ready_view(runtime);
    // Match the direct promotion contract before building a potentially huge
    // optional patch. Paged/parent-layer READY uses the exact Store-image
    // fallback; it cannot consume this single-parent seed in the next stroke.
    context.direct_rebase_eligible = view.resident && view.publication_verified &&
        view.cow_override && view.cow_parent_override_tbo == 0u;
    return context;
}

bool build_canonical_rebase_patch(
    const CanonicalRebaseContext& context, uint64_t expected_update_serial,
    const SurfacePaintSparseStructuralTransaction& transaction,
    const SurfacePaintHierarchySnapshot& canonical_before_snapshot,
    const SurfacePaintHierarchySnapshot& canonical_after_snapshot,
    const std::vector<SurfacePaintCellKey>& journal_touched_roots,
    CanonicalRebasePatch& out_patch);

struct PrivateNextStoreFinalValue {
    bool ready = false;
    uint64_t transaction_hash = 0u;
    uint64_t applied_record_count = 0u;
    uint64_t applied_delta_count = 0u;
    uint64_t tail_record_count = 0u;
    uint32_t applied_block_count = 0u;
    uint64_t snapshot_apply_us = 0u;
    uint64_t hierarchy_bulk_build_us = 0u;
    uint64_t baseline_snapshot_us = 0u;
    uint64_t journal_canonicalize_us = 0u;
    uint64_t root_partition_snapshot_input_node_count = 0u;
    uint64_t root_partition_snapshot_output_node_count = 0u;
    uint64_t final_snapshot_merge_us = 0u;
    uint64_t final_identity_us = 0u;
    uint32_t root_partition_apply_count = 0u;
    uint32_t peak_root_partition_count = 0u;
    uint64_t retired_logical_key_count = 0u;
    uint32_t retired_root_partition_count = 0u;
    uint64_t retired_descendant_index_entry_count = 0u;
    uint32_t retired_descendant_index_run_count = 0u;
    bool background_reclaim_enqueued = false;
    uint64_t worker_wait_us = 0u;
    uint64_t canonical_boundary_noop_count = 0u;
    uint64_t implicit_ancestor_rebase_count = 0u;
    uint64_t canonical_lineage_rebase_count = 0u;
    uint64_t descendant_index_query_count = 0u;
    uint64_t descendant_index_hit_count = 0u;
    uint64_t descendant_index_probe_count = 0u;
    uint32_t descendant_index_max_probe_count = 0u;
    uint32_t descendant_index_compaction_count = 0u;
    uint64_t descendant_index_publish_us = 0u;
    SurfacePaintSparseStructuralSnapshotReceipt baseline_receipt;
    SurfacePaintSparseStructuralSnapshotReceipt result_receipt;
    SurfacePaintHierarchySnapshot baseline_snapshot;
    SurfacePaintSparseStructuralIdentity baseline_identity;
    SurfacePaintHierarchySnapshot result_snapshot;
    SurfacePaintSparseStructuralIdentity result_identity;
    std::shared_ptr<const SurfacePaintSparseHierarchy> result_hierarchy;
    std::vector<SurfacePaintCellKey> touched_roots;
    std::vector<SurfacePaintCellKey> physical_touched_roots;
    GpuPaintSparseHierarchyStoreCandidate store_candidate;
    GpuPaintSparseHierarchyStorePrepareReport store_report;
    CanonicalRebasePatch canonical_rebase;
};

using PrivateNextRootNodes =
    SurfacePaintHierarchyNodes;
using PrivateNextRootPartitions =
    std::unordered_map<uint32_t, PrivateNextRootNodes, std::hash<uint32_t>, std::equal_to<uint32_t>,
        SurfacePaintHostAllocator<std::pair<const uint32_t, PrivateNextRootNodes>, SurfacePaintHostMemoryKind::Directory>>;

struct PrivateNextLogicalKey {
    uint32_t facet_id = 0u;
    uint16_t level = 0u;
    uint64_t child_path = 0u;

    bool operator==(const PrivateNextLogicalKey& other) const
    {
        return facet_id == other.facet_id && level == other.level &&
               child_path == other.child_path;
    }
};

struct PrivateNextLogicalKeyHash {
    size_t operator()(const PrivateNextLogicalKey& key) const noexcept
    {
        uint64_t value = static_cast<uint64_t>(key.facet_id) |
            (static_cast<uint64_t>(key.level) << 32u);
        value ^= key.child_path * UINT64_C(0x9e3779b185ebca87);
        value ^= value >> 33u;
        value *= UINT64_C(0xff51afd7ed558ccd);
        value ^= value >> 33u;
        return static_cast<size_t>(value);
    }
};

struct PrivateNextLogicalValue {
    SurfacePaintHierarchyNodeKind kind =
        SurfacePaintHierarchyNodeKind::Uniform;
    SurfacePaintState state = SurfacePaintState::Unpainted;
};

struct PrivateNextLogicalChain {
    // first_before/latest_after are the exact physical GPU lineage. The replay
    // value differs only when a strictly earlier descendant mutation proves
    // that the GPU kept an ancestor structurally Mixed after the canonical CPU
    // snapshot collapsed the same visible subtree to Uniform.
    PrivateNextLogicalValue first_before;
    PrivateNextLogicalValue replay_first_before;
    PrivateNextLogicalValue latest_after;
    uint64_t first_block_ordinal = 0u;
};

using PrivateNextLogicalChains =
    std::unordered_map<PrivateNextLogicalKey, PrivateNextLogicalChain,
                       PrivateNextLogicalKeyHash, std::equal_to<PrivateNextLogicalKey>,
        SurfacePaintHostAllocator<std::pair<const PrivateNextLogicalKey, PrivateNextLogicalChain>, SurfacePaintHostMemoryKind::Journal>>;

// One root-first path code, aligned to the most-significant quadtree digits.
// Entries are stored in a bounded set of immutable sorted flat runs. This
// keeps descendant lookup O(log N) without allocating one hash item for every
// ancestor of every logical mutation.
struct PrivateNextDescendantIndexEntry {
    uint64_t prefix_code = 0u;
    uint64_t first_block_ordinal = 0u;
    uint32_t facet_id = 0u;
    uint16_t level = 0u;
};

using PrivateNextDescendantIndexRun =
    SurfacePaintHostVector<PrivateNextDescendantIndexEntry, SurfacePaintHostMemoryKind::Journal>;
using PrivateNextDescendantIndex =
    SurfacePaintHostVector<PrivateNextDescendantIndexRun, SurfacePaintHostMemoryKind::Journal>;

struct PrivateNextRetiredCpuState {
    PrivateNextRootPartitions root_partitions;
    PrivateNextLogicalChains logical_chain;
    PrivateNextDescendantIndex descendant_index;
};

// Destroying millions of node-based hash entries on the GUI thread can add an
// otherwise invisible tail after private-next reports Ready. One process-
// lifetime lane owns only private CPU containers and reclaims them serially;
// it never observes a runtime, Store, Model, GL object, or publication state.
class PrivateNextCpuRetireLane
{
public:
    ~PrivateNextCpuRetireLane()
    {
        { std::lock_guard<std::mutex> lock(m_mutex); m_stopping = true; }
        m_cv.notify_one();
        if (m_thread.joinable()) m_thread.join();
    }
    bool retire(PrivateNextRootPartitions& root_partitions,
                PrivateNextLogicalChains& logical_chain,
                PrivateNextDescendantIndex& descendant_index) noexcept
    {
        const uint64_t prior_rejections = surface_paint_host_memory_thread_rejections();
        std::unique_ptr<PrivateNextRetiredCpuState> retired;
        try {
            retired = std::make_unique<PrivateNextRetiredCpuState>();
            retired->root_partitions.swap(root_partitions);
            retired->logical_chain.swap(logical_chain);
            retired->descendant_index.swap(descendant_index);
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                // Bound deferred memory even if an allocator makes reclamation
                // slower than new strokes. A full lane falls back to exact
                // worker-side destruction before Ready publication.
                if (m_queue.size() >=
                    kPrivateNextCpuRetireQueueCapacity)
                    return false;
                if (!m_started) {
                    m_thread = std::thread([this]() { run(); });
                    m_started = true;
                }
                m_queue.emplace_back(std::move(retired));
            }
        } catch (...) {
            // This optional handoff may fail under byte pressure. Its caller
            // releases synchronously; do not turn recovered cleanup into a
            // terminal admission failure for an otherwise valid stroke.
            surface_paint_host_memory_thread_rejections() = prior_rejections;
            // If allocation or thread startup fails, retired (when present)
            // is destroyed on the existing CPU worker. The caller also drops
            // any containers that could not yet be swapped before publishing
            // Ready, so GUI destruction is still bounded.
            return false;
        }
        m_cv.notify_one();
        return true;
    }

private:
    void run() noexcept
    {
        for (;;) {
            std::unique_ptr<PrivateNextRetiredCpuState> retired;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_cv.wait(lock, [this]() { return m_stopping || !m_queue.empty(); });
                if (m_queue.empty()) return;
                retired = std::move(m_queue.front());
                m_queue.pop_front();
            }
            // Reset outside the queue lock. All allocator work therefore stays
            // on this lane and never delays a producer enqueue or GUI poll.
            retired.reset();
        }
    }

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<std::unique_ptr<PrivateNextRetiredCpuState>> m_queue;
    std::thread m_thread;
    bool m_started = false;
    bool m_stopping = false;
};

std::shared_ptr<PrivateNextCpuRetireLane> private_next_cpu_retire_lane()
{
    static const auto lane = std::make_shared<PrivateNextCpuRetireLane>();
    return lane;
}

PrivateNextLogicalKey private_next_logical_key(
    const SurfacePaintCellKey& key)
{
    return {key.facet_id, key.level, key.child_path};
}

bool private_next_descendant_prefix_code(
    const SurfacePaintCellKey& key,
    uint64_t& out_code)
{
    if (!surface_paint_cell_key_is_valid(key))
        return false;

    // child_path stores the root child in the least-significant two bits.
    // Reverse only the order of two-bit digits so lexicographic integer order
    // becomes quadtree prefix order; unused suffix digits remain zero.
    uint64_t code = 0u;
    for (uint16_t depth = 0u; depth < key.level; ++depth) {
        const uint64_t child =
            (key.child_path >> (2u * depth)) & UINT64_C(0x3);
        const uint16_t code_shift = static_cast<uint16_t>(
            2u * (kSurfacePaintMaxLevel - 1u - depth));
        code |= child << code_shift;
    }
    out_code = code;
    return true;
}

bool private_next_descendant_index_entry_less(
    const PrivateNextDescendantIndexEntry& lhs,
    const PrivateNextDescendantIndexEntry& rhs)
{
    if (lhs.facet_id != rhs.facet_id)
        return lhs.facet_id < rhs.facet_id;
    return lhs.prefix_code < rhs.prefix_code;
}

bool private_next_descendant_index_same_endpoint(
    const PrivateNextDescendantIndexEntry& lhs,
    const PrivateNextDescendantIndexEntry& rhs)
{
    return lhs.facet_id == rhs.facet_id &&
           lhs.prefix_code == rhs.prefix_code;
}

SurfacePaintCellKey private_next_descendant_index_key(
    const PrivateNextDescendantIndexEntry& entry)
{
    SurfacePaintCellKey key;
    key.facet_id = entry.facet_id;
    key.level = entry.level;
    for (uint16_t depth = 0u; depth < entry.level; ++depth) {
        const uint16_t code_shift = static_cast<uint16_t>(
            2u * (kSurfacePaintMaxLevel - 1u - depth));
        const uint64_t child =
            (entry.prefix_code >> code_shift) & UINT64_C(0x3);
        key.child_path |= child << (2u * depth);
    }
    return key;
}

bool private_next_logical_value_matches(
    const PrivateNextLogicalValue& value,
    const SurfacePaintHierarchyJournalV2NodeValue& expected)
{
    return value.kind == expected.kind && value.state == expected.state;
}

PrivateNextLogicalValue private_next_compact_logical_value(
    const SurfacePaintHierarchyJournalV2NodeValue& value)
{
    return {value.kind, value.state};
}

bool private_next_expand_logical_value(
    const SurfacePaintCellKey& key,
    const PrivateNextLogicalValue& compact,
    SurfacePaintHierarchyJournalV2NodeValue& out_value)
{
    SurfacePaintHierarchyJournalV2NodeValue value;
    value.kind = compact.kind;
    if (compact.kind == SurfacePaintHierarchyNodeKind::Uniform) {
        if (!surface_paint_hierarchy_state_is_valid(compact.state))
            return false;
        value.state = compact.state;
    } else if (compact.kind == SurfacePaintHierarchyNodeKind::Mixed &&
               compact.state == SurfacePaintState::Invalid &&
               key.level < kSurfacePaintMaxLevel) {
        value.state = SurfacePaintState::Invalid;
        value.child_count = kSurfacePaintChildCount;
        for (uint8_t child = 0u; child < kSurfacePaintChildCount; ++child) {
            if (!surface_paint_child_cell_key(
                    key, static_cast<SurfacePaintChild>(child),
                    value.children[child]))
                return false;
        }
    } else {
        return false;
    }
    out_value = value;
    return true;
}

bool private_next_snapshot_node_value(
    const SurfacePaintHierarchySnapshot& snapshot,
    const SurfacePaintCellKey& key,
    SurfacePaintHierarchyJournalV2NodeValue& out_value)
{
    if (!surface_paint_cell_key_is_valid(key))
        return false;

    // Canonical snapshots contain every child of a Mixed node and no child of
    // a Uniform node. Walking at most kSurfacePaintMaxLevel ancestors therefore
    // resolves both explicit and inherited values without a model-sized index.
    SurfacePaintCellKey current = key;
    for (;;) {
        const auto found = std::lower_bound(
            snapshot.nodes.begin(), snapshot.nodes.end(), current,
            [](const SurfacePaintHierarchyNodeSnapshot& node,
               const SurfacePaintCellKey& target) { return node.key < target; });
        if (found != snapshot.nodes.end() && found->key == current) {
            SurfacePaintHierarchyJournalV2NodeValue value;
            value.kind = found->kind;
            if (found->kind == SurfacePaintHierarchyNodeKind::Uniform) {
                if (!surface_paint_hierarchy_state_is_valid(found->state))
                    return false;
                value.state = found->state;
                out_value = value;
                return true;
            }
            if (found->kind != SurfacePaintHierarchyNodeKind::Mixed ||
                current != key || key.level >= kSurfacePaintMaxLevel)
                return false;
            value.state = SurfacePaintState::Invalid;
            value.child_count = kSurfacePaintChildCount;
            for (uint8_t child = 0u; child < kSurfacePaintChildCount; ++child) {
                if (!surface_paint_child_cell_key(
                        key, static_cast<SurfacePaintChild>(child),
                        value.children[child]))
                    return false;
            }
            out_value = value;
            return true;
        }
        if (current.level == 0u)
            break;
        SurfacePaintCellKey parent;
        if (!surface_paint_parent_cell_key(current, parent))
            return false;
        current = parent;
    }

    SurfacePaintHierarchyJournalV2NodeValue implicit;
    implicit.state = snapshot.default_state;
    out_value = implicit;
    return true;
}

void private_next_hash_byte(uint64_t& hash, uint8_t value)
{
    hash ^= static_cast<uint64_t>(value);
    hash *= UINT64_C(1099511628211);
}

template<class Integer>
void private_next_hash_integer(uint64_t& hash, Integer value)
{
    using Unsigned = typename std::make_unsigned<Integer>::type;
    Unsigned encoded = static_cast<Unsigned>(value);
    for (size_t byte = 0u; byte < sizeof(Unsigned); ++byte) {
        private_next_hash_byte(
            hash, static_cast<uint8_t>(encoded & Unsigned{0xffu}));
        encoded >>= 8u;
    }
}

uint64_t private_next_transaction_hash(
    const SurfacePaintRevision& revision,
    uint32_t facet_count,
    const PrivateNextStoreFinalValue& value)
{
    // This receipt deliberately hashes logical Store identities rather than
    // physical journal slots/generations. It binds the exact stroke baseline,
    // final canonical value and amount of validated block evidence while
    // remaining stable across checkpoint relocation and allocator retirement.
    uint64_t hash = UINT64_C(14695981039346656037);
    private_next_hash_integer(hash, UINT32_C(0x35534e50)); // "PNS5"
    private_next_hash_integer(hash, revision.mesh_revision);
    private_next_hash_integer(hash, revision.domain_revision);
    private_next_hash_integer(hash, revision.commit_revision);
    private_next_hash_integer(hash, revision.stroke_id);
    private_next_hash_integer(hash, facet_count);
    private_next_hash_integer(hash, value.baseline_identity.visible_hash);
    private_next_hash_integer(hash, value.baseline_identity.structure_hash);
    private_next_hash_integer(
        hash, value.baseline_identity.explicit_node_count);
    private_next_hash_integer(hash, value.result_identity.visible_hash);
    private_next_hash_integer(hash, value.result_identity.structure_hash);
    private_next_hash_integer(
        hash, value.result_identity.explicit_node_count);
    private_next_hash_integer(hash, value.applied_record_count);
    private_next_hash_integer(hash, value.applied_delta_count);
    private_next_hash_integer(
        hash, static_cast<uint64_t>(value.touched_roots.size()));
    private_next_hash_integer(
        hash, static_cast<uint64_t>(value.physical_touched_roots.size()));
    // Zero is reserved throughout renderer qualification as "unqualified".
    return hash == 0u ? UINT64_C(1) : hash;
}

struct FrozenHeightRootInput {
    SurfacePaintHostVector<HeightRootLastUse> uses;
    uint64_t base_segment = 0u, end_segment = 0u;
};

class PrivateNextStoreWorker
{
public:
    PrivateNextStoreWorker(
        std::shared_ptr<const SurfacePaintSparseHierarchy> baseline,
        const SurfacePaintRevision& revision,
        uint32_t facet_count,
        size_t node_budget,
        const GpuPaintSparseHierarchyStoreOwner& baseline_owner) :
        m_revision(revision),
        m_facet_count(facet_count),
        m_node_budget(node_budget),
        m_baseline_owner(baseline_owner)
    {
        m_thread = std::thread(
            [this, baseline = std::move(baseline)]() mutable {
                try {
                    run(std::move(baseline));
                } catch (const SurfacePaintHostMemoryExceeded&) {
                    m_host_memory_failed.store(true, std::memory_order_release);
                    gpu_paint_log_host_memory_rejection("private_next_worker", m_revision.stroke_id);
                    const auto memory = surface_paint_host_memory().stats();
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_private_next_store stroke_id=" << m_revision.stroke_id
                            << " result=host_byte_budget_exceeded host_used_bytes=" << memory.used_bytes
                            << " host_limit_bytes=" << memory.limit_bytes << " host_request_bytes=" << memory.rejected_bytes;
                    });
                    fail_worker();
                } catch (const std::exception&) {
                    fail_worker();
                } catch (...) {
                    fail_worker();
                }
            });
    }

    ~PrivateNextStoreWorker()
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stopping = true;
            m_accepting = false;
            m_tasks.clear();
        }
        m_cv.notify_all();
        if (m_thread.joinable())
            m_thread.join();
    }

    PrivateNextStoreWorker(const PrivateNextStoreWorker&) = delete;
    PrivateNextStoreWorker& operator=(const PrivateNextStoreWorker&) = delete;

    // Resource exhaustion must remain visible even if optional preparation fails.
    bool memory_budget_failure() const { return m_host_memory_failed.load(std::memory_order_acquire); }
    bool node_budget_failure(uint64_t& required, uint64_t& budget) const
    {
        required = m_node_budget_required.load(std::memory_order_acquire);
        budget = m_node_budget;
        return required != 0u;
    }

    bool failed() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_failed;
    }

    void take_consumed_blocks(
        std::vector<GpuPaintPersistentHierarchyJournalConsumedBlock>& out)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        // A failed worker no longer retains recoverable private state. Keep
        // any as-yet unacknowledged raw blocks available to the legacy replay.
        if (m_failed || m_stopping) return;
        out.swap(m_consumed_blocks);
    }

    bool enqueue(std::vector<PrivateNextStoreInputBlock>&& blocks,
                 uint64_t completed_absolute_segment = 0u)
    {
        if (blocks.empty() && completed_absolute_segment == 0u)
            return true;
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_accepting || m_stopping || m_failed || m_done)
            return false;
        Task task;
        task.blocks = std::move(blocks);
        task.completed_absolute_segment = completed_absolute_segment;
        m_tasks.emplace_back(std::move(task));
        m_cv.notify_one();
        return true;
    }

    bool height_input_frozen() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_height_input_frozen;
    }

    bool freeze_height_input(std::shared_ptr<FrozenHeightRootInput> input)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_height_input_frozen) return true;
        if (!input || !m_accepting || m_stopping || m_failed || m_done) return false;
        Task task;
        task.frozen_height_input = std::move(input);
        m_tasks.emplace_back(std::move(task));
        m_height_input_frozen = true;
        m_cv.notify_one();
        return true;
    }

    bool request_finalize(std::vector<PrivateNextStoreInputBlock>&& blocks,
                          uint64_t tail_record_count,
                          uint64_t completed_absolute_segment,
                          const CanonicalRebaseContext& context)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_accepting || m_stopping || m_failed || m_done ||
            m_finalize_requested)
            return false;
        Task task;
        task.blocks = std::move(blocks);
        task.final = true;
        task.tail_record_count = tail_record_count;
        task.completed_absolute_segment = completed_absolute_segment;
        task.rebase_context = context;
        m_tasks.emplace_back(std::move(task));
        m_accepting = false;
        m_finalize_requested = true;
        m_finalize_requested_us = PaintProfiling::timestamp_us();
        m_cv.notify_one();
        return true;
    }

    enum class FinalizePoll : uint8_t {
        Pending = 0,
        Ready,
        Failed
    };

    FinalizePoll poll_finalize(uint64_t& out_worker_us)
    {
        bool terminal = false;
        bool succeeded = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_finalize_requested)
                return FinalizePoll::Failed;
            terminal = m_done || m_failed;
            succeeded = m_done && !m_failed && m_final.ready;
            if (terminal && m_finalize_completed_us >=
                                m_finalize_requested_us)
                out_worker_us = m_finalize_completed_us -
                    m_finalize_requested_us;
        }
        if (!terminal)
            return FinalizePoll::Pending;

        // The worker publishes its terminal flag immediately before return.
        // Joining only after observing that flag cannot wait for hierarchy
        // work; it merely retires the finished OS thread handle.
        if (m_thread.joinable())
            m_thread.join();
        std::lock_guard<std::mutex> lock(m_mutex);
        if (succeeded) {
            m_final.worker_wait_us = out_worker_us;
            return FinalizePoll::Ready;
        }
        return FinalizePoll::Failed;
    }

    bool take(PrivateNextStoreFinalValue& out)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_done || m_failed || !m_final.ready || m_taken)
            return false;
        out = std::move(m_final);
        m_taken = true;
        return true;
    }

    bool receipt(uint64_t& out_transaction_hash,
                 uint64_t& out_applied_record_count,
                 uint64_t& out_applied_delta_count,
                 uint64_t& out_tail_record_count,
                 uint32_t& out_touched_root_count,
                 uint32_t& out_physical_touched_root_count) const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_done || m_failed || !m_final.ready)
            return false;
        out_transaction_hash = m_final.transaction_hash;
        out_applied_record_count = m_final.applied_record_count;
        out_applied_delta_count = m_final.applied_delta_count;
        out_tail_record_count = m_final.tail_record_count;
        out_touched_root_count = static_cast<uint32_t>(
            m_final.touched_roots.size());
        out_physical_touched_root_count = static_cast<uint32_t>(
            m_final.physical_touched_roots.size());
        return true;
    }

private:
    struct Task {
        std::vector<PrivateNextStoreInputBlock> blocks;
        bool final = false;
        uint64_t tail_record_count = 0u;
        CanonicalRebaseContext rebase_context;
        uint64_t completed_absolute_segment = 0u;
        std::shared_ptr<FrozenHeightRootInput> frozen_height_input;
    };

    void release_optional_root_preparation_under_pressure()
    {
        if (m_height_root_preparation_disabled) return;
        const auto memory = surface_paint_host_memory().stats();
        if (memory.used_bytes <= memory.limit_bytes - memory.limit_bytes / 4u) return;
        // Leave dynamic headroom for required journal/Store work. The exact
        // final path can always recompute these optional root identities.
        m_completed_root_batches.clear();
        m_height_root_completion = {};
        m_height_root_preparation_disabled = true;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_completed_root_prepare stroke_id=" << m_revision.stroke_id
                << " result=optional_pressure_release host_used_bytes=" << memory.used_bytes
                << " host_limit_bytes=" << memory.limit_bytes << " live_store_mutated=0";
        });
    }

    void prepare_completed_height_roots(Task& task,
        const PrivateNextRootPartitions& partitions, const PrivateNextStoreFinalValue& final)
    {
        release_optional_root_preparation_under_pressure();
        if (m_height_root_preparation_disabled || m_deferred_replay_required) return;
        const auto previous_rejections = surface_paint_host_memory_thread_rejections();
        const uint64_t started = PaintProfiling::timestamp_us();
        try {
            m_completed_absolute_segment = std::max(m_completed_absolute_segment, task.completed_absolute_segment);
            const bool freezing = task.frozen_height_input != nullptr;
            if (freezing && !m_height_root_completion.initialize(
                std::move(task.frozen_height_input->uses), task.frozen_height_input->base_segment,
                task.frozen_height_input->end_segment, m_facet_count)) {
                m_height_root_preparation_disabled = true;
                return;
            }
            if (!m_height_root_completion.valid()) return;
            std::vector<uint32_t> completed;
            if (!m_height_root_completion.take_completed(m_completed_absolute_segment, completed)) {
                m_height_root_preparation_disabled = true;
                return;
            }
            if (freezing && m_completed_absolute_segment >= m_height_root_completion.base()) {
                // These roots were consumed before wire-prefix compaction and
                // have no use in the remaining, now-frozen input.
                for (const auto& partition : partitions)
                    if (!m_height_root_completion.has_remaining_use(partition.first))
                        completed.push_back(partition.first);
            }
            std::sort(completed.begin(), completed.end());
            completed.erase(std::unique(completed.begin(), completed.end()), completed.end());
            if (task.final) PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_completed_root_terminal_seal"
                    << " stroke_id=" << m_revision.stroke_id
                    << " result=watermark_accepted"
                    << " completed_absolute_segment="
                    << m_completed_absolute_segment
                    << " terminal_roots=" << completed.size();
            });
            SurfacePaintHierarchySnapshot snapshot;
            snapshot.default_state = final.baseline_snapshot.default_state;
            std::vector<SurfacePaintCellKey> roots;
            roots.reserve(completed.size());
            for (uint32_t facet : completed) {
                const auto found = partitions.find(facet);
                if (found == partitions.end()) continue; // no logical write
                roots.push_back(surface_paint_root_cell_key(facet));
                snapshot.nodes.insert(snapshot.nodes.end(), found->second.begin(), found->second.end());
            }
            if (roots.empty()) return;
            SurfacePaintSparseStructuralCompletedRoots prepared;
            if (!SurfacePaintSparseStructuralCompletedRoots::prepare(
                    final.baseline_receipt, snapshot, roots, prepared)) {
                m_height_root_preparation_disabled = true;
                return;
            }
            const size_t replacement_count = prepared.size();
            m_completed_root_batches.emplace_back(std::move(prepared));
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_completed_root_prepare stroke_id=" << m_revision.stroke_id
                    << " result=prepared completed_absolute_segment=" << m_completed_absolute_segment
                    << " roots=" << replacement_count << " nodes=" << snapshot.nodes.size()
                    << " elapsed_us=" << PaintProfiling::timestamp_us() - started
                    << " final_task=" << (task.final ? 1 : 0)
                    << " input_frozen=1 journal_consumed=1 live_store_mutated=0";
            });
            release_optional_root_preparation_under_pressure();
        } catch (const std::bad_alloc&) {
            // This is optional cached preparation. Drop it before retrying the
            // established exact final path; actual journal/Store admission is
            // still enforced by the same ledger and is never suppressed.
            m_completed_root_batches.clear();
            m_height_root_completion = {};
            m_height_root_preparation_disabled = true;
            surface_paint_host_memory_thread_rejections() = previous_rejections;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_completed_root_prepare stroke_id=" << m_revision.stroke_id
                    << " result=optional_budget_fallback live_store_mutated=0";
            });
        }
    }

    void log_block_failure(
        const char* stage,
        uint64_t update_serial,
        GpuPaintPersistentHierarchyJournalStatus status,
        const GpuPaintPersistentHierarchyJournalReport& report,
        const SurfacePaintSparseStructuralIdentity& baseline_identity) const
    {
        // This is deliberately failure-only. The background private-next
        // worker normally advances immutable journal blocks without emitting
        // per-block telemetry; when lineage diverges, retain the first exact
        // logical before-value so the failure can be tied to Store structure
        // without dumping or rescanning the hierarchy.
        const SurfacePaintCellKey& key = report.before_mismatch_key;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_private_next_failure"
                << " source=private_next_worker"
                << " stage=" << stage
                << " stroke_id=" << m_revision.stroke_id
                << " update_serial=" << update_serial
                << " status="
                << gpu_paint_persistent_hierarchy_journal_status_name(status)
                << " before_mismatch="
                << PaintProfiling::bool_flag(
                       report.before_mismatch_valid)
                << " delta_index="
                << report.before_mismatch_delta_index
                << " facet_id=" << key.facet_id
                << " level=" << key.level
                << " child_path_lo="
                << static_cast<uint32_t>(key.child_path & 0xffffffffu)
                << " child_path_hi="
                << static_cast<uint32_t>(key.child_path >> 32u)
                << " actual_kind=" << static_cast<uint32_t>(
                       report.before_mismatch_actual.kind)
                << " actual_state=" << static_cast<uint32_t>(
                       report.before_mismatch_actual.state)
                << " actual_child_count=" << static_cast<uint32_t>(
                       report.before_mismatch_actual.child_count)
                << " expected_kind=" << static_cast<uint32_t>(
                       report.before_mismatch_expected.kind)
                << " expected_state=" << static_cast<uint32_t>(
                       report.before_mismatch_expected.state)
                << " expected_child_count=" << static_cast<uint32_t>(
                       report.before_mismatch_expected.child_count)
                << " baseline_visible_hash=" << baseline_identity.visible_hash
                << " baseline_structure_hash="
                << baseline_identity.structure_hash
                << " baseline_explicit_node_count="
                << baseline_identity.explicit_node_count;
        });
    }

    void log_cross_block_chain_failure(
        uint64_t update_serial,
        const SurfacePaintCellKey& key,
        const PrivateNextLogicalValue& actual,
        const SurfacePaintHierarchyJournalV2NodeValue& expected) const
    {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_private_next_failure"
                << " source=private_next_worker"
                << " stage=cross_block_logical_chain"
                << " stroke_id=" << m_revision.stroke_id
                << " update_serial=" << update_serial
                << " status=before_mismatch"
                << " before_mismatch=1"
                << " facet_id=" << key.facet_id
                << " level=" << key.level
                << " child_path_lo="
                << static_cast<uint32_t>(key.child_path & 0xffffffffu)
                << " child_path_hi="
                << static_cast<uint32_t>(key.child_path >> 32u)
                << " actual_kind=" << static_cast<uint32_t>(actual.kind)
                << " actual_state=" << static_cast<uint32_t>(actual.state)
                << " expected_kind="
                << static_cast<uint32_t>(expected.kind)
                << " expected_state="
                << static_cast<uint32_t>(expected.state);
        });
    }

    uint64_t descendant_index_entry_count() const
    {
        uint64_t count = 0u;
        for (const PrivateNextDescendantIndexRun& run :
             m_descendant_index) {
            count += static_cast<uint64_t>(run.size());
        }
        return count;
    }

    bool publish_descendant_index_run(
        PrivateNextDescendantIndexRun& pending,
        PrivateNextStoreFinalValue& final)
    {
        if (pending.empty())
            return true;

        const uint64_t publish_started_us = PaintProfiling::timestamp_us();
        std::sort(pending.begin(), pending.end(),
                  private_next_descendant_index_entry_less);

        // Different hierarchy levels can have the same aligned endpoint only
        // along one all-zero descendant chain. The deepest key is a valid
        // witness for every ancestor the shallower key could prove, so retain
        // one compact entry per (facet, prefix-code) endpoint in each run.
        size_t write_index = 0u;
        for (size_t read_index = 0u; read_index < pending.size();
             ++read_index) {
            const PrivateNextDescendantIndexEntry candidate =
                pending[read_index];
            if (write_index != 0u &&
                private_next_descendant_index_same_endpoint(
                    pending[write_index - 1u], candidate)) {
                PrivateNextDescendantIndexEntry& retained =
                    pending[write_index - 1u];
                if (candidate.level > retained.level ||
                    (candidate.level == retained.level &&
                     candidate.first_block_ordinal <
                         retained.first_block_ordinal))
                    retained = candidate;
                continue;
            }
            pending[write_index++] = candidate;
        }
        pending.resize(write_index);

        if (m_descendant_index.capacity() <
            kPrivateNextDescendantIndexMaxRuns + 1u)
            m_descendant_index.reserve(
                kPrivateNextDescendantIndexMaxRuns + 1u);
        m_descendant_index.emplace_back(std::move(pending));

        // A fixed run bound makes lookup a constant number of lower_bounds:
        // O(R log N) with R <= 8, hence O(log N). If the bound is crossed,
        // merge only the two smallest runs. This size-tiered policy avoids
        // periodically copying the full accumulated index and keeps normal
        // full-checkpoint runs balanced without touching the largest history.
        if (m_descendant_index.size() >
            kPrivateNextDescendantIndexMaxRuns) {
            size_t first_run = 0u;
            size_t second_run = 1u;
            if (m_descendant_index[second_run].size() <
                m_descendant_index[first_run].size())
                std::swap(first_run, second_run);
            for (size_t run_index = 2u;
                 run_index < m_descendant_index.size(); ++run_index) {
                const size_t run_size =
                    m_descendant_index[run_index].size();
                if (run_size < m_descendant_index[first_run].size()) {
                    second_run = first_run;
                    first_run = run_index;
                } else if (run_size <
                           m_descendant_index[second_run].size()) {
                    second_run = run_index;
                }
            }

            const PrivateNextDescendantIndexRun& first =
                m_descendant_index[first_run];
            const PrivateNextDescendantIndexRun& second =
                m_descendant_index[second_run];
            if (second.size() >
                std::numeric_limits<size_t>::max() - first.size())
                return false;
            PrivateNextDescendantIndexRun merged;
            merged.reserve(first.size() + second.size());
            size_t first_index = 0u;
            size_t second_index = 0u;
            while (first_index < first.size() ||
                   second_index < second.size()) {
                if (first_index == first.size()) {
                    merged.emplace_back(second[second_index++]);
                    continue;
                }
                if (second_index == second.size()) {
                    merged.emplace_back(first[first_index++]);
                    continue;
                }
                const PrivateNextDescendantIndexEntry& first_entry =
                    first[first_index];
                const PrivateNextDescendantIndexEntry& second_entry =
                    second[second_index];
                if (private_next_descendant_index_entry_less(
                        first_entry, second_entry)) {
                    merged.emplace_back(first_entry);
                    ++first_index;
                    continue;
                }
                if (private_next_descendant_index_entry_less(
                        second_entry, first_entry)) {
                    merged.emplace_back(second_entry);
                    ++second_index;
                    continue;
                }

                // Equal aligned endpoints lie on one all-zero chain. Keep
                // its deepest witness and, on an exact tie, the earliest
                // strictly-prior block ordinal.
                PrivateNextDescendantIndexEntry retained = first_entry;
                if (second_entry.level > retained.level ||
                    (second_entry.level == retained.level &&
                     second_entry.first_block_ordinal <
                         retained.first_block_ordinal))
                    retained = second_entry;
                merged.emplace_back(retained);
                ++first_index;
                ++second_index;
            }

            const size_t retained_run = std::min(first_run, second_run);
            const size_t removed_run = std::max(first_run, second_run);
            m_descendant_index[retained_run] = std::move(merged);
            m_descendant_index.erase(
                m_descendant_index.begin() + removed_run);
            ++final.descendant_index_compaction_count;
        }
        final.descendant_index_publish_us +=
            PaintProfiling::timestamp_us() - publish_started_us;
        return true;
    }

    bool find_strictly_prior_descendant_mutation(
        const SurfacePaintCellKey& ancestor,
        uint64_t current_block_ordinal,
        SurfacePaintCellKey& out_descendant,
        uint64_t& out_evidence_block_ordinal,
        PrivateNextStoreFinalValue& final)
    {
        if (!surface_paint_cell_key_is_valid(ancestor) ||
            ancestor.level >= kSurfacePaintMaxLevel ||
            current_block_ordinal <= 1u)
            return false;

        uint64_t ancestor_code = 0u;
        if (!private_next_descendant_prefix_code(ancestor, ancestor_code))
            return false;
        const uint16_t suffix_bits = static_cast<uint16_t>(
            2u * (kSurfacePaintMaxLevel - ancestor.level));
        const uint64_t descendant_code_end =
            ancestor_code + (UINT64_C(1) << suffix_bits);
        ++final.descendant_index_query_count;
        uint32_t query_probe_count = 0u;

        PrivateNextDescendantIndexEntry lower_bound_key;
        lower_bound_key.facet_id = ancestor.facet_id;
        lower_bound_key.prefix_code = ancestor_code;
        for (const PrivateNextDescendantIndexRun& run :
             m_descendant_index) {
            auto candidate = std::lower_bound(
                run.begin(), run.end(), lower_bound_key,
                private_next_descendant_index_entry_less);
            if (candidate == run.end() ||
                candidate->facet_id != ancestor.facet_id ||
                candidate->prefix_code >= descendant_code_end)
                continue;

            ++query_probe_count;
            // The interval start may contain an equal or shallower all-zero
            // path. It cannot prove a strict descendant, while the next code
            // is the only additional candidate this sorted run can require.
            if (candidate->prefix_code == ancestor_code &&
                candidate->level <= ancestor.level) {
                ++candidate;
                if (candidate == run.end() ||
                    candidate->facet_id != ancestor.facet_id ||
                    candidate->prefix_code >= descendant_code_end)
                    continue;
                ++query_probe_count;
            }
            if (candidate->first_block_ordinal == 0u ||
                candidate->first_block_ordinal >= current_block_ordinal)
                continue;

            const SurfacePaintCellKey descendant =
                private_next_descendant_index_key(*candidate);
            if (descendant.level <= ancestor.level ||
                !surface_paint_cell_is_ancestor(ancestor, descendant))
                continue;
            out_descendant = descendant;
            out_evidence_block_ordinal =
                candidate->first_block_ordinal;
            ++final.descendant_index_hit_count;
            final.descendant_index_probe_count += query_probe_count;
            final.descendant_index_max_probe_count = std::max(
                final.descendant_index_max_probe_count,
                query_probe_count);
            return true;
        }
        final.descendant_index_probe_count += query_probe_count;
        final.descendant_index_max_probe_count = std::max(
            final.descendant_index_max_probe_count, query_probe_count);
        return false;
    }

    bool reconcile_canonical_checkpoint_boundary(
        uint64_t update_serial,
        const SurfacePaintHierarchySnapshot& original_baseline,
        const SurfacePaintHierarchySnapshot& current,
        SurfacePaintHierarchyJournalV2& journal,
        PrivateNextStoreFinalValue& final)
    {
        const bool has_prior_applied_block = final.applied_block_count != 0u;
        const uint64_t current_block_ordinal =
            static_cast<uint64_t>(final.applied_block_count) + 1u;
        const size_t original_delta_count = journal.deltas.size();
        size_t write_index = 0u;
        uint64_t reconciled_count = 0u;
        uint64_t implicit_ancestor_rebase_count = 0u;
        uint64_t canonical_lineage_rebase_count = 0u;
        uint64_t implicit_ancestor_noop_count = 0u;
        uint64_t canonical_lineage_noop_count = 0u;
        bool first_implicit_evidence_valid = false;
        bool first_canonical_lineage_valid = false;
        SurfacePaintCellKey first_canonical_lineage_key;
        SurfacePaintHierarchyJournalV2NodeValue
            first_canonical_authority_before;
        SurfacePaintHierarchyJournalV2NodeValue first_canonical_raw_after;
        SurfacePaintCellKey first_implicit_ancestor;
        SurfacePaintCellKey first_implicit_descendant;
        SurfacePaintHierarchyJournalV2NodeValue
            first_implicit_authority_before;
        SurfacePaintHierarchyJournalV2NodeValue first_implicit_raw_after;
        uint64_t first_implicit_evidence_block_ordinal = 0u;
        const bool track_descendant_evidence =
            !m_deferred_replay_required;
        // Grow only with genuinely first-observed keys. Reserving the complete
        // delta count would retain model-sized spare capacity in revisit-heavy
        // blocks after this vector becomes an immutable index run.
        PrivateNextDescendantIndexRun pending_descendant_evidence;

        for (size_t read_index = 0u; read_index < original_delta_count;
             ++read_index) {
            SurfacePaintHierarchyJournalV2Delta& delta =
                journal.deltas[read_index];
            const SurfacePaintHierarchyJournalV2NodeValue raw_before =
                delta.before;
            const SurfacePaintHierarchyJournalV2NodeValue raw_after =
                delta.after;
            const PrivateNextLogicalKey logical_key =
                private_next_logical_key(delta.key);
            const auto prior = logical_chain().find(logical_key);
            if (prior != logical_chain().end() &&
                !private_next_logical_value_matches(
                    prior->second.latest_after,
                    raw_before)) {
                // A raw after->before discontinuity is never a canonicalization
                // artifact. Reject it before considering the narrow structural
                // reconciliation below, exactly as the final all-block visitor
                // would reject the same transaction.
                log_cross_block_chain_failure(update_serial, delta.key,
                                              prior->second.latest_after,
                                              raw_before);
                return false;
            }

            bool canonical_boundary_noop = false;
            if (!m_deferred_replay_required && has_prior_applied_block &&
                delta.before.kind == SurfacePaintHierarchyNodeKind::Mixed &&
                delta.after.kind == SurfacePaintHierarchyNodeKind::Uniform) {
                SurfacePaintHierarchyJournalV2NodeValue actual_current;
                if (private_next_snapshot_node_value(
                        current, delta.key, actual_current) &&
                    actual_current == delta.after) {
                    // Two independent facts prove that this is the checkpoint
                    // representation gap rather than a stale Store baseline:
                    // either the same logical key ended the preceding raw block
                    // as Mixed, or the immutable stroke baseline itself was
                    // Mixed. The CPU can only be Uniform now because an earlier
                    // successfully applied block canonically collapsed it.
                    bool raw_lineage_proves_mixed =
                        prior != logical_chain().end();
                    if (!raw_lineage_proves_mixed) {
                        SurfacePaintHierarchyJournalV2NodeValue
                            original_before;
                        raw_lineage_proves_mixed =
                            private_next_snapshot_node_value(
                                original_baseline, delta.key,
                                original_before) &&
                            original_before == delta.before;
                    }
                    canonical_boundary_noop = raw_lineage_proves_mixed;
                }
            }

            bool canonical_lineage_rebase = false;
            bool implicit_ancestor_rebase = false;
            SurfacePaintCellKey descendant_evidence;
            uint64_t descendant_evidence_block_ordinal = 0u;
            if (!canonical_boundary_noop &&
                !m_deferred_replay_required && has_prior_applied_block &&
                raw_before.kind == SurfacePaintHierarchyNodeKind::Mixed &&
                raw_before.state == SurfacePaintState::Invalid) {
                SurfacePaintHierarchyJournalV2NodeValue actual_current;
                const bool current_is_canonical_uniform =
                    private_next_snapshot_node_value(
                        current, delta.key, actual_current) &&
                    actual_current.kind ==
                        SurfacePaintHierarchyNodeKind::Uniform;
                const bool same_key_raw_lineage =
                    prior != logical_chain().end();
                bool descendant_raw_lineage = false;
                if (current_is_canonical_uniform &&
                    !same_key_raw_lineage) {
                    descendant_raw_lineage =
                        find_strictly_prior_descendant_mutation(
                            delta.key, current_block_ordinal,
                            descendant_evidence,
                            descendant_evidence_block_ordinal, final);
                }
                if (current_is_canonical_uniform &&
                    (same_key_raw_lineage || descendant_raw_lineage)) {
                    // A deeper physical write expands all of its GPU ancestors
                    // to Mixed, but no explicit journal record is required for
                    // that derived expansion. It may also leave the same key's
                    // raw after-value Mixed across a checkpoint after the CPU
                    // canonicalizer has collapsed four equal children. In both
                    // cases the independently verified raw chain proves the
                    // physical Mixed lineage, while current supplies the exact
                    // canonical authority value. Rebase only that before-value;
                    // unrelated or discontinuous raw lineage still fails closed.
                    delta.before = actual_current;
                    canonical_lineage_rebase = same_key_raw_lineage;
                    implicit_ancestor_rebase = descendant_raw_lineage;
                    if (canonical_lineage_rebase) {
                        ++canonical_lineage_rebase_count;
                        if (!first_canonical_lineage_valid) {
                            first_canonical_lineage_valid = true;
                            first_canonical_lineage_key = delta.key;
                            first_canonical_authority_before = actual_current;
                            first_canonical_raw_after = raw_after;
                        }
                    } else if (implicit_ancestor_rebase) {
                        ++implicit_ancestor_rebase_count;
                    }
                    if (implicit_ancestor_rebase &&
                        !first_implicit_evidence_valid) {
                        first_implicit_evidence_valid = true;
                        first_implicit_ancestor = delta.key;
                        first_implicit_descendant = descendant_evidence;
                        first_implicit_authority_before = actual_current;
                        first_implicit_raw_after = raw_after;
                        first_implicit_evidence_block_ordinal =
                            descendant_evidence_block_ordinal;
                    }
                }
            }

            // Advance the independent raw logical-chain receipt using the GPU
            // value, not the canonical CPU value. This preserves proof across
            // any number of checkpoint relocations and catches duplicate or
            // reordered blocks without retaining their raw payloads.
            if (prior == logical_chain().end()) {
                PrivateNextLogicalChain chain;
                chain.first_before =
                    private_next_compact_logical_value(raw_before);
                chain.replay_first_before =
                    private_next_compact_logical_value(
                        implicit_ancestor_rebase ? delta.before : raw_before);
                chain.latest_after =
                    private_next_compact_logical_value(raw_after);
                chain.first_block_ordinal = current_block_ordinal;
                const auto inserted =
                    logical_chain().emplace(logical_key, chain);
                if (!inserted.second)
                    return false;
                if (track_descendant_evidence && delta.key.level != 0u) {
                    PrivateNextDescendantIndexEntry evidence;
                    if (!private_next_descendant_prefix_code(
                            delta.key, evidence.prefix_code))
                        return false;
                    evidence.first_block_ordinal = current_block_ordinal;
                    evidence.facet_id = delta.key.facet_id;
                    evidence.level = delta.key.level;
                    pending_descendant_evidence.emplace_back(evidence);
                }
            } else {
                prior->second.latest_after =
                    private_next_compact_logical_value(raw_after);
            }

            if (canonical_boundary_noop) {
                ++reconciled_count;
                continue;
            }
            if ((canonical_lineage_rebase || implicit_ancestor_rebase) &&
                delta.before == delta.after) {
                if (canonical_lineage_rebase)
                    ++canonical_lineage_noop_count;
                else
                    ++implicit_ancestor_noop_count;
                continue;
            }
            if (write_index != read_index)
                journal.deltas[write_index] = std::move(delta);
            ++write_index;
        }
        journal.deltas.resize(write_index);
        if (!publish_descendant_index_run(
                pending_descendant_evidence, final))
            return false;
        final.canonical_boundary_noop_count += reconciled_count;
        final.implicit_ancestor_rebase_count +=
            implicit_ancestor_rebase_count;
        final.canonical_lineage_rebase_count +=
            canonical_lineage_rebase_count;
        if (canonical_lineage_rebase_count != 0u) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_private_next_store"
                    << " stroke_id=" << m_revision.stroke_id
                    << " result=canonical_lineage_rebased"
                    << " update_serial=" << update_serial
                    << " current_block_ordinal=" << current_block_ordinal
                    << " rebased_delta_count="
                    << canonical_lineage_rebase_count
                    << " canonical_noop_delta_count="
                    << canonical_lineage_noop_count
                    << " input_delta_count=" << original_delta_count
                    << " remaining_delta_count=" << journal.deltas.size()
                    << " facet_id="
                    << first_canonical_lineage_key.facet_id
                    << " level=" << first_canonical_lineage_key.level
                    << " child_path_lo=" << static_cast<uint32_t>(
                           first_canonical_lineage_key.child_path &
                           0xffffffffu)
                    << " child_path_hi=" << static_cast<uint32_t>(
                           first_canonical_lineage_key.child_path >> 32u)
                    << " authority_before_state="
                    << static_cast<uint32_t>(
                           first_canonical_authority_before.state)
                    << " raw_after_kind=" << static_cast<uint32_t>(
                           first_canonical_raw_after.kind)
                    << " raw_after_state=" << static_cast<uint32_t>(
                           first_canonical_raw_after.state)
                    << " proof=raw_same_key_chain"
                    << " generic_authority_apply_relaxed=0"
                    << " full_chain_revisit=0";
            });
        }
        if (reconciled_count != 0u) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_private_next_store"
                    << " stroke_id=" << m_revision.stroke_id
                    << " result=canonical_boundary_reconciled"
                    << " update_serial=" << update_serial
                    << " reconciled_delta_count=" << reconciled_count
                    << " input_delta_count=" << original_delta_count
                    << " remaining_delta_count=" << journal.deltas.size()
                    << " raw_cross_block_chain=verified"
                    << " full_chain_revisit=0";
            });
        }
        if (implicit_ancestor_rebase_count != 0u) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_private_next_store"
                    << " stroke_id=" << m_revision.stroke_id
                    << " result=implicit_ancestor_rebased"
                    << " update_serial=" << update_serial
                    << " current_block_ordinal=" << current_block_ordinal
                    << " rebased_delta_count="
                    << implicit_ancestor_rebase_count
                    << " canonical_noop_delta_count="
                    << implicit_ancestor_noop_count
                    << " input_delta_count=" << original_delta_count
                    << " remaining_delta_count=" << journal.deltas.size()
                    << " ancestor_facet_id="
                    << first_implicit_ancestor.facet_id
                    << " ancestor_level=" << first_implicit_ancestor.level
                    << " ancestor_child_path_lo="
                    << static_cast<uint32_t>(
                           first_implicit_ancestor.child_path & 0xffffffffu)
                    << " ancestor_child_path_hi="
                    << static_cast<uint32_t>(
                           first_implicit_ancestor.child_path >> 32u)
                    << " authority_before_kind="
                    << static_cast<uint32_t>(
                           first_implicit_authority_before.kind)
                    << " authority_before_state="
                    << static_cast<uint32_t>(
                           first_implicit_authority_before.state)
                    << " raw_after_kind="
                    << static_cast<uint32_t>(first_implicit_raw_after.kind)
                    << " raw_after_state="
                    << static_cast<uint32_t>(first_implicit_raw_after.state)
                    << " descendant_level="
                    << first_implicit_descendant.level
                    << " descendant_child_path_lo="
                    << static_cast<uint32_t>(
                           first_implicit_descendant.child_path & 0xffffffffu)
                    << " descendant_child_path_hi="
                    << static_cast<uint32_t>(
                           first_implicit_descendant.child_path >> 32u)
                    << " evidence_block_ordinal="
                    << first_implicit_evidence_block_ordinal
                    << " proof=strict_prior_descendant_mutation"
                    << " descendant_lookup=facet_prefix_flat_runs"
                    << " descendant_full_table_scan=0"
                    << " generic_authority_apply_relaxed=0"
                    << " drag_hot_path_changed=0";
            });
        }
        return true;
    }

    bool build_deferred_replay_journal(
        SurfacePaintHierarchyJournalV2& out_journal) const
    {
        SurfacePaintHierarchyJournalV2 journal;
        journal.revision = m_revision;
        journal.facet_count = m_facet_count;
        journal.deltas.reserve(logical_chain().size());
        for (const auto& item : logical_chain()) {
            const PrivateNextLogicalKey& compact_key = item.first;
            const PrivateNextLogicalChain& chain = item.second;
            if (chain.replay_first_before.kind ==
                    chain.latest_after.kind &&
                chain.replay_first_before.state ==
                    chain.latest_after.state)
                continue;

            SurfacePaintHierarchyJournalV2Delta delta;
            delta.key.facet_id = compact_key.facet_id;
            delta.key.level = compact_key.level;
            delta.key.child_path = compact_key.child_path;
            if (!private_next_expand_logical_value(
                    delta.key, chain.replay_first_before, delta.before) ||
                !private_next_expand_logical_value(
                    delta.key, chain.latest_after, delta.after))
                return false;
            journal.deltas.emplace_back(std::move(delta));
        }
        std::sort(
            journal.deltas.begin(), journal.deltas.end(),
            [](const SurfacePaintHierarchyJournalV2Delta& lhs,
               const SurfacePaintHierarchyJournalV2Delta& rhs) {
                return lhs.key < rhs.key;
            });
        if (!surface_paint_hierarchy_journal_v2_is_canonical(journal))
            return false;
        out_journal = std::move(journal);
        return true;
    }

    void log_deferred_replay_armed(
        uint64_t update_serial,
        const GpuPaintPersistentHierarchyJournalReport& report) const
    {
        const SurfacePaintCellKey& key = report.before_mismatch_key;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_private_next_store"
                << " stroke_id=" << m_revision.stroke_id
                << " result=deferred_replay_armed"
                << " update_serial=" << update_serial
                << " reason=canonical_checkpoint_baseline_divergence"
                << " delta_index=" << report.before_mismatch_delta_index
                << " facet_id=" << key.facet_id
                << " level=" << key.level
                << " child_path_lo="
                << static_cast<uint32_t>(key.child_path & 0xffffffffu)
                << " child_path_hi="
                << static_cast<uint32_t>(key.child_path >> 32u)
                << " actual_kind=" << static_cast<uint32_t>(
                       report.before_mismatch_actual.kind)
                << " actual_state=" << static_cast<uint32_t>(
                       report.before_mismatch_actual.state)
                << " expected_kind=" << static_cast<uint32_t>(
                       report.before_mismatch_expected.kind)
                << " expected_state=" << static_cast<uint32_t>(
                       report.before_mismatch_expected.state)
                << " raw_cross_block_chain=verified"
                << " raw_payload_retained=0"
                << " fallback=canonical_delta_replay";
        });
    }

    bool mark_touched_root(
        uint32_t facet_id,
        std::vector<uint64_t>& words,
        std::vector<SurfacePaintCellKey>& roots) const
    {
        if (facet_id >= m_facet_count ||
            (facet_id >> 6u) >= words.size())
            return false;
        const uint64_t mask = UINT64_C(1) << (facet_id & 63u);
        uint64_t& word = words[facet_id >> 6u];
        if ((word & mask) == 0u) {
            word |= mask;
            roots.emplace_back(surface_paint_root_cell_key(facet_id));
        }
        return true;
    }

    bool collect_block_facets(
        const SurfacePaintHierarchyJournalV2& journal,
        std::vector<uint32_t>& out_facets) const
    {
        out_facets.clear();
        out_facets.reserve(journal.deltas.size());
        uint32_t previous = 0u;
        bool have_previous = false;
        for (const SurfacePaintHierarchyJournalV2Delta& delta :
             journal.deltas) {
            const uint32_t facet_id = delta.key.facet_id;
            if (facet_id >= m_facet_count ||
                (have_previous && facet_id < previous))
                return false;
            if (!have_previous || facet_id != previous) {
                out_facets.emplace_back(facet_id);
                previous = facet_id;
                have_previous = true;
            }
        }
        return true;
    }

    bool build_root_partition_snapshot(
        const SurfacePaintHierarchySnapshot& baseline,
        const PrivateNextRootPartitions& partitions,
        const std::vector<uint32_t>& facets,
        SurfacePaintHierarchySnapshot& out_snapshot) const
    {
        SurfacePaintHierarchySnapshot snapshot;
        snapshot.snapshot_version = baseline.snapshot_version;
        snapshot.default_state = baseline.default_state;
        for (uint32_t facet_id : facets) {
            const auto partition = partitions.find(facet_id);
            if (partition != partitions.end()) {
                // Installed partitions were already validated canonical. Only
                // verify their range here; do not rescan every node per batch.
                if (!partition->second.empty() &&
                    (partition->second.front().key.facet_id != facet_id ||
                     partition->second.back().key.facet_id != facet_id)) return false;
                snapshot.nodes.insert(snapshot.nodes.end(), partition->second.begin(), partition->second.end());
                continue;
            }

            const auto first = std::lower_bound(
                baseline.nodes.begin(), baseline.nodes.end(), facet_id,
                [](const SurfacePaintHierarchyNodeSnapshot& node,
                   uint32_t target_facet) {
                    return node.key.facet_id < target_facet;
                });
            const auto last = std::upper_bound(first, baseline.nodes.end(), facet_id,
                [](uint32_t facet, const SurfacePaintHierarchyNodeSnapshot& node) { return facet < node.key.facet_id; });
            snapshot.nodes.insert(snapshot.nodes.end(), first, last);
        }
        out_snapshot = std::move(snapshot);
        return true;
    }

    bool install_root_partition_snapshot(
        SurfacePaintHierarchySnapshot&& snapshot,
        const std::vector<uint32_t>& facets,
        uint64_t previous_partition_node_count,
        uint64_t& current_explicit_node_count,
        PrivateNextRootPartitions& partitions,
        PrivateNextStoreFinalValue& final) const
    {
        if (previous_partition_node_count > current_explicit_node_count ||
            snapshot.nodes.size() >
                std::numeric_limits<uint64_t>::max() -
                    (current_explicit_node_count -
                     previous_partition_node_count))
            return false;
        const uint64_t next_explicit_node_count =
            current_explicit_node_count - previous_partition_node_count +
            static_cast<uint64_t>(snapshot.nodes.size());
        if (next_explicit_node_count > m_node_budget) {
            m_node_budget_required.store(next_explicit_node_count,
                                         std::memory_order_release);
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_private_next_store"
                    << " stroke_id=" << m_revision.stroke_id
                    << " result=node_budget_exceeded"
                    << " baseline_nodes=" << final.baseline_identity.explicit_node_count
                    << " current_nodes=" << current_explicit_node_count
                    << " required_nodes=" << next_explicit_node_count
                    << " node_budget=" << m_node_budget
                    << " gui_thread=0 live_store_mutated=0";
            });
            return false;
        }

        if (facets.size() >
            std::numeric_limits<size_t>::max() - partitions.size())
            return false;
        partitions.reserve(partitions.size() + facets.size());
        size_t cursor = 0u;
        for (uint32_t facet_id : facets) {
            if (cursor < snapshot.nodes.size() &&
                snapshot.nodes[cursor].key.facet_id < facet_id)
                return false;
            const size_t begin = cursor;
            while (cursor < snapshot.nodes.size() &&
                   snapshot.nodes[cursor].key.facet_id == facet_id)
                ++cursor;
            PrivateNextRootNodes nodes(snapshot.nodes.begin() + begin, snapshot.nodes.begin() + cursor);
            partitions.insert_or_assign(facet_id, std::move(nodes));
        }
        if (cursor != snapshot.nodes.size())
            return false;

        current_explicit_node_count = next_explicit_node_count;
        const auto memory = surface_paint_host_memory().stats();
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_host_memory stroke_id=" << m_revision.stroke_id
                << " checkpoint=" << final.applied_block_count << " logical_nodes=" << next_explicit_node_count
                << " host_used_bytes=" << memory.used_bytes << " host_peak_bytes=" << memory.peak_bytes
                << " host_limit_bytes=" << memory.limit_bytes
                << " node_bytes=" << memory.by_kind[size_t(SurfacePaintHostMemoryKind::Nodes)]
                << " directory_bytes=" << memory.by_kind[size_t(SurfacePaintHostMemoryKind::Directory)]
                << " reference_tree_bytes=" << memory.by_kind[size_t(SurfacePaintHostMemoryKind::ReferenceTree)]
                << " journal_bytes=" << memory.by_kind[size_t(SurfacePaintHostMemoryKind::Journal)]
                << " archive_bytes=" << memory.by_kind[size_t(SurfacePaintHostMemoryKind::Archive)]
                << " scratch_bytes=" << memory.by_kind[size_t(SurfacePaintHostMemoryKind::Scratch)]
                << " shared_allocations_counted_once=1";
        });
        final.peak_root_partition_count = std::max<uint32_t>(
            final.peak_root_partition_count,
            static_cast<uint32_t>(std::min<size_t>(
                partitions.size(),
                std::numeric_limits<uint32_t>::max())));
        return true;
    }

    bool merge_root_partitions(
        const SurfacePaintHierarchySnapshot& baseline,
        const PrivateNextRootPartitions& partitions,
        uint64_t expected_node_count,
        SurfacePaintHierarchySnapshot& out_snapshot) const
    {
        if (expected_node_count > m_node_budget ||
            expected_node_count >
                static_cast<uint64_t>(
                    std::numeric_limits<size_t>::max()))
            return false;
        SurfacePaintHierarchySnapshot merged;
        merged.snapshot_version = baseline.snapshot_version;
        merged.default_state = baseline.default_state;
        merged.nodes.reserve(static_cast<size_t>(expected_node_count));

        std::vector<uint32_t> facets;
        facets.reserve(partitions.size());
        for (const auto& partition : partitions)
            facets.emplace_back(partition.first);
        std::sort(facets.begin(), facets.end());

        size_t baseline_cursor = 0u;
        for (uint32_t facet_id : facets) {
            const size_t unchanged_begin = baseline_cursor;
            while (baseline_cursor < baseline.nodes.size() &&
                   baseline.nodes[baseline_cursor].key.facet_id < facet_id)
                ++baseline_cursor;
            merged.nodes.insert(merged.nodes.end(), baseline.nodes.begin() + unchanged_begin,
                                baseline.nodes.begin() + baseline_cursor);
            while (baseline_cursor < baseline.nodes.size() &&
                   baseline.nodes[baseline_cursor].key.facet_id == facet_id)
                ++baseline_cursor;

            const auto partition = partitions.find(facet_id);
            if (partition == partitions.end())
                return false;
            if (!partition->second.empty() &&
                (partition->second.front().key.facet_id != facet_id ||
                 partition->second.back().key.facet_id != facet_id)) return false;
            merged.nodes.insert(merged.nodes.end(), partition->second.begin(), partition->second.end());
        }
        merged.nodes.insert(merged.nodes.end(), baseline.nodes.begin() + baseline_cursor, baseline.nodes.end());
        if (merged.nodes.size() != expected_node_count)
            return false;
        out_snapshot = std::move(merged);
        return true;
    }

    bool apply_block(PrivateNextStoreInputBlock&& block,
                     PrivateNextRootPartitions& root_partitions,
                     uint64_t& current_explicit_node_count,
                     PrivateNextStoreFinalValue& final,
                     std::vector<uint64_t>& touched_words,
                     std::vector<uint64_t>& physical_touched_words)
    {
        if (block.update_serial == 0u)
            return false;
        if (block.records.empty())
            return true;

        // Renderer normalization is intentionally based on physical journal
        // coverage, not merely on roots whose final canonical Store value
        // changed. A key may expand a GPU root and later restore the exact
        // original logical value in this block (or in a later checkpoint), in
        // which case canonical apply correctly emits no Store replacement but
        // the promoted READY image still has to be overwritten at that root.
        // Accumulate the facet bit before canonicalization can discard such a
        // net-no-change transition. This runs only on the ordered CPU worker;
        // it adds no work to pointer sampling or the render-thread drag path.
        for (const GpuPaintPersistentHierarchyJournalGpuRecord& record :
             block.records) {
            if (!mark_touched_root(
                    record.facet_id, physical_touched_words,
                    final.physical_touched_roots))
                return false;
        }

        GpuPaintPersistentHierarchyWorkingJournalReadback readback;
        readback.stroke_id = m_revision.stroke_id;
        readback.mesh_revision = m_revision.mesh_revision;
        readback.domain_revision = m_revision.domain_revision;
        readback.base_commit_revision = m_revision.commit_revision;
        readback.update_serial = block.update_serial;
        readback.records = std::move(block.records);

        SurfacePaintHierarchyJournalV2 journal;
        GpuPaintPersistentHierarchyJournalReport canonical_report;
        const uint64_t canonicalize_started_us =
            PaintProfiling::timestamp_us();
        const GpuPaintPersistentHierarchyJournalStatus canonical_status =
            gpu_paint_canonicalize_persistent_hierarchy_journal_readback(
                readback, m_revision, block.update_serial, m_facet_count,
                static_cast<uint64_t>(readback.records.size()), journal,
                canonical_report);
        const uint64_t block_canonicalize_us = PaintProfiling::timestamp_us() - canonicalize_started_us;
        final.journal_canonicalize_us += block_canonicalize_us;
        if (canonical_status !=
                GpuPaintPersistentHierarchyJournalStatus::Applied &&
            canonical_status !=
                GpuPaintPersistentHierarchyJournalStatus::NoChange) {
            log_block_failure("canonicalize", block.update_serial,
                              canonical_status, canonical_report,
                              final.result_identity);
            return false;
        }

        const uint64_t canonical_delta_count = journal.deltas.size();
        const size_t consumed_record_count = readback.records.size();
        // Canonicalization has verified the complete raw logical/physical chain.
        // Subsequent stages consume only the journal: reclaim raw capacity before
        // building the partition and its private replacement snapshot.
        decltype(readback.records)().swap(readback.records);
        std::vector<uint32_t> block_facets;
        SurfacePaintHierarchySnapshot partition_snapshot;
        if (!m_deferred_replay_required) {
            if (!collect_block_facets(journal, block_facets) ||
                !build_root_partition_snapshot(
                    final.baseline_snapshot, root_partitions, block_facets,
                    partition_snapshot))
                return false;
        }
        if (!reconcile_canonical_checkpoint_boundary(
                block.update_serial, final.baseline_snapshot,
                partition_snapshot,
                journal, final))
            return false;
        final.applied_record_count += consumed_record_count;
        final.applied_delta_count += canonical_delta_count;
        ++final.applied_block_count;
        if (m_deferred_replay_required)
            return true;
        if (journal.deltas.empty())
            return true;

        SurfacePaintHierarchySnapshot next;
        GpuPaintPersistentHierarchyJournalReport apply_report;
        const uint64_t apply_started_us = PaintProfiling::timestamp_us();
        const GpuPaintPersistentHierarchyJournalStatus apply_status =
            gpu_paint_apply_persistent_hierarchy_journal_snapshot(
                partition_snapshot, journal, m_revision, m_node_budget, next,
                apply_report);
        const uint64_t block_apply_us = PaintProfiling::timestamp_us() - apply_started_us;
        final.snapshot_apply_us += block_apply_us;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_private_next_store"
                << " stroke_id=" << m_revision.stroke_id
                << " update_serial=" << block.update_serial
                << " result=block_cpu_chain"
                << " raw_records=" << consumed_record_count
                << " canonical_deltas=" << canonical_delta_count
                << " parallel_key_ranges=" << canonical_report.parallel_key_ranges
                << " parallel_snapshot_ranges=" << apply_report.parallel_snapshot_ranges
                << " canonicalize_us=" << block_canonicalize_us
                << " snapshot_apply_us=" << block_apply_us
                << " raw_payload_released_before_apply=1";
        });
        if (apply_status != GpuPaintPersistentHierarchyJournalStatus::Applied &&
            apply_status != GpuPaintPersistentHierarchyJournalStatus::NoChange) {
            if (apply_status ==
                    GpuPaintPersistentHierarchyJournalStatus::BeforeMismatch &&
                apply_report.before_mismatch_valid) {
                // The raw chain is already independently verified and compactly
                // accumulated. Stop advancing the intermediate canonical
                // snapshot, but keep accepting later blocks into that chain.
                // Finalization will apply one first-before/latest-after journal
                // to the immutable Store baseline. This is exact and bounded by
                // unique logical keys, unlike revisiting all raw checkpoint
                // payloads on the GUI commit path.
                m_deferred_replay_required = true;
                log_deferred_replay_armed(block.update_serial, apply_report);
                return true;
            }
            if (apply_status == GpuPaintPersistentHierarchyJournalStatus::NodeBudgetExceeded)
                m_node_budget_required.store(uint64_t(m_node_budget) + 1u,
                                             std::memory_order_release);
            log_block_failure("apply", block.update_serial, apply_status,
                              apply_report, final.result_identity);
            return false;
        }

        for (const SurfacePaintCellKey& root : apply_report.touched_roots) {
            if (!mark_touched_root(
                    root.facet_id, touched_words, final.touched_roots))
                return false;
        }
        const uint64_t partition_input_node_count =
            partition_snapshot.nodes.size();
        const uint64_t partition_output_node_count = next.nodes.size();
        if (!install_root_partition_snapshot(
                std::move(next), block_facets,
                partition_input_node_count, current_explicit_node_count,
                root_partitions, final))
            return false;
        final.root_partition_snapshot_input_node_count +=
            partition_input_node_count;
        final.root_partition_snapshot_output_node_count +=
            partition_output_node_count;
        ++final.root_partition_apply_count;
        return true;
    }

    void reclaim_failed_cpu_state(
        PrivateNextRootPartitions* root_partitions) noexcept
    {
        // Do not construct empty tracked hash maps here: MSVC may allocate a
        // sentinel/bucket table even for an empty map, and admission just failed.
        if (root_partitions && m_logical_chain_owner &&
            m_retire_lane->retire(*root_partitions, logical_chain(), m_descendant_index)) return;
        if (root_partitions) root_partitions->clear();
        m_logical_chain_owner.reset();
        m_descendant_index.clear();
    }

    void fail_worker(
        PrivateNextRootPartitions* root_partitions = nullptr)
    {
        if (surface_paint_host_memory_thread_rejections() != 0u)
            m_host_memory_failed.store(true, std::memory_order_release);
        reclaim_failed_cpu_state(root_partitions);
        std::lock_guard<std::mutex> lock(m_mutex);
        m_failed = true;
        m_accepting = false;
        m_tasks.clear();
        m_cv.notify_all();
    }

    void run(std::shared_ptr<const SurfacePaintSparseHierarchy> baseline)
    {
        if (baseline == nullptr || m_facet_count == 0u || m_node_budget == 0u) {
            fail_worker();
            return;
        }

        gpu_paint_refresh_host_memory_budget("private_next_begin", m_revision.stroke_id);
        PrivateNextStoreFinalValue final;
        const uint64_t baseline_snapshot_started_us =
            PaintProfiling::timestamp_us();
        // The committed Store owns the immutable payload and its validation
        // receipt. Bind to the actual source owner, not just matching hashes.
        final.baseline_receipt = m_baseline_owner.store.snapshot_receipt();
        if (!final.baseline_receipt.valid() ||
            final.baseline_receipt.hierarchy_shared() != baseline) {
            fail_worker();
            return;
        }
        final.baseline_snapshot = final.baseline_receipt.snapshot();
        final.baseline_identity = final.baseline_receipt.identity();
        final.baseline_snapshot_us =
            PaintProfiling::timestamp_us() - baseline_snapshot_started_us;
        if (
            final.baseline_identity.explicit_node_count > m_node_budget ||
            (!final.baseline_snapshot.nodes.empty() &&
             final.baseline_snapshot.nodes.back().key.facet_id >=
                 m_facet_count)) {
            fail_worker();
            return;
        }
        final.result_identity = final.baseline_identity;
        uint64_t current_explicit_node_count =
            final.baseline_identity.explicit_node_count;
        PrivateNextRootPartitions root_partitions;
        std::vector<uint64_t> touched_words(
            (static_cast<size_t>(m_facet_count) + 63u) / 64u, 0u);
        std::vector<uint64_t> physical_touched_words(
            touched_words.size(), 0u);

        for (;;) {
            Task task;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_cv.wait(lock, [&]() {
                    return m_stopping || !m_tasks.empty();
                });
                if (m_stopping) {
                    lock.unlock();
                    reclaim_failed_cpu_state(&root_partitions);
                    return;
                }
                task = std::move(m_tasks.front());
                m_tasks.pop_front();
            }

            gpu_paint_refresh_host_memory_budget("private_next_checkpoint", m_revision.stroke_id);
            release_optional_root_preparation_under_pressure();
            for (PrivateNextStoreInputBlock& block : task.blocks) {
                if (!apply_block(
                        std::move(block), root_partitions,
                        current_explicit_node_count, final, touched_words,
                        physical_touched_words)) {
                    fail_worker(&root_partitions);
                    return;
                }
                // apply_block has consumed the raw vector and retained both
                // canonical partitions and the cross-check/deferred-replay
                // chain. Only now may the render owner release its raw copy.
                if (block.consumption.block.valid()) {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_consumed_blocks.push_back(block.consumption);
                }
            }
            if (!task.final) {
                // The completion watermark is consumed only AFTER every block
                // in this publication task passed independent journal apply.
                prepare_completed_height_roots(task, root_partitions, final);
                continue;
            }

            // The final GL tail was independently applied above. Advance the
            // frozen height last-use watermark through the terminal segment so
            // roots that did not happen to end at an earlier checkpoint also
            // publish exact replacement receipts. This is optional cached
            // preparation only; any mismatch or memory pressure keeps the
            // established whole-snapshot Store validation as the fallback.
            prepare_completed_height_roots(task, root_partitions, final);

            gpu_paint_refresh_host_memory_budget("private_next_finalize", m_revision.stroke_id);
            final.tail_record_count = task.tail_record_count;
            if (m_deferred_replay_required) {
                SurfacePaintHierarchyJournalV2 replay_journal;
                if (!build_deferred_replay_journal(replay_journal)) {
                    fail_worker(&root_partitions);
                    return;
                }
                const uint64_t replay_delta_count =
                    replay_journal.deltas.size();
                SurfacePaintHierarchySnapshot replay_result;
                GpuPaintPersistentHierarchyJournalReport replay_report;
                const uint64_t replay_started_us =
                    PaintProfiling::timestamp_us();
                const GpuPaintPersistentHierarchyJournalStatus replay_status =
                    gpu_paint_apply_persistent_hierarchy_journal_snapshot(
                        final.baseline_snapshot, replay_journal, m_revision,
                        m_node_budget, replay_result, replay_report);
                const uint64_t replay_apply_us =
                    PaintProfiling::timestamp_us() - replay_started_us;
                final.snapshot_apply_us += replay_apply_us;
                if (replay_status !=
                        GpuPaintPersistentHierarchyJournalStatus::Applied &&
                    replay_status !=
                        GpuPaintPersistentHierarchyJournalStatus::NoChange) {
                    log_block_failure("deferred_replay", 0u, replay_status,
                                      replay_report,
                                      final.baseline_identity);
                    fail_worker(&root_partitions);
                    return;
                }
                // Aggregate replay describes the net canonical transaction, so
                // rebuild the authority/projection touched set from that exact
                // result. The independent physical_touched_words receipt is
                // deliberately never cleared: renderer rebase still needs
                // roots whose GPU structure changed and later returned to the
                // same canonical Store value.
                std::fill(touched_words.begin(), touched_words.end(), 0u);
                final.touched_roots.clear();
                for (const SurfacePaintCellKey& root :
                     replay_report.touched_roots) {
                    if (!mark_touched_root(
                            root.facet_id, touched_words,
                            final.touched_roots)) {
                        fail_worker(&root_partitions);
                        return;
                    }
                }
                final.result_snapshot = std::move(replay_result);
                final.result_identity = replay_report.actual_identity;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_private_next_store"
                        << " stroke_id=" << m_revision.stroke_id
                        << " result=deferred_replay_applied"
                        << " parallel_snapshot_ranges=" << replay_report.parallel_snapshot_ranges
                        << " aggregate_key_count="
                        << logical_chain().size()
                        << " aggregate_delta_count=" << replay_delta_count
                        << " snapshot_apply_us=" << replay_apply_us
                        << " raw_cross_block_chain=verified"
                        << " raw_payload_revisit=0"
                        << " full_chain_revisit=0";
                });
            } else {
                const uint64_t merge_started_us =
                    PaintProfiling::timestamp_us();
                if (!merge_root_partitions(
                        final.baseline_snapshot, root_partitions,
                        current_explicit_node_count,
                        final.result_snapshot)) {
                    fail_worker(&root_partitions);
                    return;
                }
                final.final_snapshot_merge_us =
                    PaintProfiling::timestamp_us() - merge_started_us;
            }
            const uint64_t identity_started_us =
                PaintProfiling::timestamp_us();
            if (!SurfacePaintSparseStructuralSnapshotReceipt::validate(
                    final.result_snapshot, final.result_receipt) ||
                final.result_receipt.identity().explicit_node_count > m_node_budget) {
                fail_worker(&root_partitions);
                return;
            }
            final.result_identity = final.result_receipt.identity();
            final.final_identity_us =
                PaintProfiling::timestamp_us() - identity_started_us;
            std::sort(final.touched_roots.begin(),
                      final.touched_roots.end());
            std::sort(final.physical_touched_roots.begin(),
                      final.physical_touched_roots.end());

            // validate() already constructed the immutable hierarchy while
            // checking the canonical result; do not scan/build it a second time.
            final.result_hierarchy = final.result_receipt.hierarchy_shared();
            final.transaction_hash = private_next_transaction_hash(
                m_revision, m_facet_count, final);

            final.retired_logical_key_count =
                static_cast<uint64_t>(logical_chain().size());
            final.retired_root_partition_count =
                static_cast<uint32_t>(std::min<size_t>(
                    root_partitions.size(),
                    std::numeric_limits<uint32_t>::max()));
            final.retired_descendant_index_entry_count =
                descendant_index_entry_count();
            final.retired_descendant_index_run_count =
                static_cast<uint32_t>(std::min<size_t>(
                    m_descendant_index.size(),
                    std::numeric_limits<uint32_t>::max()));
            const bool reclaim_has_payload =
                !root_partitions.empty() || !logical_chain().empty() ||
                !m_descendant_index.empty();
            const uint64_t reclaim_started_us = PaintProfiling::timestamp_us();
            const auto before_reclaim = surface_paint_host_memory().stats();
            // Under pressure, free completed validation evidence on this CPU
            // worker before allocating publication scratch. No GUI wait and no
            // allocation-dependent empty-map swap in the rejection path.
            const bool reclaim_before_prepare = before_reclaim.used_bytes > before_reclaim.limit_bytes / 2u;
            final.background_reclaim_enqueued = reclaim_has_payload && !reclaim_before_prepare &&
                m_retire_lane->retire(
                    root_partitions, logical_chain(),
                    m_descendant_index);
            if (reclaim_has_payload &&
                !final.background_reclaim_enqueued) {
                // Retire-lane startup/allocation is an optimization only.
                // Failure remains exact and fail-closed: reclaim the private
                // containers on this CPU worker before Ready becomes visible.
                root_partitions.clear();
                m_logical_chain_owner.reset();
                m_descendant_index.clear();
            }

            const uint64_t host_reclaim_us = PaintProfiling::timestamp_us() - reclaim_started_us;

            // Keep the expensive history transaction validation and canonical
            // page packing in this worker as well as journal application.
            // Readback stays Pending while this runs, allowing GUI navigation.
            const uint64_t prepare_started_us = PaintProfiling::timestamp_us();
            const auto prepare_status =
                gpu_paint_prepare_sparse_hierarchy_store_candidate_receipts(
                    m_baseline_owner, final.baseline_receipt,
                    final.result_receipt,
                    m_revision.mesh_revision, m_revision.domain_revision,
                    m_revision.commit_revision, m_revision.commit_revision + 1u,
                    m_revision.stroke_id, m_facet_count, final.touched_roots,
                    m_node_budget, final.store_candidate, final.store_report,
                    &m_completed_root_batches);
            // Candidate/history now own their exact immutable replacements;
            // optional precomputed directories must not overlap display upload.
            m_completed_root_batches.clear();
            m_height_root_completion = {};
            const uint64_t store_prepare_us =
                PaintProfiling::timestamp_us() - prepare_started_us;
            const uint64_t rebase_started_us = PaintProfiling::timestamp_us();
            if (final.store_candidate.ready)
                (void)build_canonical_rebase_patch(
                    task.rebase_context, task.rebase_context.ready_update_serial,
                    final.store_candidate.transaction, final.baseline_snapshot,
                    final.result_snapshot, final.physical_touched_roots,
                    final.canonical_rebase);
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_private_next_publication_prepare"
                    << " stroke_id=" << m_revision.stroke_id
                    << " result="
                    << gpu_paint_sparse_hierarchy_store_bridge_status_name(prepare_status)
                    << " store_prepare_us=" << store_prepare_us
                    << " store_validation_policy=immutable_receipt_v1"
                    << " host_reclaim_us=" << host_reclaim_us
                    << " reclaim_before_prepare=" << (reclaim_before_prepare ? 1 : 0)
                    << " checkpoint_handoff=" << (m_deferred_replay_required ? "verified_replay" : "shared_blocks")
                    << " canonical_rebase_us="
                    << PaintProfiling::timestamp_us() - rebase_started_us
                    << " rebase_prepared=" << (final.canonical_rebase.prepared ? 1 : 0)
                    << " canonical_rebase_plan=" << (task.rebase_context.direct_rebase_eligible ?
                        "sequential_pages_v1" : "skipped_non_direct_view")
                    << " explicit_nodes=" << final.result_identity.explicit_node_count
                    << " compact_block_spans=" << final.result_snapshot.nodes.block_spans()
                    << " final_snapshot_payload_flattened=0 final_map_nodes=0"
                    << " gui_thread=0 live_store_mutated=0";
            });
            if (surface_paint_host_memory_thread_rejections() != 0u) {
                fail_worker();
                return;
            }
            final.ready = final.result_hierarchy != nullptr &&
                final.transaction_hash != 0u;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_finalize_completed_us = PaintProfiling::timestamp_us();
                m_final = std::move(final);
                m_done = m_final.ready;
                m_failed = !m_done;
            }
            m_cv.notify_all();
            return;
        }
    }

    bool m_height_input_frozen = false; // guarded by m_mutex
    bool m_height_root_preparation_disabled = false; // worker only
    uint64_t m_completed_absolute_segment = 0u;
    HeightRootCompletion m_height_root_completion;
    std::vector<SurfacePaintSparseStructuralCompletedRoots> m_completed_root_batches;
    std::shared_ptr<PrivateNextCpuRetireLane> m_retire_lane = private_next_cpu_retire_lane();
    SurfacePaintRevision m_revision;
    uint32_t m_facet_count = 0u;
    size_t m_node_budget = 0u;
    mutable std::atomic<uint64_t> m_node_budget_required {0u};
    std::atomic<bool> m_host_memory_failed {false};
    GpuPaintSparseHierarchyStoreOwner m_baseline_owner;
    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<Task> m_tasks;
    std::thread m_thread;
    bool m_accepting = true;
    bool m_stopping = false;
    bool m_failed = false;
    bool m_done = false;
    std::vector<GpuPaintPersistentHierarchyJournalConsumedBlock> m_consumed_blocks;
    bool m_taken = false;
    bool m_finalize_requested = false;
    uint64_t m_finalize_requested_us = 0u;
    uint64_t m_finalize_completed_us = 0u;
    // Compact cross-check of first-before/latest-after across immutable blocks.
    // This is CPU-worker-only state; no lock is needed and no drag-thread lookup
    // is introduced. It replaces retention of every raw checkpoint payload.
    // reset() releases hash buckets without allocating an empty replacement,
    // which is essential while handling a rejected allocation on MSVC.
    std::unique_ptr<PrivateNextLogicalChains> m_logical_chain_owner =
        std::make_unique<PrivateNextLogicalChains>();
    PrivateNextLogicalChains& logical_chain() { return *m_logical_chain_owner; }
    const PrivateNextLogicalChains& logical_chain() const { return *m_logical_chain_owner; }
    // Strict-prior raw descendant evidence. A bounded number of sorted flat
    // runs provides facet/prefix lower_bound queries without ever scanning the
    // logical-chain hash table. Current-block entries publish only after its
    // full reconciliation loop succeeds.
    PrivateNextDescendantIndex m_descendant_index;
    bool m_deferred_replay_required = false;
    PrivateNextStoreFinalValue m_final;
};


// Immutable process-record checkpoint readback packet
// Original source line: 2385
struct CheckpointJournalReadback {
    struct Source {
        GLuint buffer = 0u;
        uint32_t count = 0u;
        uint64_t serial = 0u;
        uint64_t offset = 0u;
        GpuPaintHostJournalRecords records;
    };
    std::array<Source, 2> sources;
    size_t source_count = 0u, next_source = 0u;
    GLuint buffer = 0u;
    GLsync fence = nullptr;
    uint64_t bytes = 0u, started_us = 0u, cpu_copy_us = 0u, max_poll_cpu_us = 0u;
    uint64_t generation = 0u;
    bool archive_checkpoint = false;
    ~CheckpointJournalReadback() {
        if (fence) ::glDeleteSync(fence);
        gpu_paint_track_buffer_retirement(buffer);
        if (buffer) ::glDeleteBuffers(1, &buffer);
    }
};


// Logical raw-record canonicalization for legacy replay
// Original source line: 2517
struct JournalLogicalKey {
    uint32_t facet_id = 0u;
    uint32_t level = 0u;
    uint32_t path_lo = 0u;
    uint32_t path_hi = 0u;

    bool operator==(const JournalLogicalKey& rhs) const noexcept
    {
        return facet_id == rhs.facet_id && level == rhs.level &&
               path_lo == rhs.path_lo && path_hi == rhs.path_hi;
    }
};

struct JournalLogicalKeyHash {
    size_t operator()(const JournalLogicalKey& key) const noexcept
    {
        uint64_t value = static_cast<uint64_t>(key.facet_id) |
            (static_cast<uint64_t>(key.level) << 32u);
        value ^= static_cast<uint64_t>(key.path_lo) *
            UINT64_C(0x9e3779b185ebca87);
        value ^= static_cast<uint64_t>(key.path_hi) *
            UINT64_C(0xc2b2ae3d27d4eb4f);
        value ^= value >> 33u;
        value *= UINT64_C(0xff51afd7ed558ccd);
        value ^= value >> 33u;
        return static_cast<size_t>(value);
    }
};

struct JournalLogicalCoalesceContext {
    std::unordered_map<JournalLogicalKey, uint32_t, JournalLogicalKeyHash>*
        record_index = nullptr;
    GpuPaintHostJournalRecords* records =
        nullptr;
    bool chain_valid = true;
};

bool append_logical_journal_records(
    const GpuPaintPersistentHierarchyJournalGpuRecord* records,
    size_t record_count,
    JournalLogicalCoalesceContext& context)
{
    if (context.record_index == nullptr || context.records == nullptr ||
        (record_count != 0u && records == nullptr))
        return false;

    for (size_t index = 0u; index < record_count; ++index) {
        const auto& record = records[index];
        // Every active GPU journal is dense independently; checkpoint blocks
        // intentionally restart append_ordinal at zero. Payload position proves
        // per-block sequence uniqueness before cross-block logical folding.
        if (index > std::numeric_limits<uint32_t>::max() ||
            record.append_ordinal != static_cast<uint32_t>(index))
            return false;
        const JournalLogicalKey key {record.facet_id, record.level,
                                     record.path_lo, record.path_hi};
        const auto found = context.record_index->find(key);
        if (found == context.record_index->end()) {
            if (context.records->size() >=
                std::numeric_limits<uint32_t>::max())
                return false;
            context.record_index->emplace(
                key, static_cast<uint32_t>(context.records->size()));
            context.records->emplace_back(record);
            continue;
        }

        auto& merged = (*context.records)[found->second];
        // Slot/generation values are physical addresses inside one checkpoint
        // allocation. A later immutable block may relocate the same logical
        // Mixed node, so the cross-block transaction chain compares only the
        // logical kind/state boundary. Every final value still undergoes the
        // strict record grammar and physical-generation checks below.
        if (merged.after_kind != record.before_kind ||
            merged.after_state != record.before_state)
            return false;
        merged.after_kind = record.after_kind;
        merged.after_state = record.after_state;
        merged.after_slot = record.after_slot;
        merged.after_generation = record.after_generation;
        merged.physical_node_kind = record.physical_node_kind;
        merged.physical_node_index = record.physical_node_index;
        merged.physical_expected_generation =
            record.physical_expected_generation;
        merged.physical_observed_generation =
            record.physical_observed_generation;
    }
    return true;
}

bool visit_logical_journal_block(
    const GpuPaintPersistentHierarchyJournalPayloadBlockView& block,
    void* opaque_context)
{
    auto* context = static_cast<JournalLogicalCoalesceContext*>(
        opaque_context);
    if (context == nullptr || block.record_stride !=
            sizeof(GpuPaintPersistentHierarchyJournalGpuRecord))
        return false;
    context->chain_valid = append_logical_journal_records(
        static_cast<const GpuPaintPersistentHierarchyJournalGpuRecord*>(
            block.records),
        block.record_count, *context);
    return context->chain_valid;
}


// Consumed block reclamation and replay-worker admission
// Original source line: 2648
bool reject_consumed_journal_fallback(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& report)
{
    auto* layers = find_layered_state(runtime);
    if (!layers || !layers->journal_store.requires_private_next_receipt()) return false;
    report.admission_reason = GpuPaintPersistentHierarchyWorkingAdmissionReason::CheckpointAuthority;
    report.previous_ready_preserved = runtime.ready.publication_verified;
    if (!layers->private_next_store_budget_reported) {
        layers->private_next_store_budget_reported = true;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_private_next_store stroke_id=" << runtime.stroke_id
                << " result=consumed_checkpoint_receipt_required full_block_retry=0 live_store_mutated=0";
        });
    }
    return true;
}

void reclaim_consumed_journal_blocks(GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    auto* layers = find_layered_state(runtime);
    if (!layers || !layers->private_next_store_worker || layers->journal_store_failed) return;
    std::vector<GpuPaintPersistentHierarchyJournalConsumedBlock> receipts;
    layers->private_next_store_worker->take_consumed_blocks(receipts);
    if (receipts.empty()) return;
    const auto before = layers->journal_store.stats();
    for (const auto& receipt : receipts) {
        const auto result = layers->journal_store.acknowledge_consumed_block(receipt);
        if (result != GpuPaintPersistentHierarchyJournalStoreResult::Success) {
            layers->journal_store_failed = true;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_private_next_store stroke_id=" << runtime.stroke_id
                    << " result=checkpoint_consumption_rejected store_result="
                    << gpu_paint_persistent_hierarchy_journal_store_result_name(result);
            });
            return;
        }
    }
    const auto after = layers->journal_store.stats();
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_journal_payload_reclaim stroke_id=" << runtime.stroke_id
            << " result=consumed blocks=" << receipts.size()
            << " released_bytes=" << (after.consumed_payload_bytes - before.consumed_payload_bytes)
            << " consumed_payload_bytes=" << after.consumed_payload_bytes
            << " retained_payload_bytes=" << after.unique_referenced_host_bytes
            << " host_used_bytes=" << surface_paint_host_memory().stats().used_bytes
            << " full_block_retry=0";
    });
}

bool report_private_next_node_budget_failure(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& report)
{
    reclaim_consumed_journal_blocks(runtime);
    auto* layers = find_layered_state(runtime);
    if (!layers || !layers->private_next_store_worker)
        return reject_consumed_journal_fallback(runtime, report);
    const bool byte_failure = layers->private_next_store_worker->memory_budget_failure();
    const bool node_failure = layers->private_next_store_worker->node_budget_failure(
        report.host_required_nodes, report.host_node_budget);
    if (!byte_failure && !node_failure) {
        if (layers->journal_store_failed || layers->private_next_store_worker->failed())
            return reject_consumed_journal_fallback(runtime, report);
        return false;
    }
    report.admission_reason = byte_failure ? GpuPaintPersistentHierarchyWorkingAdmissionReason::HostByteBudget :
        GpuPaintPersistentHierarchyWorkingAdmissionReason::HostNodeBudget;
    report.previous_ready_preserved = runtime.ready.publication_verified;
    if (!layers->private_next_store_budget_reported) {
        layers->private_next_store_budget_reported = true;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_private_next_store"
                << " stroke_id=" << runtime.stroke_id
                << " result=host_budget_stop"
                << " budget_kind=" << (byte_failure ? "bytes" : "node_index")
                << " host_used_bytes=" << surface_paint_host_memory().stats().used_bytes
                << " host_limit_bytes=" << surface_paint_host_memory().stats().limit_bytes
                << " required_nodes=" << report.host_required_nodes
                << " node_budget=" << report.host_node_budget
                << " applied_segment_count=" << runtime.ready.applied_segment_count
                << " wire_base_segment_count=" << runtime.wire_base_segment_count
                << " full_block_retry=0 live_store_mutated=0";
        });
    }
    return true;
}


// Journal block transaction and snapshot lifecycle
// Original source line: 3337
bool disable_journal_block_store(
    LayeredWorkingState& layers,
    uint64_t stroke_id,
    const char* operation,
    GpuPaintPersistentHierarchyJournalStoreResult result)
{
    const bool history_is_store_only =
        layers.journal_store_streaming_active;
    if (!layers.journal_store_failed) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_journal_block_store"
                << " stroke_id=" << stroke_id
                << " result="
                << (history_is_store_only ?
                        "streaming_authority_failed_closed" :
                        "disabled_legacy_compatibility_retained")
                << " operation=" << operation
                << " store_result="
                << gpu_paint_persistent_hierarchy_journal_store_result_name(
                       result)
                << " streaming_active="
                << (history_is_store_only ? 1 : 0)
                << " legacy_flat_compatibility="
                << (history_is_store_only ? 0 : 1);
        });
    }
    layers.journal_store_failed = true;
    if (history_is_store_only) {
        // A streamed checkpoint has already retired GL journals represented by
        // this Store. Resetting the transaction here would silently erase the
        // only remaining commit evidence, so preserve every block and make the
        // caller reject further publication instead.
        return false;
    }

    layers.ready_journal_blocks =
        GpuPaintPersistentHierarchyJournalBlockSnapshot {};
    layers.candidate_journal_blocks =
        GpuPaintPersistentHierarchyJournalBlockSnapshot {};
    layers.shared_base_journal_blocks =
        GpuPaintPersistentHierarchyJournalBlockSnapshot {};
    layers.journal_store.reset();
    layers.journal_transaction = {};
    layers.journal_store_enabled = false;
    layers.candidate_private_next_store_blocks.clear();
    layers.private_next_store_worker.reset();
    layers.private_next_store_finalize_requested = false;
    layers.private_next_store_tail_record_count = 0u;
    return true;
}

bool release_journal_block_snapshot(
    LayeredWorkingState& layers,
    GpuPaintPersistentHierarchyJournalBlockSnapshot& snapshot,
    uint64_t retire_after_epoch,
    uint64_t stroke_id,
    const char* operation)
{
    if (!layers.journal_store_enabled) {
        snapshot = GpuPaintPersistentHierarchyJournalBlockSnapshot {};
        return !layers.journal_store_streaming_active;
    }
    const auto result = layers.journal_store.release_snapshot(
        snapshot, retire_after_epoch);
    if (result != GpuPaintPersistentHierarchyJournalStoreResult::Success) {
        disable_journal_block_store(layers, stroke_id, operation, result);
        return false;
    }
    // Host-owned blocks are not touched by in-flight GL commands. Publication
    // epochs still delay parent-chain slot reuse until every READY/CANDIDATE
    // reference transfer at this boundary is complete.
    const uint64_t completed_epoch = retire_after_epoch == 0u ?
        0u : retire_after_epoch - 1u;
    layers.journal_store.collect_retired(completed_epoch);
    return true;
}

bool begin_journal_block_store_transaction(
    LayeredWorkingState& layers,
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    GpuPaintPersistentHierarchyJournalTransactionIdentity identity;
    identity.stroke_id = runtime.stroke_id;
    identity.mesh_revision = runtime.mesh_revision;
    identity.domain_revision = runtime.domain_revision;
    identity.base_commit_revision = runtime.base_commit_revision;
    const auto result = layers.journal_store.begin_transaction(
        identity, layers.journal_transaction);
    if (result != GpuPaintPersistentHierarchyJournalStoreResult::Success) {
        disable_journal_block_store(
            layers, runtime.stroke_id, "begin_transaction", result);
        return false;
    }
    layers.journal_store_enabled = true;
    layers.journal_store_failed = false;
    layers.journal_store_streaming_active = false;
    layers.journal_store_publication_count = 0u;
    layers.journal_store_streamed_record_count = 0u;
    layers.journal_store_streamed_checkpoint_count = 0u;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_persistent_hierarchy_journal_block_store"
            << " stroke_id=" << runtime.stroke_id
            << " result=transaction_opened"
            << " store_version="
            << kGpuPaintPersistentHierarchyJournalBlockStoreVersion
            << " transaction_id=" << layers.journal_transaction.id
            << " transaction_generation="
            << layers.journal_transaction.generation
            << " mesh_revision=" << runtime.mesh_revision
            << " domain_revision=" << runtime.domain_revision
            << " base_commit_revision=" << runtime.base_commit_revision
            << " streaming_active=0 legacy_flat_compatibility=1";
    });
    return true;
}

bool fork_journal_block_snapshot(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    LayeredWorkingState& layers,
    const GpuPaintPersistentHierarchyJournalBlockSnapshot& source,
    GpuPaintPersistentHierarchyJournalBlockSnapshot& out_snapshot,
    const char* operation)
{
    if (!source.valid())
        return source.block_count() == 0u;
    const auto result = layers.journal_store.fork_snapshot(source,
                                                            out_snapshot);
    if (result == GpuPaintPersistentHierarchyJournalStoreResult::Success)
        return true;
    disable_journal_block_store(layers, runtime.stroke_id, operation, result);
    return false;
}

bool build_published_journal_block_snapshot(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    LayeredWorkingState& layers,
    bool checkpoint_candidate,
    bool published_uses_shared_base,
    GpuPaintPersistentHierarchyJournalBlockSnapshot& out_snapshot)
{
    if (layers.journal_store_failed)
        return !layers.journal_store_streaming_active;
    if (!layers.journal_store_enabled)
        return !layers.journal_store_streaming_active;

    if (checkpoint_candidate) {
        // dispatch_cow_checkpoint() sealed the complete active journal before
        // allocating its empty destination. Publication transfers that staged
        // snapshot in O(1); no payload copy is performed on the poll hot path.
        if (!layers.candidate_journal_blocks.valid()) {
            disable_journal_block_store(
                layers, runtime.stroke_id,
                "publish_streaming_checkpoint_snapshot",
                GpuPaintPersistentHierarchyJournalStoreResult::
                    InvalidSnapshot);
            return false;
        }
        out_snapshot = std::move(layers.candidate_journal_blocks);
        return true;
    }

    if (!published_uses_shared_base)
        return true;
    const auto& parent = layers.candidate_parent_is_ready ?
        layers.ready_journal_blocks : layers.shared_base_journal_blocks;
    return fork_journal_block_snapshot(
        runtime, layers, parent, out_snapshot,
        "fork_published_streaming_prefix");
}
void log_journal_block_store_publication(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const LayeredWorkingState& layers,
    bool checkpoint_candidate)
{
    // Formatting a profiling record for every publication would put logging
    // itself on the pointer-drag hot path. Keep enough samples to prove that
    // immutable chains advance correctly, but make the steady-state overhead
    // independent of mouse-sample frequency. Checkpoints are always logged
    // because they replace the chain root and are the important retirement
    // boundary for Stage-2 fence integration.
    const uint64_t publication_count =
        layers.journal_store_publication_count;
    if (!layers.journal_store_enabled ||
        (!checkpoint_candidate && publication_count > 4u &&
         (publication_count & 0xffu) != 0u))
        return;
    const auto stats = layers.journal_store.stats();
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_persistent_hierarchy_journal_block_store"
            << " stroke_id=" << runtime.stroke_id
            << " result=publication_tracked"
            << " transaction_id=" << layers.journal_transaction.id
            << " update_serial=" << runtime.ready.update_serial
            << " checkpoint=" << (checkpoint_candidate ? 1 : 0)
            << " publication_count="
            << layers.journal_store_publication_count
            << " ready_block_count="
            << layers.ready_journal_blocks.block_count()
            << " ready_record_count="
            << layers.ready_journal_blocks.record_count()
            << " ready_resident_bytes="
            << layers.ready_journal_blocks.resident_bytes()
            << " ready_host_bytes="
            << layers.ready_journal_blocks.host_bytes()
            << " shared_base_block_count="
            << layers.shared_base_journal_blocks.block_count()
            << " candidate_block_count="
            << layers.candidate_journal_blocks.block_count()
            << " sealed_block_count=" << stats.sealed_block_count
            << " retirement_pending_block_count="
            << stats.retirement_pending_block_count
            << " unique_referenced_resident_bytes="
            << stats.unique_referenced_resident_bytes
            << " unique_referenced_host_bytes="
            << stats.unique_referenced_host_bytes
            << " streamed_record_count="
            << layers.journal_store_streamed_record_count
            << " streamed_checkpoint_count="
            << layers.journal_store_streamed_checkpoint_count
            << " streaming_active="
            << (layers.journal_store_streaming_active ? 1 : 0)
            << " legacy_flat_compatibility="
            << (layers.journal_store_streaming_active ? 0 : 1);
    });
}


// Canonical renderer patch prepared from Journal-touched roots
// Original source line: 3825
struct CanonicalRebaseRootView {
    SurfacePaintCellKey root;
    const SurfacePaintHierarchyNodes* nodes = nullptr;
    size_t begin = 0u;
    size_t end = 0u;

    size_t size() const { return end - begin; }
    const SurfacePaintHierarchyNodeSnapshot& operator[](size_t index) const
    {
        return (*nodes)[begin + index];
    }
};

void canonical_snapshot_root_range(
    const SurfacePaintHierarchySnapshot& snapshot,
    uint32_t facet_id,
    size_t& out_begin,
    size_t& out_end)
{
    const auto first = std::lower_bound(
        snapshot.nodes.begin(), snapshot.nodes.end(), facet_id,
        [](const SurfacePaintHierarchyNodeSnapshot& node, uint32_t facet) {
            return node.key.facet_id < facet;
        });
    const auto last = std::upper_bound(
        first, snapshot.nodes.end(), facet_id,
        [](uint32_t facet, const SurfacePaintHierarchyNodeSnapshot& node) {
            return facet < node.key.facet_id;
        });
    out_begin = static_cast<size_t>(first - snapshot.nodes.begin());
    out_end = static_cast<size_t>(last - snapshot.nodes.begin());
}

bool canonical_snapshot_root_ranges_equal(
    const SurfacePaintHierarchySnapshot& before,
    size_t before_begin,
    size_t before_end,
    const SurfacePaintHierarchySnapshot& after,
    size_t after_begin,
    size_t after_end)
{
    const size_t before_count = before_end - before_begin;
    if (before_count != after_end - after_begin)
        return false;
    return std::equal(before.nodes.begin() + before_begin,
                      before.nodes.begin() + before_end,
                      after.nodes.begin() + after_begin);
}

bool build_canonical_rebase_patch(
    const CanonicalRebaseContext& context,
    uint64_t expected_update_serial,
    const SurfacePaintSparseStructuralTransaction& transaction,
    const SurfacePaintHierarchySnapshot& canonical_before_snapshot,
    const SurfacePaintHierarchySnapshot& canonical_after_snapshot,
    const std::vector<SurfacePaintCellKey>& journal_touched_roots,
    CanonicalRebasePatch& out_patch)
{
    if (!context.direct_rebase_eligible || expected_update_serial == 0u ||
        transaction.transaction_version !=
            kSurfacePaintSparseStructuralTransactionVersion ||
        !structural_identity_is_qualified(transaction.before_identity) ||
        !structural_identity_is_qualified(transaction.after_identity) ||
        transaction.before_revision.mesh_revision != context.mesh_revision ||
        transaction.before_revision.domain_revision != context.domain_revision ||
        transaction.before_revision.commit_revision !=
            context.base_commit_revision ||
        transaction.after_revision.mesh_revision != context.mesh_revision ||
        transaction.after_revision.domain_revision != context.domain_revision ||
        transaction.after_revision.commit_revision <
            transaction.before_revision.commit_revision ||
        transaction.after_revision.commit_revision -
                transaction.before_revision.commit_revision >
            1u ||
        transaction.after_revision.stroke_id != context.stroke_id ||
        !surface_paint_hierarchy_state_is_valid(transaction.default_state) ||
        canonical_before_snapshot.snapshot_version !=
            kSurfacePaintHierarchySnapshotVersion ||
        canonical_after_snapshot.snapshot_version !=
            kSurfacePaintHierarchySnapshotVersion ||
        canonical_before_snapshot.default_state != transaction.default_state ||
        canonical_after_snapshot.default_state != transaction.default_state ||
        canonical_before_snapshot.nodes.size() !=
            transaction.before_identity.explicit_node_count ||
        canonical_after_snapshot.nodes.size() !=
            transaction.after_identity.explicit_node_count ||
        !context.publication_verified ||
        context.ready_update_serial != expected_update_serial)
        return false;

    const uint64_t base_page_capacity_64 =
        context.base_page_capacity;
    if (base_page_capacity_64 > std::numeric_limits<uint32_t>::max() ||
        journal_touched_roots.size() >
            std::numeric_limits<uint32_t>::max() ||
        transaction.replacements.size() > journal_touched_roots.size())
        return false;

    // The Store transaction deliberately excludes no-op roots. Merge its
    // changed-root after-subtrees with the complete physical journal receipt
    // without copying either node payload. Only normalization-only roots touch
    // the snapshots, and those are proven byte-for-byte unchanged across the
    // authority transition before they are allowed into a renderer-only patch.
    SurfacePaintHostVector<CanonicalRebaseRootView> root_views;
    root_views.reserve(journal_touched_roots.size());
    size_t replacement_index = 0u;
    uint32_t previous_root_facet = 0u;
    bool have_previous_root = false;
    for (const SurfacePaintCellKey& touched_root : journal_touched_roots) {
        if (touched_root != surface_paint_root_cell_key(
                                touched_root.facet_id) ||
            touched_root.facet_id >= context.root_count ||
            (have_previous_root &&
             touched_root.facet_id <= previous_root_facet))
            return false;
        previous_root_facet = touched_root.facet_id;
        have_previous_root = true;

        if (replacement_index < transaction.replacements.size() &&
            transaction.replacements[replacement_index].root.facet_id <
                touched_root.facet_id)
            return false;

        CanonicalRebaseRootView view;
        view.root = touched_root;
        if (replacement_index < transaction.replacements.size() &&
            transaction.replacements[replacement_index].root == touched_root) {
            const auto& replacement =
                transaction.replacements[replacement_index++];
            view.nodes = &replacement.after_nodes;
            view.end = replacement.after_nodes.size();
        } else {
            size_t before_begin = 0u;
            size_t before_end = 0u;
            size_t after_begin = 0u;
            size_t after_end = 0u;
            canonical_snapshot_root_range(
                canonical_before_snapshot, touched_root.facet_id,
                before_begin, before_end);
            canonical_snapshot_root_range(
                canonical_after_snapshot, touched_root.facet_id,
                after_begin, after_end);
            if (!canonical_snapshot_root_ranges_equal(
                    canonical_before_snapshot, before_begin, before_end,
                    canonical_after_snapshot, after_begin, after_end))
                return false;
            view.nodes = &canonical_after_snapshot.nodes;
            view.begin = after_begin;
            view.end = after_end;
        }
        root_views.emplace_back(view);
    }
    if (replacement_index != transaction.replacements.size())
        return false;

    uint64_t mixed_page_count = 0u;
    for (const CanonicalRebaseRootView& view : root_views) {
        if (view.nodes == nullptr ||
            (view.size() != 0u && view[0u].key != view.root)) return false;
        const auto end = view.nodes->begin() + view.end;
        for (auto node = view.nodes->begin() + view.begin; node != end; ++node) {
            if (node->key.facet_id != view.root.facet_id) return false;
            if (node->kind == SurfacePaintHierarchyNodeKind::Mixed) ++mixed_page_count;
        }
    }
    if (mixed_page_count > std::numeric_limits<uint32_t>::max() ||
        base_page_capacity_64 + mixed_page_count >
            std::numeric_limits<uint32_t>::max())
        return false;

    CanonicalRebasePatch patch;
    patch.expected_update_serial = expected_update_serial;
    patch.expected_base_page_capacity =
        static_cast<uint32_t>(base_page_capacity_64);
    patch.source_identity = transaction.before_identity;
    patch.target_identity = transaction.after_identity;
    patch.root_facets.reserve(root_views.size());
    patch.root_nodes.resize(root_views.size());
    patch.pages.resize(static_cast<size_t>(mixed_page_count));

    uint32_t next_page = 0;
    for (size_t root_index = 0; root_index < root_views.size(); ++root_index) {
        const auto& view = root_views[root_index];
        patch.root_facets.emplace_back(view.root.facet_id);
        auto& root = patch.root_nodes[root_index];
        if (view.size() == 0) {
            // Canonically omitted roots still mask stale promoted expansions.
            root.state = static_cast<uint32_t>(transaction.default_state);
            root.tag = static_cast<uint32_t>(GpuPaintSparseResidency::Uniform);
            root.child = {};
            continue;
        }
        const bool encoded = gpu_paint_visit_canonical_facet_pages(
            view.nodes->begin() + view.begin, view.nodes->begin() + view.end, next_page, next_page,
            [&](const SurfacePaintHierarchyNodeSnapshot& node, uint32_t page, uint32_t parent, uint8_t child) {
                GpuPaintSparseChildHandle handle;
                const bool is_mixed = page != kGpuPaintSparseInvalidSlot;
                if (is_mixed) {
                    if (page >= patch.pages.size()) return false;
                    handle.slot = patch.expected_base_page_capacity + page;
                    handle.generation = 1u;
                    auto& slot = patch.pages[page].pool_slot;
                    slot.next_free = kGpuPaintSparseInvalidSlot;
                    slot.generation = 1u;
                    slot.state = static_cast<uint32_t>(GpuPaintSparseResidency::Ready);
                }
                const uint32_t state = static_cast<uint32_t>(node.state);
                const uint32_t tag = static_cast<uint32_t>(is_mixed ?
                    GpuPaintSparseResidency::Ready : GpuPaintSparseResidency::Uniform);
                if (parent == kGpuPaintSparseInvalidSlot) {
                    root.state = state; root.tag = tag; root.child = handle;
                } else {
                    if (parent >= patch.pages.size()) return false;
                    auto& record = patch.pages[parent].child_block.children[child];
                    record.state = state; record.tag = tag; record.child = handle;
                }
                return true;
            });
        if (!encoded) return false;
    }
    if (next_page != mixed_page_count) return false;
    patch.prepared = true;
    out_patch = std::move(patch);
    return true;
}


// GPU process-record readback and host-owned immutable block staging
// Original source line: 4610
GpuPaintPersistentHierarchyJournalStoreResult append_streaming_journal_block(
    LayeredWorkingState& layers,
    GpuPaintPersistentHierarchyJournalBlockSnapshot& snapshot,
    const GpuPaintHostJournalRecords& records,
    uint64_t last_update_serial,
    GpuPaintPersistentHierarchyJournalBlockHandle* out_block = nullptr)
{
    if (last_update_serial == 0u)
        return GpuPaintPersistentHierarchyJournalStoreResult::InvalidArgument;
    const uint64_t previous_serial = snapshot.valid() ?
        snapshot.last_update_serial() : 0u;
    if (last_update_serial < previous_serial)
        return GpuPaintPersistentHierarchyJournalStoreResult::InvalidArgument;

    GpuPaintPersistentHierarchyJournalSealedBlockInfo block;
    block.storage =
        GpuPaintPersistentHierarchyJournalBlockStorage::StreamingOwned;
    block.record_count = static_cast<uint32_t>(records.size());
    block.record_capacity = block.record_count;
    block.record_stride =
        sizeof(GpuPaintPersistentHierarchyJournalGpuRecord);
    // Zero-record markers advance the transaction serial without inventing a
    // payload. For a real tail, the previous immutable checkpoint is the exact
    // chronological boundary even when several GUI updates coalesced records.
    block.first_update_serial = records.empty() ? last_update_serial :
        (previous_serial < last_update_serial ? previous_serial + 1u :
                                                last_update_serial);
    block.last_update_serial = last_update_serial;
    block.record_data = records.empty() ? nullptr : records.data();
    block.record_data_bytes = static_cast<uint64_t>(records.size()) *
        sizeof(GpuPaintPersistentHierarchyJournalGpuRecord);
    return layers.journal_store.append_sealed_block(
        layers.journal_transaction, block, snapshot, out_block);
}

GpuPaintPersistentHierarchyWorkingRuntimeStatus prepare_checkpoint_journal_readback(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime, LayeredWorkingState& layers,
    const GpuPaintPersistentHierarchyWorkingGlSet* shared_base, uint64_t budget,
    bool archive_checkpoint = false)
{
    using Status = GpuPaintPersistentHierarchyWorkingRuntimeStatus;
    const std::array<const GpuPaintPersistentHierarchyWorkingGlSet*, 2> sources =
        shared_base ? std::array<const GpuPaintPersistentHierarchyWorkingGlSet*, 2>{shared_base, &runtime.ready} :
                      std::array<const GpuPaintPersistentHierarchyWorkingGlSet*, 2>{&runtime.ready, nullptr};
    const size_t count = shared_base ? 2u : 1u;
    try {
        if (!layers.checkpoint_readback) {
            auto pending = std::make_unique<CheckpointJournalReadback>();
            pending->source_count = count;
            pending->generation = layers.generation;
            pending->archive_checkpoint = archive_checkpoint;
            pending->started_us = PaintProfiling::timestamp_us();
            for (size_t i = 0; i < count; ++i) {
                const auto& source = *sources[i];
                if (!source.publication_verified || source.dispatch_pending ||
                    source.journal_count > source.journal_capacity ||
                    (source.journal_count && !source.journal_ssbo)) return Status::JournalReadbackFailed;
                auto& dest = pending->sources[i];
                dest.buffer = source.journal_ssbo;
                dest.count = source.journal_count;
                dest.serial = source.update_serial;
                dest.offset = pending->bytes;
                pending->bytes += uint64_t(source.journal_count) * sizeof(GpuPaintPersistentHierarchyJournalGpuRecord);
            }
            const uint64_t owned = gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime);
            const uint64_t external = runtime.source.owner_resident_bytes;
            if (owned > budget || external > budget - owned || pending->bytes > budget - owned - external)
                return Status::AdmissionRejected;
            if (pending->bytes) {
                if (!create_buffer(pending->buffer, pending->bytes, GL_STREAM_READ)) return Status::BufferCreateFailed;
                ::glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
                for (size_t i = 0; i < count; ++i) {
                    const auto& source = pending->sources[i];
                    if (source.count && !copy_buffer_range(source.buffer, pending->buffer, 0u, source.offset,
                        uint64_t(source.count) * sizeof(GpuPaintPersistentHierarchyJournalGpuRecord)))
                        return Status::JournalReadbackFailed;
                }
                pending->fence = ::glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
                if (!pending->fence) return Status::FenceFailed;
                ::glFlush();
            }
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_checkpoint_readback policy=fenced_tail_copy_v1 result=queued"
                    << " stroke_id=" << runtime.stroke_id << " source_serial=" << runtime.ready.update_serial
                    << " checkpoint_kind=" << (archive_checkpoint ? "archive" : "flat")
                    << " bytes=" << pending->bytes << " peak_resident_bytes=" << owned + external + pending->bytes
                    << " queue_cpu_us=" << PaintProfiling::timestamp_us() - pending->started_us
                    << " synchronous_source_read=0";
            });
            layers.checkpoint_readback = std::move(pending);
            return Status::Pending;
        }
        auto& pending = *layers.checkpoint_readback;
        if (pending.source_count != count || pending.generation != layers.generation ||
            pending.archive_checkpoint != archive_checkpoint)
            return Status::SourceStale;
        for (size_t i = 0; i < count; ++i) {
            const auto& source = *sources[i];
            const auto& saved = pending.sources[i];
            if (!source.publication_verified || source.dispatch_pending ||
                source.journal_ssbo != saved.buffer || source.journal_count != saved.count ||
                source.update_serial != saved.serial) return Status::SourceStale;
        }
        if (pending.fence) {
            const GLenum wait = ::glClientWaitSync(pending.fence, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
            runtime.progress_fences.observe(PaintProfiling::timestamp_us(), 0u, runtime.ready.update_serial,
                "journal_copy", wait == GL_TIMEOUT_EXPIRED ? GpuPaintProgressFenceResult::Pending :
                wait == GL_WAIT_FAILED ? GpuPaintProgressFenceResult::Failed : GpuPaintProgressFenceResult::Ready);
            if (wait == GL_TIMEOUT_EXPIRED) return Status::Pending;
            if (wait == GL_WAIT_FAILED) return Status::FenceFailed;
            ::glDeleteSync(pending.fence); pending.fence = nullptr;
        }
        // Bound owner-thread host initialization and transfer per dispatch.
        // The immutable snapshot is not sealed/published until ALL tails arrive.
        constexpr size_t records_per_poll = 16384u;
        size_t remaining = records_per_poll;
        const auto started = PaintProfiling::timestamp_us();
        while (pending.next_source < count && remaining) {
            auto& source = pending.sources[pending.next_source];
            const size_t first = source.records.size();
            const size_t take = std::min<size_t>(source.count - first, remaining);
            if (take) {
                if (!first) source.records.reserve(source.count);
                source.records.resize(first + take);
                const size_t bytes = take * sizeof(GpuPaintPersistentHierarchyJournalGpuRecord);
                GLint previous_read_buffer = 0;
                ::glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous_read_buffer);
                ::glBindBuffer(GL_COPY_READ_BUFFER, pending.buffer);
                const void* mapped = ::glMapBufferRange(GL_COPY_READ_BUFFER,
                    GLintptr(source.offset + first * sizeof(GpuPaintPersistentHierarchyJournalGpuRecord)),
                    GLsizeiptr(bytes), GL_MAP_READ_BIT);
                if (!mapped) { ::glBindBuffer(GL_COPY_READ_BUFFER, GLuint(previous_read_buffer)); return Status::JournalReadbackFailed; }
                std::memcpy(source.records.data() + first, mapped, bytes);
                const bool intact = ::glUnmapBuffer(GL_COPY_READ_BUFFER) == GL_TRUE;
                ::glBindBuffer(GL_COPY_READ_BUFFER, GLuint(previous_read_buffer));
                if (!intact || ::glGetError() != GL_NO_ERROR) return Status::JournalReadbackFailed;
                remaining -= take;
            }
            if (source.records.size() == source.count) ++pending.next_source;
        }
        const uint64_t copy_us = PaintProfiling::timestamp_us() - started;
        pending.cpu_copy_us += copy_us;
        pending.max_poll_cpu_us = std::max(pending.max_poll_cpu_us, copy_us);
        if (remaining != records_per_poll) ++runtime.continuation_pause_count;
        if (pending.next_source != count) return Status::Pending;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_checkpoint_readback policy=fenced_tail_copy_v1 result=ready"
                << " stroke_id=" << runtime.stroke_id << " source_serial=" << runtime.ready.update_serial
                << " checkpoint_kind=" << (archive_checkpoint ? "archive" : "flat")
                << " bytes=" << pending.bytes << " cpu_copy_us=" << pending.cpu_copy_us
                << " max_poll_cpu_us=" << pending.max_poll_cpu_us
                << " elapsed_us=" << PaintProfiling::timestamp_us() - pending.started_us
                << " records_per_poll=" << records_per_poll << " synchronous_source_read=0";
        });
        return Status::Success;
    } catch (const std::bad_alloc&) { return Status::JournalReadbackFailed; }
}

void populate_working_evidence_report(
    GpuPaintPersistentHierarchyWorkingRuntimeReport& report,
    const GpuPaintPersistentHierarchyWorkingGlSet& set);

// The owner must redispatch the retained wire to advance one bounded transfer.
// Reporting Paused (without publication evidence) keeps preview and LeftUp on
// that path even though there is no compute CANDIDATE yet.
GpuPaintPersistentHierarchyWorkingRuntimeStatus checkpoint_readback_continuation_report(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& report)
{
    report = {};
    populate_working_evidence_report(report, runtime.ready);
    report.journal_selected_capacity = runtime.ready.journal_capacity;
    report.update_serial = runtime.ready.update_serial;
    report.previous_ready_preserved = runtime.ready.publication_verified;
    report.cow_checkpoint_requested = true;
    report.journal_streaming_checkpoint = true;
    report.journal_checkpoint_readback_pending = true;
    report.continuation_pending = true;
    report.continuation_pause_count = runtime.continuation_pause_count;
    return report.status = GpuPaintPersistentHierarchyWorkingRuntimeStatus::Paused;
}

bool stage_streaming_checkpoint_journal(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    LayeredWorkingState& layers,
    const GpuPaintPersistentHierarchyWorkingGlSet* shared_base,
    uint32_t& out_streamed_record_count,
    uint32_t& out_streamed_block_count,
    uint64_t& out_streamed_host_bytes)
{
    const uint64_t seal_started_us = PaintProfiling::timestamp_us();
    out_streamed_record_count = 0u;
    out_streamed_block_count = 0u;
    out_streamed_host_bytes = 0u;
    // These CPU blocks are speculative until the checkpoint image itself is
    // publication-verified. Overwriting this vector retires evidence from a
    // rejected/retried checkpoint without ever exposing it to the private
    // next-Store worker.
    layers.candidate_private_next_store_blocks.clear();
    if (!layers.journal_store_enabled || layers.journal_store_failed)
        return false;

    GpuPaintPersistentHierarchyJournalBlockSnapshot staged;
    if (!fork_journal_block_snapshot(
            runtime, layers, layers.ready_journal_blocks, staged,
            "fork_checkpoint_streaming_prefix"))
        return false;

    GpuPaintHostJournalRecords records;
    size_t source_index = 0u;
    const auto append_source = [&](
        const GpuPaintPersistentHierarchyWorkingGlSet& source) {
        // prepare_checkpoint_journal_readback already checked the frozen
        // source tuple and completed every bounded host transfer.
        if (!layers.checkpoint_readback || source_index >= layers.checkpoint_readback->source_count ||
            layers.checkpoint_readback->next_source != layers.checkpoint_readback->source_count)
            return GpuPaintPersistentHierarchyJournalStoreResult::InvalidBlock;
        auto& saved = layers.checkpoint_readback->sources[source_index++];
        if (saved.buffer != source.journal_ssbo || saved.count != source.journal_count ||
            saved.serial != source.update_serial || saved.records.size() != saved.count)
            return GpuPaintPersistentHierarchyJournalStoreResult::InvalidBlock;
        records = std::move(saved.records);
        if (records.empty())
            return GpuPaintPersistentHierarchyJournalStoreResult::Success;
        GpuPaintPersistentHierarchyJournalBlockHandle sealed_block;
        const auto append_result = append_streaming_journal_block(
            layers, staged, records, source.update_serial, &sealed_block);
        if (append_result ==
            GpuPaintPersistentHierarchyJournalStoreResult::Success) {
            out_streamed_record_count +=
                static_cast<uint32_t>(records.size());
            ++out_streamed_block_count;
            out_streamed_host_bytes += static_cast<uint64_t>(records.size()) *
                sizeof(GpuPaintPersistentHierarchyJournalGpuRecord);
            if (layers.private_next_store_worker != nullptr) {
                PrivateNextStoreInputBlock private_block;
                private_block.consumption = {layers.journal_transaction, sealed_block,
                    static_cast<uint32_t>(records.size()), source.update_serial};
                private_block.update_serial = source.update_serial;
                private_block.records = std::move(records);
                layers.candidate_private_next_store_blocks.emplace_back(
                    std::move(private_block));
            }
        }
        return append_result;
    };

    GpuPaintPersistentHierarchyJournalStoreResult result =
        GpuPaintPersistentHierarchyJournalStoreResult::Success;
    if (shared_base != nullptr)
        result = append_source(*shared_base);
    if (result == GpuPaintPersistentHierarchyJournalStoreResult::Success)
        result = append_source(runtime.ready);
    if (result == GpuPaintPersistentHierarchyJournalStoreResult::Success &&
        out_streamed_block_count == 0u) {
        // Hierarchy-only progress still advances the transaction serial. The
        // marker makes final sealing idempotent without retaining an empty GL
        // allocation as artificial authority evidence.
        result = append_streaming_journal_block(
            layers, staged,
            GpuPaintHostJournalRecords {},
            runtime.ready.update_serial);
        if (result ==
            GpuPaintPersistentHierarchyJournalStoreResult::Success)
            ++out_streamed_block_count;
    }
    if (result != GpuPaintPersistentHierarchyJournalStoreResult::Success) {
        if (staged.valid())
            layers.journal_store.release_snapshot(
                staged, runtime.publication_serial);
        disable_journal_block_store(
            layers, runtime.stroke_id, "stage_checkpoint_streaming_tail",
            result);
        layers.candidate_private_next_store_blocks.clear();
        layers.checkpoint_readback.reset();
        return false;
    }

    layers.candidate_journal_blocks = std::move(staged);
    layers.checkpoint_readback.reset();
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_persistent_hierarchy_journal_block_store"
            << " stroke_id=" << runtime.stroke_id
            << " result=checkpoint_tail_sealed"
            << " update_serial=" << runtime.ready.update_serial
            << " streamed_record_count=" << out_streamed_record_count
            << " streamed_block_count=" << out_streamed_block_count
            << " streamed_host_bytes=" << out_streamed_host_bytes
            << " seal_cpu_us="
            << (PaintProfiling::timestamp_us() - seal_started_us)
            << " authority_block_count="
            << layers.candidate_journal_blocks.block_count()
            << " authority_record_count="
            << layers.candidate_journal_blocks.record_count()
            << " authority_host_bytes="
            << layers.candidate_journal_blocks.host_bytes()
            << " streaming_active="
            << (layers.journal_store_streaming_active ? 1 : 0)
            << " legacy_flat_compatibility="
            << (layers.journal_store_streaming_active ? 0 : 1);
    });
    return true;
}


// Legacy flat checkpoint (Page archive checkpoint remains active separately)
// Original source line: 6552
// P2-B flattens the publication-verified READY delta and its optional immutable
// base into one standalone image. Phase-0 remains immutable. Reachable pages
// are copied on the GPU, stale pages hidden by later uniform writes are omitted,
// and Journal-V2 physical proof/index fields are rebuilt against the compact
// page addresses. The canonical first-before/latest-after words are preserved.
static GpuPaintPersistentHierarchyWorkingRuntimeStatus
dispatch_cow_checkpoint(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const GpuPaintPersistentHierarchyWorkingWire& wire,
    GLuint working_program,
    uint64_t update_serial,
    const GpuPaintPersistentHierarchyWorkingRuntimeOptions& options,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& out_report)
{
    LayeredWorkingState& layers = layered_state(runtime);
    // A pending journal copy must resume the checkpoint kind that created it.
    // Archive tails use the same bounded transfer as flat tails before sealing.
    if (layers.checkpoint_readback ? layers.checkpoint_readback->archive_checkpoint :
        (options.archive_page_checkpoints || layers.page_cache != nullptr))
        return start_archive_checkpoint(runtime, wire, working_program, update_serial, options, out_report);
    const bool ready_has_shared_base = layers.shared_base_valid &&
        layers.ready_uses_shared_base &&
        layers.ready_generation == layers.generation;
    const GpuPaintPersistentHierarchyWorkingGlSet* shared_base =
        ready_has_shared_base ? &layers.shared_base : nullptr;
    const bool streaming_checkpoint = layers.journal_store_enabled &&
        !layers.journal_store_failed;
    const uint64_t preserved_journal_count_64 =
        static_cast<uint64_t>(runtime.ready.journal_count) +
        (shared_base != nullptr ? shared_base->journal_count : 0u);
    const bool preserved_journal_count_fits =
        preserved_journal_count_64 <= std::numeric_limits<uint32_t>::max();
    const uint32_t preserved_journal_count =
        preserved_journal_count_fits ?
            static_cast<uint32_t>(preserved_journal_count_64) : 0u;

    // Legacy compatibility compacts both immutable journal layers into one
    // bounded destination. Stage-2 streaming seals those layers into the Store
    // instead, so the capacity calculations below are deliberately retained
    // only as a lossless fallback before the first streamed publication.
    const uint32_t journal_capacity_limit =
        runtime.journal_capacity_max_capacity != 0u ?
            runtime.journal_capacity_max_capacity : options.journal_capacity;
    const uint32_t default_checkpoint_journal_capacity =
        runtime.journal_shrink_checkpoint_required ?
            options.journal_capacity : runtime.ready.journal_capacity;
    const uint32_t requested_checkpoint_journal_capacity =
        runtime.journal_checkpoint_capacity_hint != 0u ?
            runtime.journal_checkpoint_capacity_hint :
            default_checkpoint_journal_capacity;
    // Capacity must cover every raw source record, not merely READY's local
    // delta. The shader may coalesce duplicate logical keys, but treating that
    // optional reduction as guaranteed made layered shrink speculative: a
    // shared-base + delta count of 804,987 was admitted into 524,288 records,
    // overflowed deterministically, and then could not afford its growth retry.
    // A conservative raw-count floor makes the first checkpoint executable;
    // any later coalescing is retained only as free suffix headroom.
    const uint32_t minimum_checkpoint_journal_capacity = std::max(
        preserved_journal_count,
        runtime.journal_checkpoint_capacity_growth_floor);
    const uint32_t legacy_checkpoint_journal_capacity = std::min(
        journal_capacity_limit,
        std::max(requested_checkpoint_journal_capacity,
                 minimum_checkpoint_journal_capacity));
    // Store streaming makes the checkpoint destination a hierarchy-only seal.
    // One inert record preserves the non-zero GL allocation contract; neither
    // historical records nor a model-sized node index are copied into this
    // image. The next ordinary suffix allocates its own bounded active window.
    const uint32_t checkpoint_journal_capacity = streaming_checkpoint ? 1u :
        legacy_checkpoint_journal_capacity;
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    populate_wire_compaction_report(runtime, report);
    report.frontier_capacity = options.frontier_capacity;
    report.update_serial = update_serial;
    report.previous_ready_preserved = runtime.ready.publication_verified;
    report.cow_checkpoint_requested = true;
    report.cow_checkpoint_count = runtime.cow_checkpoint_count + 1u;
    report.checkpoint_preserved_journal_count = preserved_journal_count;
    report.journal_capacity = checkpoint_journal_capacity;
    report.evidence_allocation_planned = true;
    report.dispatch_evidence_layout = gpu_paint_dispatch_evidence_layout(options.page_native_fast_path);
    report.journal_previous_capacity = runtime.ready.journal_capacity;
    report.journal_selected_capacity = checkpoint_journal_capacity;
    report.journal_capacity_growth_floor =
        runtime.journal_capacity_growth_floor;
    report.cow_local_page_max_capacity =
        runtime.cow_override_page_max_capacity;
    report.journal_streaming_active =
        layers.journal_store_streaming_active;
    report.journal_streaming_checkpoint = streaming_checkpoint;
    report.journal_store_record_count =
        layers.ready_journal_blocks.record_count();
    report.journal_store_host_bytes =
        layers.ready_journal_blocks.host_bytes();
    report.journal_capacity_shrink_requested =
        runtime.journal_shrink_checkpoint_required ||
        streaming_checkpoint;
    if (runtime.ready.journal_capacity > checkpoint_journal_capacity)
        report.journal_steady_peak_bytes_saved =
            static_cast<uint64_t>(runtime.ready.journal_capacity -
                                  checkpoint_journal_capacity) *
            sizeof(GpuPaintPersistentHierarchyJournalGpuRecord) * 2u;
    report.scratch_budget_bytes = options.scratch_budget_bytes;
    report.residency_budget_bytes = options.total_residency_budget_bytes;
    report.admission_reason = runtime.checkpoint_admission_reason;
    report.requested_segment_count = static_cast<uint32_t>(wire.segments.size());
    if (layers.journal_store_streaming_active &&
        layers.journal_store_failed) {
        out_report = report;
        return fail(
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::
                JournalReadbackFailed,
            out_report);
    }
    if ((!streaming_checkpoint && !preserved_journal_count_fits) ||
        !runtime.cow_checkpoint_required ||
        !runtime.ready.publication_verified ||
        !ready_page_layout_is_valid(runtime, &layers) ||
        runtime.ready.dispatch_pending || runtime.ready.update_serial == 0u ||
        runtime.ready.cow_override_ssbo == 0u ||
        runtime.ready.cow_override_tbo == 0u ||
        runtime.ready.journal_ssbo == 0u ||
        (shared_base != nullptr &&
         (shared_base->cow_override_tbo == 0u ||
          shared_base->journal_ssbo == 0u ||
          shared_base->journal_control_ssbo == 0u)) ||
        (!streaming_checkpoint &&
         checkpoint_journal_capacity < preserved_journal_count) ||
        runtime.ready.wire_base_segment_count !=
            runtime.wire_base_segment_count ||
        runtime.ready.applied_segment_count == 0u ||
        runtime.ready.applied_segment_count > wire.segments.size()) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::InvalidArgument,
                    out_report);
    }

    const uint32_t source_page_capacity = runtime.source.page_capacity;
    // The checkpoint copies the effective parent+child root union. Keeping the
    // normal million-root growth reserve here made a short-stroke recovery pay for a
    // large empty root-node array while the old immutable layers were still
    // alive. One slot is retained for the legal empty-overlay case because the
    // GL buffer helpers intentionally reject zero-byte allocations.
    const uint64_t checkpoint_source_root_count_64 =
        static_cast<uint64_t>(runtime.ready.cow_root_override_count) +
        (shared_base != nullptr ?
             shared_base->cow_root_override_count : 0u);
    const bool checkpoint_source_root_count_fits =
        checkpoint_source_root_count_64 <=
            std::numeric_limits<uint32_t>::max();
    const uint32_t checkpoint_source_root_count =
        checkpoint_source_root_count_fits ?
            static_cast<uint32_t>(checkpoint_source_root_count_64) : 0u;
    const uint32_t root_override_capacity = static_cast<uint32_t>(
        std::min<uint64_t>(runtime.source.root_count,
                           std::max<uint64_t>(
                               1u, checkpoint_source_root_count_64)));
    // A pressure checkpoint is a flattening transaction, not a future suffix
    // growth allocation. Its destination only needs to hold all currently
    // allocated physical pages from the immutable parent and READY delta.
    // Ordinary dispatch still retains the configured 262K initial reserve
    // after this compact image is published.
    //
    // A pressure checkpoint may deliberately use a smaller destination than
    // READY. The source allocation cursor is a strict upper bound on the
    // number of reachable pages copied by the shader.
    const uint32_t requested_checkpoint_page_capacity =
        runtime.cow_checkpoint_page_capacity_hint != 0u ?
            runtime.cow_checkpoint_page_capacity_hint :
            runtime.ready.cow_override_page_capacity;
    const uint64_t physical_source_page_count_64 =
        static_cast<uint64_t>(runtime.ready.cow_override_page_count) +
        (shared_base != nullptr ? shared_base->cow_override_page_count : 0u);
    const bool physical_source_page_count_fits =
        physical_source_page_count_64 <=
            std::numeric_limits<uint32_t>::max();
    const uint32_t physical_source_page_count =
        physical_source_page_count_fits ?
            static_cast<uint32_t>(physical_source_page_count_64) : 0u;

    // Do not clamp this cumulative flattening destination to the mutable COW
    // suffix limit. READY can consist of an immutable base plus a local delta,
    // and their combined live image may naturally cross the 1M-page suffix
    // window even though each individual window stayed bounded. Truncating the
    // known source upper bound made the checkpoint deterministically overflow
    // (for example 1,116,077 source pages into 1,048,576 slots) and converted a
    // healthy long stroke into runtime_cow_page_capacity. The exact residency
    // gate below and the GL device-shape checks remain the allocation limits.
    const uint64_t page_override_capacity_64 = std::max<uint64_t>(
        {1u, requested_checkpoint_page_capacity,
         physical_source_page_count_64});
    const bool page_override_capacity_fits =
        page_override_capacity_64 <= std::numeric_limits<uint32_t>::max();
    const uint32_t page_override_capacity =
        page_override_capacity_fits ?
            static_cast<uint32_t>(page_override_capacity_64) : 0u;
    // At any traversal depth there can be no more frontier entries than the
    // roots, or than the four child nodes in every physically allocated page.
    // Clamp that proven upper bound to the configured shader ceiling. The old
    // full-size frontiers are deleted before the compact destination is
    // allocated, so admission below describes the real allocation peak rather
    // than merely an accounting discount.
    const uint64_t reachable_child_count =
        physical_source_page_count_64 * 4u;
    const uint64_t checkpoint_frontier_upper_bound = std::max<uint64_t>(
        1u, std::max<uint64_t>(checkpoint_source_root_count_64,
                               reachable_child_count));
    const uint32_t checkpoint_frontier_capacity = static_cast<uint32_t>(
        std::min<uint64_t>(options.frontier_capacity,
                           checkpoint_frontier_upper_bound));
    const uint64_t page_capacity_64 =
        static_cast<uint64_t>(source_page_capacity) + page_override_capacity;
    const uint64_t dispatch_evidence_word_capacity_64 =
        options.page_native_fast_path ?
        gpu_paint_persistent_hierarchy_page_dirty_bitmap_word_capacity(
            root_override_capacity, page_override_capacity) :
        gpu_paint_persistent_hierarchy_journal_node_index_capacity(
            root_override_capacity, page_override_capacity);
    if (root_override_capacity == 0u ||
        checkpoint_frontier_capacity == 0u ||
        !checkpoint_source_root_count_fits ||
        !physical_source_page_count_fits ||
        !page_override_capacity_fits ||
        page_override_capacity == 0u ||
        page_capacity_64 > std::numeric_limits<uint32_t>::max() ||
        dispatch_evidence_word_capacity_64 > std::numeric_limits<uint32_t>::max()) {
        report.admission_reason =
            GpuPaintPersistentHierarchyWorkingAdmissionReason::CowLayout;
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
                    out_report);
    }
    const uint32_t page_capacity = static_cast<uint32_t>(page_capacity_64);
    const uint32_t dispatch_evidence_word_capacity = streaming_checkpoint ? 1u :
        static_cast<uint32_t>(dispatch_evidence_word_capacity_64);
    populate_working_evidence_report(report, checkpoint_journal_capacity,
        dispatch_evidence_word_capacity, gpu_paint_dispatch_evidence_layout(options.page_native_fast_path));
    report.cow_checkpoint_page_capacity = page_override_capacity;
    report.cow_checkpoint_exceeds_local_max =
        page_override_capacity > runtime.cow_override_page_max_capacity;
    report.frontier_capacity = checkpoint_frontier_capacity;

    uint64_t cow_override_bytes = 0u;
    uint64_t ready_evidence_bytes = 0u;
    uint64_t candidate_evidence_bytes = 0u;
    uint64_t planned_scratch = 0u;
    uint64_t ready_image_bytes = 0u;
    uint64_t candidate_image_bytes = 0u;
    if (!cow_override_layout_bytes(
            runtime.source.root_count, root_override_capacity,
            page_override_capacity, cow_override_bytes) ||
        cow_override_bytes > std::numeric_limits<uint64_t>::max() -
            sizeof(GpuPaintPersistentHierarchyGpuHeader)) {
        report.admission_reason =
            GpuPaintPersistentHierarchyWorkingAdmissionReason::CowLayout;
        out_report = report;
        return fail(
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
            out_report);
    }
    if (!working_evidence_bytes(runtime.ready.journal_capacity,
                       runtime.ready.dispatch_evidence_word_capacity,
                       ready_evidence_bytes) ||
        !working_evidence_bytes(checkpoint_journal_capacity,
                       dispatch_evidence_word_capacity,
                       candidate_evidence_bytes)) {
        report.admission_reason =
            GpuPaintPersistentHierarchyWorkingAdmissionReason::JournalLayout;
        out_report = report;
        return fail(
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
            out_report);
    }
    if (!checkpoint_scratch_bytes(
            runtime, checkpoint_frontier_capacity, planned_scratch)) {
        report.admission_reason =
            GpuPaintPersistentHierarchyWorkingAdmissionReason::ScratchLayout;
        out_report = report;
        return fail(
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
            out_report);
    }
    report.scratch_bytes = planned_scratch;
    if (planned_scratch > options.scratch_budget_bytes) {
        report.admission_reason =
            GpuPaintPersistentHierarchyWorkingAdmissionReason::ScratchBudget;
        report.scratch_budget_exceeded = true;
        out_report = report;
        return fail(
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
            out_report);
    }
    ready_image_bytes = runtime.ready.cow_override_bytes +
        sizeof(GpuPaintPersistentHierarchyGpuHeader);
    candidate_image_bytes = cow_override_bytes +
        sizeof(GpuPaintPersistentHierarchyGpuHeader);
    report.phase0_owner_resident_bytes = runtime.source.owner_resident_bytes;
    uint64_t checkpoint_immutable_owner_bytes =
        report.phase0_owner_resident_bytes;
    if (shared_base != nullptr) {
        uint64_t shared_evidence_bytes = 0u;
        if (!working_evidence_bytes(shared_base->journal_capacity,
                           shared_base->dispatch_evidence_word_capacity,
                           shared_evidence_bytes) ||
            checkpoint_immutable_owner_bytes >
                std::numeric_limits<uint64_t>::max() -
                    shared_base->hierarchy.resident_bytes ||
            checkpoint_immutable_owner_bytes +
                    shared_base->hierarchy.resident_bytes >
                std::numeric_limits<uint64_t>::max() -
                    shared_evidence_bytes) {
            report.admission_reason =
                GpuPaintPersistentHierarchyWorkingAdmissionReason::JournalLayout;
            out_report = report;
            return fail(
                GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
                out_report);
        }
        checkpoint_immutable_owner_bytes +=
            shared_base->hierarchy.resident_bytes + shared_evidence_bytes;
    }
    report.cow_override_bytes = cow_override_bytes;
    if (runtime.ready.cow_override_bytes == 0u ||
        !admit_asymmetric_checkpoint_peak(
            checkpoint_immutable_owner_bytes, ready_image_bytes,
            candidate_image_bytes,
            ready_evidence_bytes, candidate_evidence_bytes, planned_scratch,
            options.total_residency_budget_bytes,
            report.total_residency_bytes)) {
        report.admission_reason =
            GpuPaintPersistentHierarchyWorkingAdmissionReason::ResidencyBudget;
        report.residency_budget_exceeded =
            report.total_residency_bytes != 0u &&
            report.total_residency_bytes >
                options.total_residency_budget_bytes;
        // GL buffer helpers intentionally reject zero-byte allocations; one
        // record is the physical floor for a logically empty journal.
        const uint32_t compact_journal_capacity = std::max(
            {1u, preserved_journal_count,
             runtime.journal_checkpoint_capacity_growth_floor});
        const bool journal_compaction_progress =
            report.residency_budget_exceeded &&
            compact_journal_capacity < checkpoint_journal_capacity;
        const uint64_t journal_peak_bytes_saved =
            journal_compaction_progress ?
                static_cast<uint64_t>(checkpoint_journal_capacity -
                                      compact_journal_capacity) *
                    sizeof(GpuPaintPersistentHierarchyJournalGpuRecord) : 0u;
        const uint64_t peak_after_journal =
            journal_peak_bytes_saved <= report.total_residency_bytes ?
                report.total_residency_bytes - journal_peak_bytes_saved : 0u;

        // The checkpoint destination is immutable until publication, so it
        // needs no append reserve: the complete shared-base + READY-delta raw
        // count is the strict worst case even when shader coalescing saves no
        // records. If that safe compaction is still insufficient, retire the
        // model-sized history head table next. Checkpoint modes never bind or
        // read it, and its CPU active-facet mirror supports sparse restoration
        // after the old READY/base pair has been retired at the fence.
        uint64_t retired_scratch_bytes = 0u;
        if (report.residency_budget_exceeded &&
            peak_after_journal > options.total_residency_budget_bytes)
            retired_scratch_bytes =
                retire_checkpoint_rebuildable_history_scratch(runtime);
        const uint64_t recovery_peak_bytes_saved =
            journal_peak_bytes_saved <=
                    std::numeric_limits<uint64_t>::max() -
                        retired_scratch_bytes ?
                journal_peak_bytes_saved + retired_scratch_bytes :
                std::numeric_limits<uint64_t>::max();
        const uint64_t selected_recovery_peak =
            recovery_peak_bytes_saved <= report.total_residency_bytes ?
                report.total_residency_bytes - recovery_peak_bytes_saved : 0u;
        const bool recovery_progress = journal_compaction_progress ||
            retired_scratch_bytes != 0u;
        if (recovery_progress) {
            if (journal_compaction_progress) {
                runtime.journal_checkpoint_capacity_hint =
                    compact_journal_capacity;
                runtime.journal_shrink_checkpoint_required =
                    compact_journal_capacity <
                        runtime.ready.journal_capacity;
                report.journal_selected_capacity =
                    compact_journal_capacity;
                report.journal_capacity_shrink_requested =
                    runtime.journal_shrink_checkpoint_required;
                if (runtime.ready.journal_capacity >
                    compact_journal_capacity)
                    report.journal_steady_peak_bytes_saved =
                        static_cast<uint64_t>(
                            runtime.ready.journal_capacity -
                            compact_journal_capacity) *
                        sizeof(
                            GpuPaintPersistentHierarchyJournalGpuRecord) *
                        2u;
            }
            report.checkpoint_retired_scratch_bytes =
                retired_scratch_bytes;
            report.checkpoint_recovery_peak_bytes_saved =
                recovery_peak_bytes_saved;
            report.checkpoint_recovery_selected_peak_bytes =
                selected_recovery_peak;
            report.history_head_sparse_restore =
                runtime.history_facet_head_sparse_restore_required;
            ++runtime.continuation_pause_count;
            report.continuation_pause_count =
                runtime.continuation_pause_count;
            report.continuation_pending = true;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_persistent_hierarchy_checkpoint_residency_recovery"
                    << " stroke_id=" << runtime.stroke_id
                    << " result=paused_staged_release"
                    << " update_serial=" << update_serial
                    << " layered_journal_count="
                    << preserved_journal_count
                    << " ready_delta_journal_count="
                    << runtime.ready.journal_count
                    << " shared_base_journal_count="
                    << (shared_base != nullptr ? shared_base->journal_count : 0u)
                    << " requested_journal_capacity="
                    << checkpoint_journal_capacity
                    << " selected_journal_capacity="
                    << (journal_compaction_progress ?
                            compact_journal_capacity :
                            checkpoint_journal_capacity)
                    << " checkpoint_growth_floor="
                    << runtime.journal_checkpoint_capacity_growth_floor
                    << " suffix_growth_floor="
                    << runtime.journal_capacity_growth_floor
                    << " requested_peak_residency_bytes="
                    << report.total_residency_bytes
                    << " selected_peak_residency_bytes="
                    << selected_recovery_peak
                    << " peak_bytes_saved="
                    << recovery_peak_bytes_saved
                    << " journal_peak_bytes_saved="
                    << journal_peak_bytes_saved
                    << " retired_scratch_bytes="
                    << retired_scratch_bytes
                    << " active_history_facet_count="
                    << runtime.history_active_facets.size()
                    << " history_head_sparse_restore="
                    << (runtime.history_facet_head_sparse_restore_required ?
                            1 : 0)
                    << " residency_budget_bytes="
                    << options.total_residency_budget_bytes;
            });
            release_work_set(runtime.candidate);
            report.status =
                GpuPaintPersistentHierarchyWorkingRuntimeStatus::Paused;
            out_report = report;
            return report.status;
        }

        // All lossless staged releases above have already been exhausted.
        // Retrying this exact allocation under an unchanged fixed budget cannot
        // make progress. Surface admission failure to the ordered input queue:
        // it retains accepted previews/input and pauses until Undo removes the
        // failed operation. READY and the committed Store remain authoritative.
        // Previously Paused scheduled the same checkpoint every render frame
        // indefinitely (30K+ retries), misleadingly appearing to still compute.
        if (report.residency_budget_exceeded &&
            gpu_paint_persistent_hierarchy_streaming_pressure_reason(
                runtime.checkpoint_admission_reason)) {
            report.continuation_pending = false;
            report.checkpoint_residency_backpressure = true;
            report.checkpoint_recovery_selected_peak_bytes =
                report.total_residency_bytes;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_checkpoint_progress result=resource_blocked"
                    << " stroke_id=" << runtime.stroke_id
                    << " required_peak_bytes=" << report.total_residency_bytes
                    << " budget_bytes=" << options.total_residency_budget_bytes
                    << " staged_release_exhausted=1 retry_without_resource_change=0";
            });
            release_work_set(runtime.candidate);
            out_report = report;
            return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
                        out_report);
        }
        out_report = report;
        return fail(
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
            out_report);
    }
    report.working_reserved_bytes = report.total_residency_bytes -
        report.phase0_owner_resident_bytes;

    uint32_t streamed_record_count = 0u;
    uint32_t streamed_block_count = 0u;
    uint64_t streamed_host_bytes = 0u;
    if (streaming_checkpoint) {
        const auto readback = prepare_checkpoint_journal_readback(runtime, layers, shared_base,
            options.total_residency_budget_bytes);
        if (readback == GpuPaintPersistentHierarchyWorkingRuntimeStatus::Pending) {
            report.journal_checkpoint_readback_pending = true;
            report.previous_ready_preserved = runtime.ready.publication_verified;
            report.continuation_pending = true;
            report.status = GpuPaintPersistentHierarchyWorkingRuntimeStatus::Paused;
            out_report = report;
            return report.status;
        }
        if (readback != GpuPaintPersistentHierarchyWorkingRuntimeStatus::Success) {
            layers.checkpoint_readback.reset();
            // No synchronous retry of a live tail. Preserve the existing
            // lossless fallback before streaming, fail closed afterwards.
            disable_journal_block_store(layers, runtime.stroke_id, "checkpoint_readback",
                GpuPaintPersistentHierarchyJournalStoreResult::PayloadUnavailable);
            report.status = layers.journal_store_streaming_active ? readback :
                GpuPaintPersistentHierarchyWorkingRuntimeStatus::Paused;
            report.continuation_pending = !layers.journal_store_streaming_active;
            out_report = report;
            return report.status;
        }
    }
    if (streaming_checkpoint && !stage_streaming_checkpoint_journal(
            runtime, layers, shared_base, streamed_record_count,
            streamed_block_count, streamed_host_bytes)) {
        layers.checkpoint_readback.reset();
        // Before the first streaming publication every record is still present
        // in legacy GPU journals, so disabling the optional Store and retrying
        // the old checkpoint is lossless. Once streaming is active, no such
        // replay source exists and the transaction must fail closed.
        report.continuation_pending =
            !layers.journal_store_streaming_active;
        report.status = layers.journal_store_streaming_active ?
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::
                JournalReadbackFailed :
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::Paused;
        out_report = report;
        return report.status;
    }
    report.journal_streaming_active =
        layers.journal_store_streaming_active;
    report.journal_streaming_checkpoint = streaming_checkpoint;
    report.journal_streamed_record_count = streamed_record_count;
    report.journal_streamed_block_count = streamed_block_count;
    report.journal_streamed_host_bytes = streamed_host_bytes;
    report.journal_store_record_count = streaming_checkpoint ?
        layers.candidate_journal_blocks.record_count() : 0u;
    report.journal_store_host_bytes = streaming_checkpoint ?
        layers.candidate_journal_blocks.host_bytes() : 0u;

    release_work_set(runtime.candidate);
    layers.candidate_uses_shared_base = false;
    layers.candidate_parent_is_ready = false;
    layers.candidate_generation = 0u;
    layers.candidate_base_page_capacity = source_page_capacity;

    // Frontier contents are transient and READY owns none of them. Retire the
    // normal growth reserve before creating the third hierarchy image; doing
    // this afterward would make the driver's true allocation peak larger than
    // the peak admitted above. The next ordinary suffix dispatch restores its
    // configured capacity (or a previously learned overflow hint).
    if (runtime.frontier_capacity != checkpoint_frontier_capacity ||
        runtime.frontier_a_ssbo == 0u || runtime.frontier_b_ssbo == 0u) {
        delete_buffer(runtime.frontier_a_ssbo);
        delete_buffer(runtime.frontier_b_ssbo);
        runtime.frontier_capacity = 0u;
        const size_t checkpoint_frontier_bytes =
            static_cast<size_t>(checkpoint_frontier_capacity) *
            sizeof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord);
        if (!create_buffer(runtime.frontier_a_ssbo,
                           checkpoint_frontier_bytes, GL_DYNAMIC_DRAW) ||
            !create_buffer(runtime.frontier_b_ssbo,
                           checkpoint_frontier_bytes, GL_DYNAMIC_DRAW)) {
            delete_buffer(runtime.frontier_a_ssbo);
            delete_buffer(runtime.frontier_b_ssbo);
            release_work_set(runtime.candidate);
            out_report = report;
            return fail(
                GpuPaintPersistentHierarchyWorkingRuntimeStatus::BufferCreateFailed,
                out_report, ::glGetError());
        }
        runtime.frontier_capacity = checkpoint_frontier_capacity;
    }
    bool cow_created = false;
    if (!ensure_cow_set(runtime.candidate, runtime.source,
                        runtime.source.page_capacity,
                        root_override_capacity, page_override_capacity,
                        cow_created) ||
        !ensure_working_evidence_set(runtime.candidate,
                            checkpoint_journal_capacity, dispatch_evidence_word_capacity,
                            gpu_paint_dispatch_evidence_layout(options.page_native_fast_path)) ||
        !clear_cow_root_directory(runtime.candidate,
                                  runtime.source.root_count) ||
        !clear_u32_buffer(runtime.candidate.dispatch_evidence_ssbo,
                          gpu_paint_dispatch_evidence_empty_word(runtime.candidate.dispatch_evidence_layout))) {
        release_work_set(runtime.candidate);
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::BufferCreateFailed,
                    out_report, ::glGetError());
    }
    runtime.candidate.cow_directory_empty = true;
    runtime.candidate.dispatch_evidence_empty = true;


    size_t control_capacity = runtime.control_ssbo == 0u ? 0u :
        sizeof(GpuPaintPersistentHierarchyWorkingControlGpuRecord);
    if (!ensure_scratch_buffer(
            runtime.control_ssbo, control_capacity,
            sizeof(GpuPaintPersistentHierarchyWorkingControlGpuRecord)) ||
        !ensure_completion_receipt(runtime)) {
        release_work_set(runtime.candidate);
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::BufferCreateFailed,
                    out_report, ::glGetError());
    }

    uint32_t revision_words[2];
    split_u64(update_serial, revision_words[0], revision_words[1]);
    const uint32_t staging = static_cast<uint32_t>(
        GpuPaintPersistentHierarchyPublicationState::Staging);
    GpuPaintPersistentHierarchyGpuHeader header;
    header.root_count = runtime.source.root_count;
    header.page_capacity = page_capacity;
    split_u64(runtime.source.allocator_epoch,
              header.allocator_epoch_lo, header.allocator_epoch_hi);
    header.working_revision_lo = revision_words[0];
    header.working_revision_hi = revision_words[1];
    header.free_base = source_page_capacity;
    header.free_count = page_override_capacity;
    header.publication_state = staging;
    header.reserved2 = 0u;

    GpuPaintPersistentHierarchyWorkingControlGpuRecord control;
    control.frontier_capacity = checkpoint_frontier_capacity;
    control.segment_count = runtime.ready.applied_segment_count;
    control.indirect_args[0] = 1u;
    control.indirect_args[1] = 1u;
    control.indirect_args[2] = 1u;
    control.publication_state = staging;
    GpuPaintPersistentHierarchyJournalControlGpuRecord journal_control;
    journal_control.capacity = checkpoint_journal_capacity;
    journal_control.coalesced_update_count = streaming_checkpoint ? 0u :
        runtime.ready.journal_coalesced_update_count;
    if (!upload_buffer(runtime.candidate.hierarchy.header_ssbo,
                       &header, sizeof(header)) ||
        !upload_buffer(runtime.control_ssbo, &control, sizeof(control)) ||
        !upload_buffer(runtime.candidate.journal_control_ssbo,
                       &journal_control, sizeof(journal_control))) {
        release_work_set(runtime.candidate);
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::ScratchUploadFailed,
                    out_report, ::glGetError());
    }

    GLint max_group_count = 0;
    ::glGetIntegeri_v(GL_MAX_COMPUTE_WORK_GROUP_COUNT, 0u, &max_group_count);
    const uint64_t validation_record_count = std::max<uint64_t>(
        std::max<uint64_t>(root_override_capacity,
                           page_override_capacity),
        checkpoint_journal_capacity);
    const uint64_t validation_group_count = std::max<uint64_t>(
        1u, (validation_record_count +
             kGpuPaintPersistentHierarchyWorkingWorkgroupSize - 1u) /
                kGpuPaintPersistentHierarchyWorkingWorkgroupSize);
    if (max_group_count <= 0 ||
        validation_group_count > static_cast<uint64_t>(max_group_count)) {
        release_work_set(runtime.candidate);
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
                    out_report, ::glGetError());
    }

    ::glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT |
                      GL_SHADER_STORAGE_BARRIER_BIT |
                      GL_COMMAND_BARRIER_BIT);
    runtime.candidate.cow_directory_empty = false;
    runtime.candidate.dispatch_evidence_empty = false;
    ::glUseProgram(working_program);
    // Checkpoint construction rewrites the whole compact image. Keep its
    // validation independent of dispatch-local Page dirty evidence.
    ::glUniform1ui(::glGetUniformLocation(
        working_program, "u_incremental_validation"), 0u);
    ::glUniform1ui(::glGetUniformLocation(
        working_program, "u_seed_root_override_count"), 0u);
    ::glUniform1ui(::glGetUniformLocation(
        working_program, "u_seed_page_allocation_count"), 0u);
    ::glUniform1ui(::glGetUniformLocation(
        working_program, "u_dirty_root_word_count"), 0u);
    ::glUniform1ui(::glGetUniformLocation(
        working_program, "u_dirty_page_word_count"), 0u);
    GLint mode_location = -1;
    GLint segment_count_location = -1;
    GLint fixed_root_count_location = -1;
    GLint frontier_capacity_location = -1;
    GLint target_state_location = -1;
    GLint max_cells_location = -1;
    GLint max_tests_location = -1;
    GLint journal_capacity_location = -1;
    GLint history_indexed_location = -1;
    GLint applied_segment_count_location = -1;
    GLint seed_journal_count_location = -1;
    GLint history_patch_count_location = -1;
    GLint indexed_mode_base_location = -1;
    GLint indexed_mode_end_location = -1;
    GLint source_page_capacity_location = -1;
    GLint base_page_capacity_location = -1;
    GLint base_implicit_default_roots_location = -1;
    GLint root_override_capacity_location = -1;
    GLint journal_root_index_capacity_location = -1;
    GLint override_page_capacity_location = -1;
    GLint checkpoint_root_count_location = -1;
    GLint checkpoint_root_capacity_location = -1;
    GLint checkpoint_page_count_location = -1;
    GLint checkpoint_base_page_capacity_location = -1;
    GLint checkpoint_journal_count_location = -1;
    GLint parent_enabled_location = -1;
    GLint parent_root_capacity_location = -1;
    GLint parent_root_count_location = -1;
    GLint parent_page_count_location = -1;
    GLint base_root_buffer_location = -1;
    GLint base_child_buffer_location = -1;
    GLint base_slot_buffer_location = -1;
    GLint checkpoint_cow_buffer_location = -1;
    GLint parent_cow_buffer_location = -1;
    const bool uniforms_ready =
        uniform_location(working_program, "u_mode", mode_location) &&
        uniform_location(working_program, "u_segment_count", segment_count_location) &&
        uniform_location(working_program, "u_fixed_root_count", fixed_root_count_location) &&
        uniform_location(working_program, "u_frontier_capacity", frontier_capacity_location) &&
        uniform_location(working_program, "u_target_state", target_state_location) &&
        uniform_location(working_program, "u_max_cell_visits", max_cells_location) &&
        uniform_location(working_program, "u_max_segment_cell_tests", max_tests_location) &&
        uniform_location(working_program, "u_journal_capacity", journal_capacity_location) &&
        uniform_location(working_program, "u_history_indexed", history_indexed_location) &&
        uniform_location(working_program, "u_applied_segment_count", applied_segment_count_location) &&
        uniform_location(working_program, "u_seed_journal_count", seed_journal_count_location) &&
        uniform_location(working_program, "u_history_patch_count", history_patch_count_location) &&
        uniform_location(working_program, "u_indexed_mode_base", indexed_mode_base_location) &&
        uniform_location(working_program, "u_indexed_mode_end", indexed_mode_end_location) &&
        uniform_location(working_program, "u_source_page_capacity", source_page_capacity_location) &&
        uniform_location(working_program, "u_base_page_capacity", base_page_capacity_location) &&
        uniform_location(working_program, "u_base_implicit_default_roots", base_implicit_default_roots_location) &&
        uniform_location(working_program, "u_root_override_capacity", root_override_capacity_location) &&
        uniform_location(working_program, "u_journal_root_index_capacity", journal_root_index_capacity_location) &&
        uniform_location(working_program, "u_override_page_capacity", override_page_capacity_location) &&
        uniform_location(working_program, "u_checkpoint_root_override_count", checkpoint_root_count_location) &&
        uniform_location(working_program, "u_checkpoint_root_override_capacity", checkpoint_root_capacity_location) &&
        uniform_location(working_program, "u_checkpoint_override_page_count", checkpoint_page_count_location) &&
        uniform_location(working_program, "u_checkpoint_base_page_capacity", checkpoint_base_page_capacity_location) &&
        uniform_location(working_program, "u_checkpoint_journal_count", checkpoint_journal_count_location) &&
        uniform_location(working_program, "u_parent_enabled", parent_enabled_location) &&
        uniform_location(working_program, "u_parent_root_override_capacity", parent_root_capacity_location) &&
        uniform_location(working_program, "u_parent_root_override_count", parent_root_count_location) &&
        uniform_location(working_program, "u_parent_override_page_count", parent_page_count_location) &&
        uniform_location(working_program, "u_base_root_buffer", base_root_buffer_location) &&
        uniform_location(working_program, "u_base_child_buffer", base_child_buffer_location) &&
        uniform_location(working_program, "u_base_slot_buffer", base_slot_buffer_location) &&
        uniform_location(working_program, "u_checkpoint_cow_buffer", checkpoint_cow_buffer_location) &&
        uniform_location(working_program, "u_parent_cow_buffer", parent_cow_buffer_location);
    if (!uniforms_ready) {
        clear_dispatch_bindings();
        release_work_set(runtime.candidate);
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::DispatchFailed,
                    out_report, ::glGetError());
    }

    ::glUniform1ui(segment_count_location,
                   runtime.ready.applied_segment_count);
    ::glUniform1ui(fixed_root_count_location, 0u);
    ::glUniform1ui(frontier_capacity_location,
                   checkpoint_frontier_capacity);
    ::glUniform1ui(target_state_location, runtime.ready.target_state);
    ::glUniform1ui(max_cells_location, options.max_cell_visits);
    ::glUniform1ui(max_tests_location, options.max_segment_cell_tests);
    ::glUniform1ui(journal_capacity_location,
                   checkpoint_journal_capacity);
    ::glUniform1ui(history_indexed_location, 0u);
    ::glUniform1ui(applied_segment_count_location,
                   runtime.ready.applied_segment_count);
    ::glUniform1ui(seed_journal_count_location, 0u);
    ::glUniform1ui(history_patch_count_location, 0u);
    ::glUniform1ui(indexed_mode_base_location, 0u);
    ::glUniform1ui(indexed_mode_end_location, 0u);
    ::glUniform1ui(source_page_capacity_location, source_page_capacity);
    ::glUniform1ui(base_page_capacity_location, source_page_capacity);
    ::glUniform1ui(base_implicit_default_roots_location,
                   runtime.source.implicit_default_roots ? 1u : 0u);
    ::glUniform1ui(root_override_capacity_location,
                   root_override_capacity);
    ::glUniform1ui(journal_root_index_capacity_location,
                   root_override_capacity);
    ::glUniform1ui(override_page_capacity_location,
                   page_override_capacity);
    ::glUniform1ui(checkpoint_root_count_location,
                   runtime.ready.cow_root_override_count);
    ::glUniform1ui(checkpoint_root_capacity_location,
                   runtime.ready.cow_root_override_capacity);
    ::glUniform1ui(checkpoint_page_count_location,
                   runtime.ready.cow_override_page_count);
    ::glUniform1ui(checkpoint_base_page_capacity_location,
                   ready_has_shared_base ?
                       layers.ready_base_page_capacity : source_page_capacity);
    ::glUniform1ui(checkpoint_journal_count_location,
                   runtime.ready.journal_count);
    ::glUniform1ui(parent_enabled_location,
                   ready_has_shared_base ? 1u : 0u);
    ::glUniform1ui(parent_root_capacity_location,
                   shared_base != nullptr ?
                       shared_base->cow_root_override_capacity : 0u);
    ::glUniform1ui(parent_root_count_location,
                   shared_base != nullptr ?
                       shared_base->cow_root_override_count : 0u);
    ::glUniform1ui(parent_page_count_location,
                   shared_base != nullptr ?
                       shared_base->cow_override_page_count : 0u);
    ::glUniform1i(base_root_buffer_location, 0);
    ::glUniform1i(base_child_buffer_location, 1);
    ::glUniform1i(base_slot_buffer_location, 2);
    ::glUniform1i(checkpoint_cow_buffer_location, 3);
    ::glUniform1ui(::glGetUniformLocation(working_program, "u_parent_archive_block_count"),
        layers.page_cache ? static_cast<uint32_t>(layers.page_cache->archive->blocks.size()) : 0u);
    if (layers.page_cache && !layers.page_cache->prepare_active()) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::ScratchUploadFailed, out_report);
    }
    ::glUniform1i(parent_cow_buffer_location, 4);
    ::glActiveTexture(GL_TEXTURE0);
    ::glBindTexture(GL_TEXTURE_BUFFER, runtime.source.root_tbo);
    ::glActiveTexture(GL_TEXTURE1);
    ::glBindTexture(GL_TEXTURE_BUFFER, runtime.source.child_block_tbo);
    ::glActiveTexture(GL_TEXTURE2);
    ::glBindTexture(GL_TEXTURE_BUFFER, runtime.source.pool_slot_tbo);
    ::glActiveTexture(GL_TEXTURE3);
    ::glBindTexture(GL_TEXTURE_BUFFER, runtime.ready.cow_override_tbo);
    ::glActiveTexture(GL_TEXTURE4);
    ::glBindTexture(GL_TEXTURE_BUFFER,
                    shared_base != nullptr ? shared_base->cow_override_tbo : 0u);
    ::glActiveTexture(GL_TEXTURE0);

    ::glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0u,
                       runtime.candidate.hierarchy.header_ssbo);
    ::glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1u,
                       runtime.candidate.cow_override_ssbo);
    ::glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 8u,
                       runtime.control_ssbo);
    ::glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 9u,
                       runtime.candidate.journal_ssbo);
    ::glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 10u,
                       runtime.candidate.journal_control_ssbo);
    ::glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 13u,
                       runtime.candidate.dispatch_evidence_ssbo);
    // Checkpoint modes do not read or patch segment history. Binding 12 is
    // rebound below for each immutable journal layer, keeping the shader's
    // active SSBO count unchanged.
    ::glBindBuffer(GL_DISPATCH_INDIRECT_BUFFER, runtime.control_ssbo);

    const uint64_t submit_started_us = PaintProfiling::timestamp_us();
    auto* gpu_timer = acquire_working_gpu_timer_query(
        runtime, update_serial, 0u, 31u, checkpoint_source_root_count,
        runtime.ready.applied_segment_count, 0u);
    if (gpu_timer != nullptr) {
        gpu_timer->checkpoint = true;
        ::glQueryCounter(gpu_timer->ids[0], GL_TIMESTAMP);
        ::glQueryCounter(gpu_timer->ids[1], GL_TIMESTAMP);
    }
    ::glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7u,
                       runtime.frontier_a_ssbo);
    ::glUniform1ui(mode_location, 6u);
    // Parent and child root lists may overlap heavily, so their conservative
    // source sum can exceed one-dimensional dispatch limits even when the
    // deduplicated destination fits. Chunk the indexed root union without
    // imposing a new fixed capacity on checkpoint flattening.
    const uint64_t root_records_per_dispatch =
        static_cast<uint64_t>(max_group_count) *
        kGpuPaintPersistentHierarchyWorkingWorkgroupSize;
    uint64_t root_base = 0u;
    while (root_base < checkpoint_source_root_count) {
        const uint64_t root_batch = std::min<uint64_t>(
            checkpoint_source_root_count - root_base,
            root_records_per_dispatch);
        const GLuint root_groups = static_cast<GLuint>(
            (root_batch +
             kGpuPaintPersistentHierarchyWorkingWorkgroupSize - 1u) /
            kGpuPaintPersistentHierarchyWorkingWorkgroupSize);
        ::glUniform1ui(indexed_mode_base_location,
                       static_cast<GLuint>(root_base));
        ::glUniform1ui(indexed_mode_end_location,
                       static_cast<GLuint>(root_base + root_batch));
        ::glDispatchCompute(root_groups, 1u, 1u);
        root_base += root_batch;
    }
    if (checkpoint_source_root_count != 0u)
        ::glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    ::glUniform1ui(mode_location, 1u);
    ::glDispatchCompute(1u, 1u, 1u);
    ::glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT |
                      GL_COMMAND_BARRIER_BIT);

    GLuint current = runtime.frontier_a_ssbo;
    GLuint next = runtime.frontier_b_ssbo;
    // The retained host wire may no longer contain the historical segment that
    // created the deepest still-reachable page. Traverse the full ABI depth at
    // checkpoint time; empty indirect levels are cheap, while stopping at the
    // retained wire's max_lod would leave queued descendants unflattened.
    constexpr uint32_t kCheckpointHierarchyDepth = 31u;
    for (uint32_t depth = 1u;
         depth <= kCheckpointHierarchyDepth; ++depth) {
        ::glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6u, current);
        ::glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7u, next);
        ::glUniform1ui(mode_location, 7u);
        ::glDispatchComputeIndirect(
            static_cast<GLintptr>(offsetof(
                GpuPaintPersistentHierarchyWorkingControlGpuRecord,
                indirect_args)));
        ::glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        ::glUniform1ui(mode_location, 1u);
        ::glDispatchCompute(1u, 1u, 1u);
        ::glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT |
                          GL_COMMAND_BARRIER_BIT);
        std::swap(current, next);
    }

    ::glUniform1ui(mode_location, 8u);
    // Legacy checkpoints rebuild one cumulative flat journal. A streaming
    // checkpoint has already sealed both verified source tails into host-owned
    // Store blocks, so dispatching them again would recreate the unbounded GPU
    // history that this transaction boundary is designed to retire.
    if (!streaming_checkpoint && shared_base != nullptr &&
        shared_base->journal_count != 0u) {
        ::glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 12u,
                           shared_base->journal_ssbo);
        ::glUniform1ui(checkpoint_journal_count_location,
                       shared_base->journal_count);
        const GLuint base_journal_groups =
            (shared_base->journal_count +
             kGpuPaintPersistentHierarchyWorkingWorkgroupSize - 1u) /
            kGpuPaintPersistentHierarchyWorkingWorkgroupSize;
        ::glDispatchCompute(base_journal_groups, 1u, 1u);
        ::glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    }
    if (!streaming_checkpoint && runtime.ready.journal_count != 0u) {
        ::glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 12u,
                           runtime.ready.journal_ssbo);
        ::glUniform1ui(checkpoint_journal_count_location,
                       runtime.ready.journal_count);
        const GLuint ready_journal_groups =
            (runtime.ready.journal_count +
             kGpuPaintPersistentHierarchyWorkingWorkgroupSize - 1u) /
            kGpuPaintPersistentHierarchyWorkingWorkgroupSize;
        ::glDispatchCompute(ready_journal_groups, 1u, 1u);
        ::glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    }

    if (gpu_timer != nullptr)
        ::glQueryCounter(gpu_timer->ids[2], GL_TIMESTAMP);
    ::glUniform1ui(mode_location, 2u);
    ::glDispatchCompute(1u, 1u, 1u);
    ::glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT |
                      GL_COMMAND_BARRIER_BIT);
    ::glUniform1ui(mode_location, 3u);
    ::glDispatchComputeIndirect(
        static_cast<GLintptr>(offsetof(
            GpuPaintPersistentHierarchyWorkingControlGpuRecord,
            indirect_args)));
    ::glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    ::glUniform1ui(mode_location, 4u);
    ::glDispatchCompute(1u, 1u, 1u);
    ::glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT |
                      GL_TEXTURE_FETCH_BARRIER_BIT |
                      GL_BUFFER_UPDATE_BARRIER_BIT);
    if (gpu_timer != nullptr)
        ::glQueryCounter(gpu_timer->ids[3], GL_TIMESTAMP);
    const GLenum dispatch_error = ::glGetError();
    clear_dispatch_bindings();
    if (dispatch_error != GL_NO_ERROR) {
        release_work_set(runtime.candidate);
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::DispatchFailed,
                    out_report, dispatch_error);
    }

    if (!queue_completion_receipt(runtime, runtime.candidate, update_serial)) {
        release_work_set(runtime.candidate);
        release_scratch_buffers(runtime);
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::ScratchUploadFailed,
                    out_report, ::glGetError());
    }
    if (gpu_timer) {
        gpu_timer->completion_receipt_serial = runtime.candidate.completion_receipt_serial;
        ::glQueryCounter(gpu_timer->ids[4], GL_TIMESTAMP);
    }
    runtime.candidate.completion_fence =
        ::glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0u);
    if (runtime.candidate.completion_fence) {
        flush_working_submission(runtime.candidate.submission_timing,
            gpu_timer ? gpu_timer->submitted_at_us : PaintProfiling::timestamp_us());
        runtime.candidate.submission_timing.receipt_serial = runtime.candidate.completion_receipt_serial;
        runtime.candidate.submission_timing.adaptive_batch_token = gpu_timer ? gpu_timer->adaptive_batch_token : 0u;
    }
    const GLenum fence_error = ::glGetError();
    if (runtime.candidate.completion_fence == nullptr ||
        fence_error != GL_NO_ERROR) {
        release_work_set(runtime.candidate);
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::FenceFailed,
                    out_report, fence_error);
    }
    report.cpu_gl_command_submit_us =
        PaintProfiling::timestamp_us() - submit_started_us;
    report.root_count = runtime.source.root_count;
    report.page_capacity = page_capacity;
    report.cow_root_override_capacity = root_override_capacity;
    report.cow_override_page_capacity = page_override_capacity;
    report.cow_override_bytes = runtime.candidate.cow_override_bytes;
    report.cow_checkpoint_source_page_count = physical_source_page_count;
    report.applied_segment_count = runtime.ready.applied_segment_count;
    report.slice_base_segment_count = runtime.ready.applied_segment_count;
    report.continuation_pending =
        runtime.ready.applied_segment_count < wire.segments.size();

    runtime.candidate.hierarchy.working_revision = update_serial;
    runtime.candidate.hierarchy.logical_hash = 0u;
    runtime.candidate.hierarchy.wire_hash = 0u;
    runtime.candidate.hierarchy.publication_dispatched = true;
    runtime.candidate.hierarchy.publication_verified = false;
    runtime.candidate.update_serial = update_serial;
    runtime.candidate.journal_count = 0u;
    runtime.candidate.journal_coalesced_update_count = streaming_checkpoint ?
        0u : runtime.ready.journal_coalesced_update_count;
    runtime.candidate.target_state = runtime.ready.target_state;
    runtime.candidate.applied_segment_count =
        runtime.ready.applied_segment_count;
    runtime.candidate.requested_segment_count =
        static_cast<uint32_t>(wire.segments.size());
    runtime.candidate.slice_base_segment_count =
        runtime.ready.applied_segment_count;
    runtime.candidate.continuation_pending = report.continuation_pending;
    runtime.candidate.applied_wire_prefix_hash =
        runtime.ready.applied_wire_prefix_hash;
    runtime.candidate.wire_base_segment_count =
        runtime.ready.wire_base_segment_count;
    runtime.candidate.seed_update_serial = runtime.ready.update_serial;
    runtime.candidate.seeded_from_ready = true;
    runtime.candidate.resumed_inactive_ready = false;
    runtime.candidate.cloned_ready_seed = false;
    runtime.candidate.adaptive_batch_token = 0u;
    runtime.candidate.cow_checkpoint_candidate = true;
    runtime.candidate.journal_shrink_checkpoint_candidate =
        runtime.journal_shrink_checkpoint_required || streaming_checkpoint;
    runtime.candidate.journal_streaming_checkpoint_candidate =
        streaming_checkpoint;
    runtime.candidate.journal_streamed_record_count = streamed_record_count;
    runtime.candidate.journal_streamed_block_count = streamed_block_count;
    runtime.candidate.journal_streamed_host_bytes = streamed_host_bytes;
    runtime.candidate.incremental_validation_dispatched = false;
    runtime.candidate.work_continuation_pending = false;
    runtime.candidate.continuation_frontier_count = 0u;
    runtime.candidate.continuation_fixed_root_count = 0u;
    runtime.candidate.continuation_max_lod = 0u;
    runtime.candidate.continuation_history_mode = 0u;
    runtime.candidate.checkpoint_admission_reason =
        runtime.checkpoint_admission_reason;
    runtime.candidate.cow_checkpoint_source_page_count =
        physical_source_page_count;
    runtime.candidate.dispatch_pending = true;
    runtime.candidate.publication_verified = false;
    report.seeded_from_ready = true;
    report.seed_update_serial = runtime.ready.update_serial;
    report.status = GpuPaintPersistentHierarchyWorkingRuntimeStatus::Success;
    populate_working_evidence_report(report, runtime.candidate);
    out_report = report;
    return report.status;
}


// Final process-record replay receipt
// Original source line: 12665
GpuPaintPersistentHierarchyWorkingRuntimeStatus
gpu_paint_persistent_hierarchy_working_readback_latest_journal(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    GpuPaintPersistentHierarchyWorkingJournalReadback& out_readback,
    GpuPaintPersistentHierarchyWorkingRuntimeReport& out_report)
{
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    LayeredWorkingState* layers = find_layered_state(runtime);
    const bool ready_has_shared_base = layers != nullptr &&
        layers->shared_base_valid && layers->ready_uses_shared_base &&
        layers->ready_generation == layers->generation;
    const GpuPaintPersistentHierarchyWorkingGlSet* shared_base =
        ready_has_shared_base ? &layers->shared_base : nullptr;
    populate_wire_compaction_report(runtime, report);
    const uint32_t page_capacity = runtime.ready.hierarchy.page_capacity;
    populate_working_evidence_report(report, runtime.ready);
    report.journal_selected_capacity = runtime.ready.journal_capacity;
    report.journal_capacity_growth_floor =
        runtime.journal_capacity_growth_floor;
    report.root_count = runtime.ready.hierarchy.root_count;
    report.page_capacity = page_capacity;
    report.allocation_count = runtime.ready.hierarchy.allocation_count;
    report.cow_root_override_count = runtime.ready.cow_root_override_count;
    report.cow_root_override_capacity = runtime.ready.cow_root_override_capacity;
    report.cow_override_page_count = runtime.ready.cow_override_page_count;
    report.cow_override_page_capacity = runtime.ready.cow_override_page_capacity;
    report.cow_override_bytes = runtime.ready.cow_override_bytes;
    report.cow_checkpoint_count = runtime.cow_checkpoint_count;
    report.cow_checkpoint_source_page_count =
        runtime.ready.cow_checkpoint_source_page_count;
    report.cow_checkpoint_no_progress =
        runtime.cow_checkpoint_no_progress;
    report.requested_segment_count =
        runtime.ready.requested_segment_count;
    report.applied_segment_count = runtime.ready.applied_segment_count;
    report.slice_base_segment_count =
        runtime.ready.slice_base_segment_count;
    report.continuation_pending = runtime.ready.continuation_pending;
    if (!bind_owner(runtime)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::WrongThread,
                    out_report);
    }
    if (report_private_next_node_budget_failure(runtime, report)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
                    out_report);
    }
    if (!source_tuple_matches(runtime) || !runtime.ready.publication_verified ||
        !ready_page_layout_is_valid(runtime, layers) ||
        runtime.ready.continuation_pending ||
        runtime.latest_requested_update_serial == 0u ||
        runtime.ready.update_serial != runtime.latest_requested_update_serial ||
        runtime.ready.requested_segment_count == 0u ||
        runtime.ready.applied_segment_count !=
            runtime.ready.requested_segment_count ||
        runtime.ready.wire_base_segment_count !=
            runtime.wire_base_segment_count ||
        runtime.ready.journal_ssbo == 0u ||
        runtime.ready.journal_control_ssbo == 0u ||
        runtime.ready.journal_capacity == 0u) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::NoCandidate,
                    out_report);
    }

    if (layers && layers->checkpoint_readback) {
        report.continuation_pending = true;
        report.status = GpuPaintPersistentHierarchyWorkingRuntimeStatus::Pending;
        out_report = report;
        return report.status;
    }

    // A previous frame may already have sealed the GL tail into the immutable
    // Store and submitted the last private-next task. In that state, touching
    // either journal SSBO again would turn a nominally non-blocking poll into a
    // repeated GL readback. Poll only the CPU-owned receipt here. The immutable
    // Store tuple below is sufficient to reconstruct the typed commit envelope;
    // GL is revisited only if the worker failed and the zero-copy Store fallback
    // must validate/canonicalize the complete transaction.
    if (layers != nullptr &&
        layers->private_next_store_finalize_requested &&
        layers->private_next_store_worker != nullptr) {
        uint64_t worker_elapsed_us = 0u;
        const PrivateNextStoreWorker::FinalizePoll finalize_poll =
            layers->private_next_store_worker->poll_finalize(
                worker_elapsed_us);
        if (finalize_poll == PrivateNextStoreWorker::FinalizePoll::Pending) {
            report.status =
                GpuPaintPersistentHierarchyWorkingRuntimeStatus::Pending;
            report.update_serial = runtime.ready.update_serial;
            report.journal_store_record_count =
                layers->ready_journal_blocks.record_count();
            report.journal_store_host_bytes =
                layers->ready_journal_blocks.host_bytes();
            report.journal_streaming_active =
                layers->journal_store_streaming_active;
            out_report = report;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_private_next_store"
                    << " stroke_id=" << runtime.stroke_id
                    << " result=finalize_pending"
                    << " update_serial=" << runtime.ready.update_serial
                    << " tail_record_count="
                    << layers->private_next_store_tail_record_count
                    << " poll_path=cpu_receipt_only"
                    << " repeated_gl_readback=0"
                    << " ui_yielding=1 background=1";
            });
            return report.status;
        }

        const bool sealed_store_valid =
            layers->journal_store.transaction_state() ==
                GpuPaintPersistentHierarchyJournalTransactionState::Sealed &&
            layers->journal_store.snapshot_is_valid(
                layers->ready_journal_blocks) &&
            layers->journal_transaction.id != 0u &&
            layers->journal_transaction.generation != 0u &&
            layers->ready_journal_blocks.block_count() <=
                std::numeric_limits<uint32_t>::max();
        const uint64_t raw_record_count =
            layers->ready_journal_blocks.record_count();
        const uint64_t record_stride =
            sizeof(GpuPaintPersistentHierarchyJournalGpuRecord);
        const bool payload_size_valid = raw_record_count <=
                std::numeric_limits<uint64_t>::max() / record_stride &&
            layers->ready_journal_blocks.host_bytes() ==
                raw_record_count * record_stride;

        GpuPaintPersistentHierarchyWorkingJournalReadback candidate;
        candidate.stroke_id = runtime.stroke_id;
        candidate.mesh_revision = runtime.mesh_revision;
        candidate.domain_revision = runtime.domain_revision;
        candidate.base_commit_revision = runtime.base_commit_revision;
        candidate.update_serial = runtime.ready.update_serial;
        candidate.authoritative_store_transaction = sealed_store_valid &&
            payload_size_valid;
        candidate.streaming_store_transaction =
            layers->journal_store_streaming_active;
        candidate.store_transaction_id = layers->journal_transaction.id;
        candidate.store_transaction_generation =
            layers->journal_transaction.generation;
        candidate.store_block_count = sealed_store_valid ?
            static_cast<uint32_t>(
                layers->ready_journal_blocks.block_count()) : 0u;
        candidate.store_raw_record_count = raw_record_count;

        const bool receipt_available =
            finalize_poll == PrivateNextStoreWorker::FinalizePoll::Ready &&
            candidate.authoritative_store_transaction &&
            layers->private_next_store_worker->receipt(
                candidate.private_next_store_transaction_hash,
                candidate.private_next_store_applied_record_count,
                candidate.private_next_store_applied_delta_count,
                candidate.private_next_store_tail_record_count,
                candidate.private_next_store_touched_root_count,
                candidate.private_next_store_physical_touched_root_count);
        // A READY worker receipt is publishable only when it covers the exact
        // immutable journal Store transaction. Keep this at the prepublish
        // boundary: commit_journal_transaction() repeats the invariant after
        // CAS, but discovering a lost block there would already be too late.
        const bool receipt_ready = receipt_available &&
            candidate.private_next_store_applied_record_count ==
                candidate.store_raw_record_count &&
            candidate.private_next_store_tail_record_count <=
                candidate.private_next_store_applied_record_count;
        candidate.private_next_store_ready = receipt_ready;
        if (receipt_ready) {
            report.status =
                GpuPaintPersistentHierarchyWorkingRuntimeStatus::Success;
            report.update_serial = runtime.ready.update_serial;
            report.journal_count = 0u;
            report.journal_coalesced_update_count =
                runtime.ready.journal_coalesced_update_count;
            report.journal_streaming_active =
                layers->journal_store_streaming_active;
            report.journal_store_record_count = raw_record_count;
            report.journal_store_host_bytes =
                layers->ready_journal_blocks.host_bytes();
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_private_next_store"
                    << " stroke_id=" << runtime.stroke_id
                    << " result=finalized"
                    << " update_serial=" << runtime.ready.update_serial
                    << " applied_record_count="
                    << candidate.private_next_store_applied_record_count
                    << " applied_delta_count="
                    << candidate.private_next_store_applied_delta_count
                    << " tail_record_count="
                    << candidate.private_next_store_tail_record_count
                    << " touched_root_count="
                    << candidate.private_next_store_touched_root_count
                    << " physical_touched_root_count="
                    << candidate
                           .private_next_store_physical_touched_root_count
                    << " transaction_hash="
                    << candidate.private_next_store_transaction_hash
                    << " worker_elapsed_us=" << worker_elapsed_us
                    << " poll_path=cpu_receipt_only"
                    << " repeated_gl_readback=0 full_chain_revisit=0";
            });
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_persistent_hierarchy_journal_block_store"
                    << " stroke_id=" << runtime.stroke_id
                    << " result=transaction_sealed"
                    << " transaction_id="
                    << layers->journal_transaction.id
                    << " final_update_serial="
                    << runtime.ready.update_serial
                    << " block_count="
                    << layers->ready_journal_blocks.block_count()
                    << " raw_record_count=" << raw_record_count
                    << " canonical_readback_record_count=0"
                    << " store_host_bytes="
                    << layers->ready_journal_blocks.host_bytes()
                    << " payload_consumption=private_next_tail_only"
                    << " store_raw_materialization_bytes=0"
                    << " private_next_store_ready=1"
                    << " private_next_store_tail_record_count="
                    << candidate.private_next_store_tail_record_count
                    << " transaction_receipt=sealed"
                    << " streaming_active="
                    << (layers->journal_store_streaming_active ? 1 : 0)
                    << " legacy_flat_compatibility="
                    << (layers->journal_store_streaming_active ? 0 : 1);
            });
            out_readback = std::move(candidate);
            out_report = report;
            return report.status;
        }

        if (report_private_next_node_budget_failure(runtime, report)) {
            out_report = report;
            return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
                        out_report);
        }
        if (reject_consumed_journal_fallback(runtime, report)) {
            out_report = report;
            return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected, out_report);
        }
        // Failure is recoverable because the sealed immutable Store still owns
        // every prefix and tail block. Retire the failed worker, then continue
        // through the existing zero-copy full-transaction validator below.
        layers->private_next_store_worker.reset();
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_private_next_store"
                << " stroke_id=" << runtime.stroke_id
                << " result=finalize_rejected"
                << " update_serial=" << runtime.ready.update_serial
                << " worker_elapsed_us=" << worker_elapsed_us
                << " poll_path=cpu_receipt_only"
                << " fallback=full_block_transaction";
        });
    }

    GpuPaintPersistentHierarchyJournalControlGpuRecord control;
    GpuPaintPersistentHierarchyJournalControlGpuRecord base_control;
    if (!read_buffer(runtime.ready.journal_control_ssbo,
                     sizeof(control), &control) ||
        (shared_base != nullptr &&
         !read_buffer(shared_base->journal_control_ssbo,
                      sizeof(base_control), &base_control))) {
        const GLenum error = ::glGetError();
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::JournalReadbackFailed,
                    out_report, error);
    }
    const uint64_t layered_journal_count =
        static_cast<uint64_t>(control.count) +
        (shared_base != nullptr ? base_control.count : 0u);
    if (layered_journal_count > std::numeric_limits<uint32_t>::max()) {
        out_report = report;
        return fail(
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::PublicationRejected,
            out_report);
    }
    report.update_serial = runtime.ready.update_serial;
    report.journal_count = static_cast<uint32_t>(layered_journal_count);
    report.journal_overflow = control.overflow;
    report.journal_coalesced_update_count = control.coalesced_update_count +
        (shared_base != nullptr ? base_control.coalesced_update_count : 0u);
    if (control.capacity != runtime.ready.journal_capacity ||
        control.count != runtime.ready.journal_count ||
        control.count > control.capacity || control.overflow != 0u ||
        (shared_base != nullptr &&
         (base_control.capacity != shared_base->journal_capacity ||
          base_control.count != shared_base->journal_count ||
          base_control.count > base_control.capacity ||
          base_control.overflow != 0u))) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::PublicationRejected,
                    out_report);
    }

    GpuPaintPersistentHierarchyWorkingJournalReadback candidate;
    candidate.stroke_id = runtime.stroke_id;
    candidate.mesh_revision = runtime.mesh_revision;
    candidate.domain_revision = runtime.domain_revision;
    candidate.base_commit_revision = runtime.base_commit_revision;
    candidate.update_serial = runtime.ready.update_serial;
    GpuPaintHostJournalRecords base_records;
    GpuPaintHostJournalRecords delta_records(
        control.count);
    if (shared_base != nullptr)
        base_records.resize(base_control.count);
    if ((!base_records.empty() &&
         !read_buffer(shared_base->journal_ssbo,
                      base_records.size() * sizeof(base_records.front()),
                      base_records.data())) ||
        (!delta_records.empty() &&
         !read_buffer(runtime.ready.journal_ssbo,
                      delta_records.size() * sizeof(delta_records.front()),
                      delta_records.data()))) {
        const GLenum error = ::glGetError();
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::JournalReadbackFailed,
                    out_report, error);
    }

    // Final readback keeps the typed compatibility envelope, but Stage 3 folds
    // Store payload blocks directly into logical records below. Appending the
    // active tail is idempotent: the first successful call seals the transaction,
    // and retries visit the same immutable snapshot without duplicating blocks,
    // materializing raw history, or touching GPU state.
    bool store_transaction_ready = false;
    uint64_t raw_store_record_count = 0u;
    if (layers != nullptr && layers->journal_store_enabled) {
        auto store_result =
            GpuPaintPersistentHierarchyJournalStoreResult::Success;
        if (layers->journal_store.transaction_state() ==
            GpuPaintPersistentHierarchyJournalTransactionState::Open) {
            GpuPaintPersistentHierarchyJournalBlockSnapshot final_snapshot;
            if (!fork_journal_block_snapshot(
                    runtime, *layers, layers->ready_journal_blocks,
                    final_snapshot, "fork_final_streaming_prefix")) {
                store_result =
                    GpuPaintPersistentHierarchyJournalStoreResult::
                        InvalidSnapshot;
            }
            if (store_result ==
                    GpuPaintPersistentHierarchyJournalStoreResult::Success &&
                !base_records.empty())
                store_result = append_streaming_journal_block(
                    *layers, final_snapshot, base_records,
                    shared_base->update_serial);
            if (store_result ==
                GpuPaintPersistentHierarchyJournalStoreResult::Success) {
                if (!delta_records.empty()) {
                    store_result = append_streaming_journal_block(
                        *layers, final_snapshot, delta_records,
                        runtime.ready.update_serial);
                } else if (base_records.empty()) {
                    store_result = append_streaming_journal_block(
                        *layers, final_snapshot,
                        GpuPaintHostJournalRecords {},
                        runtime.ready.update_serial);
                }
            }
            if (store_result ==
                GpuPaintPersistentHierarchyJournalStoreResult::Success) {
                const auto release_result =
                    layers->journal_store.release_snapshot(
                        layers->ready_journal_blocks,
                        runtime.publication_serial + 1u);
                if (release_result !=
                    GpuPaintPersistentHierarchyJournalStoreResult::Success)
                    store_result = release_result;
                else
                    layers->ready_journal_blocks =
                        std::move(final_snapshot);
            }
            if (store_result ==
                GpuPaintPersistentHierarchyJournalStoreResult::Success)
                store_result = layers->journal_store.seal_transaction(
                    layers->ready_journal_blocks,
                    runtime.ready.update_serial);
            if (store_result !=
                    GpuPaintPersistentHierarchyJournalStoreResult::Success &&
                final_snapshot.valid()) {
                layers->journal_store.release_snapshot(
                    final_snapshot, runtime.publication_serial);
            }
        }

        if (store_result ==
                GpuPaintPersistentHierarchyJournalStoreResult::Success &&
            layers->journal_store.transaction_state() ==
                GpuPaintPersistentHierarchyJournalTransactionState::Sealed &&
            layers->journal_store.snapshot_is_valid(
                layers->ready_journal_blocks)) {
            raw_store_record_count =
                layers->ready_journal_blocks.record_count();
            const uint64_t record_stride =
                sizeof(GpuPaintPersistentHierarchyJournalGpuRecord);
            const bool payload_size_valid =
                raw_store_record_count <=
                    std::numeric_limits<uint64_t>::max() / record_stride &&
                layers->ready_journal_blocks.host_bytes() ==
                    raw_store_record_count * record_stride;
            if (!payload_size_valid) {
                store_result =
                    GpuPaintPersistentHierarchyJournalStoreResult::
                        ArithmeticOverflow;
            } else {
                // Do not copy the immutable Store chain into one raw vector.
                // The coalescer below visits each payload block in place and
                // retains only first-before/latest-after per logical key.
                store_transaction_ready = true;
                candidate.authoritative_store_transaction = true;
                candidate.streaming_store_transaction =
                    layers->journal_store_streaming_active;
                candidate.store_transaction_id =
                    layers->journal_transaction.id;
                candidate.store_transaction_generation =
                    layers->journal_transaction.generation;
                candidate.store_block_count =
                    static_cast<uint32_t>(
                        layers->ready_journal_blocks.block_count());
                candidate.store_raw_record_count = raw_store_record_count;
            }
        } else if (store_result ==
                   GpuPaintPersistentHierarchyJournalStoreResult::Success) {
            store_result =
                GpuPaintPersistentHierarchyJournalStoreResult::
                    InvalidSnapshot;
        }

        if (!store_transaction_ready) {
            const bool history_is_store_only =
                layers->journal_store_streaming_active;
            disable_journal_block_store(
                *layers, runtime.stroke_id, "prepare_final_transaction",
                store_result);
            if (history_is_store_only) {
                out_report = report;
                return fail(
                    GpuPaintPersistentHierarchyWorkingRuntimeStatus::
                        JournalReadbackFailed,
                    out_report);
            }
            candidate.records.clear();
        }
    }

    bool private_next_store_ready = false;
    bool private_next_store_pending = false;
    uint64_t private_next_worker_wait_us = 0u;
    if (store_transaction_ready && layers != nullptr &&
        layers->private_next_store_worker != nullptr) {
        // The final GL tails have already been copied into the immutable block
        // Store above. Move their temporary readback allocations to the ordered
        // worker before releasing them; no extra whole-tail copy is introduced.
        const uint64_t tail_record_count =
            static_cast<uint64_t>(base_records.size()) +
            static_cast<uint64_t>(delta_records.size());
        std::vector<PrivateNextStoreInputBlock> final_blocks;
        final_blocks.reserve((base_records.empty() ? 0u : 1u) +
                             (delta_records.empty() ? 0u : 1u));
        if (!layers->private_next_store_finalize_requested &&
            !base_records.empty()) {
            PrivateNextStoreInputBlock block;
            block.update_serial = shared_base->update_serial;
            block.records = std::move(base_records);
            final_blocks.emplace_back(std::move(block));
        }
        if (!layers->private_next_store_finalize_requested &&
            !delta_records.empty()) {
            PrivateNextStoreInputBlock block;
            block.update_serial = runtime.ready.update_serial;
            block.records = std::move(delta_records);
            final_blocks.emplace_back(std::move(block));
        }
        if (!layers->private_next_store_finalize_requested) {
            layers->private_next_store_tail_record_count = tail_record_count;
            layers->private_next_store_finalize_requested =
                layers->private_next_store_worker->request_finalize(
                    std::move(final_blocks), tail_record_count,
                    runtime.ready.wire_base_segment_count +
                        runtime.ready.applied_segment_count,
                    canonical_rebase_context(runtime));
        }
        const PrivateNextStoreWorker::FinalizePoll finalize_poll =
            layers->private_next_store_finalize_requested ?
                layers->private_next_store_worker->poll_finalize(
                    private_next_worker_wait_us) :
                PrivateNextStoreWorker::FinalizePoll::Failed;
        private_next_store_pending = finalize_poll ==
            PrivateNextStoreWorker::FinalizePoll::Pending;
        const bool private_next_store_receipt_available = finalize_poll ==
                PrivateNextStoreWorker::FinalizePoll::Ready &&
            layers->private_next_store_worker->receipt(
                candidate.private_next_store_transaction_hash,
                candidate.private_next_store_applied_record_count,
                candidate.private_next_store_applied_delta_count,
                candidate.private_next_store_tail_record_count,
                candidate.private_next_store_touched_root_count,
                candidate.private_next_store_physical_touched_root_count);
        // Do not expose an incomplete private snapshot as an optimization
        // candidate. The sealed block Store remains available for the exact
        // fallback replay when this receipt does not cover every raw record.
        private_next_store_ready = private_next_store_receipt_available &&
            candidate.private_next_store_applied_record_count ==
                candidate.store_raw_record_count &&
            candidate.private_next_store_tail_record_count <=
                candidate.private_next_store_applied_record_count;
        candidate.private_next_store_ready = private_next_store_ready;
        if (!private_next_store_ready && !private_next_store_pending) {
            if (report_private_next_node_budget_failure(runtime, report)) {
                out_report = report;
                return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected,
                            out_report);
            }
            if (reject_consumed_journal_fallback(runtime, report)) {
                out_report = report;
                return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected, out_report);
            }
            layers->private_next_store_worker.reset();
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_private_next_store"
                    << " stroke_id=" << runtime.stroke_id
                    << " result=finalize_rejected"
                    << " update_serial=" << runtime.ready.update_serial
                    << " worker_wait_us=" << private_next_worker_wait_us
                    << " fallback=full_block_transaction";
            });
        }
    }
    if (private_next_store_pending) {
        // GL readback and immutable Store sealing are already complete. Return
        // to the render loop while the CPU worker applies the tail and builds
        // the private next hierarchy; the next frame polls without waiting.
        report.status =
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::Pending;
        report.journal_store_record_count = raw_store_record_count;
        report.journal_store_host_bytes =
            layers->ready_journal_blocks.host_bytes();
        out_report = report;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_private_next_store"
                << " stroke_id=" << runtime.stroke_id
                << " result=finalize_pending"
                << " update_serial=" << runtime.ready.update_serial
                << " tail_record_count="
                << layers->private_next_store_tail_record_count
                << " ui_yielding=1 background=1";
        });
        return report.status;
    }

    if (store_transaction_ready) {
        // Store payload now owns every GL tail. On private-next success the
        // worker also consumed those temporary vectors; otherwise Stage-3 folds
        // the complete immutable chain below. In neither case is a second raw
        // whole-stroke vector retained at the LeftUp peak.
        GpuPaintHostJournalRecords().swap(
            base_records);
        GpuPaintHostJournalRecords().swap(
            delta_records);
    }

    if (!private_next_store_ready) {
    if (reject_consumed_journal_fallback(runtime, report)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::AdmissionRejected, out_report);
    }
    std::unordered_map<JournalLogicalKey, uint32_t, JournalLogicalKeyHash>
        record_index;
    const uint64_t raw_input_count = store_transaction_ready ?
        raw_store_record_count : layered_journal_count;
    const uint64_t reserve_hint_u64 = std::min<uint64_t>(
        raw_input_count, std::numeric_limits<uint32_t>::max());
    GpuPaintHostJournalRecords canonical_records;
    try {
        // Reserving once preserves O(1) expected insertion while never making
        // a second raw-history allocation. If a future transaction contains
        // more than UINT32_MAX raw records, duplicate logical keys may still
        // fold successfully; only the canonical ABI output is uint32-bounded.
        record_index.reserve(static_cast<size_t>(reserve_hint_u64));
        canonical_records.reserve(static_cast<size_t>(reserve_hint_u64));
    } catch (const std::bad_alloc&) {
        out_report = report;
        return fail(
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::
                JournalReadbackFailed,
            out_report);
    } catch (const std::length_error&) {
        out_report = report;
        return fail(
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::
                PublicationRejected,
            out_report);
    }

    JournalLogicalCoalesceContext coalesce_context;
    coalesce_context.record_index = &record_index;
    coalesce_context.records = &canonical_records;
    auto store_visit_result =
        GpuPaintPersistentHierarchyJournalStoreResult::Success;
    try {
        if (store_transaction_ready) {
            // Chronological Store visitation performs first-before/latest-after
            // folding in one pass. Only the tiny checkpoint-handle chain is
            // materialized inside the Store; immutable record bytes stay put.
            store_visit_result = layers->journal_store.visit_snapshot_payload(
                layers->ready_journal_blocks,
                sizeof(GpuPaintPersistentHierarchyJournalGpuRecord),
                &visit_logical_journal_block, &coalesce_context);
        } else {
            coalesce_context.chain_valid = append_logical_journal_records(
                base_records.data(), base_records.size(), coalesce_context) &&
                append_logical_journal_records(
                    delta_records.data(), delta_records.size(),
                    coalesce_context);
        }
    } catch (const std::bad_alloc&) {
        out_report = report;
        return fail(
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::
                JournalReadbackFailed,
            out_report);
    } catch (const std::length_error&) {
        out_report = report;
        return fail(
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::
                PublicationRejected,
            out_report);
    }
    const bool chain_valid = coalesce_context.chain_valid &&
        store_visit_result ==
            GpuPaintPersistentHierarchyJournalStoreResult::Success;
    if (!chain_valid) {
        if (store_transaction_ready) {
            disable_journal_block_store(
                *layers, runtime.stroke_id, "stream_final_transaction",
                store_visit_result ==
                        GpuPaintPersistentHierarchyJournalStoreResult::Success ?
                    GpuPaintPersistentHierarchyJournalStoreResult::
                        ConsumerRejected :
                    store_visit_result);
        }
        out_report = report;
        return fail(
            GpuPaintPersistentHierarchyWorkingRuntimeStatus::
                PublicationRejected,
            out_report);
    }
    candidate.records = std::move(canonical_records);
    for (uint32_t index = 0u; index < candidate.records.size(); ++index)
        candidate.records[index].append_ordinal = index;
    report.journal_count = static_cast<uint32_t>(candidate.records.size());
    } else {
        // The background transaction has already canonicalized and applied all
        // prefix blocks plus the bounded active tail. Re-visiting the immutable
        // chain here would recreate the exact O(stroke length) LeftUp work this
        // stage removes, so the compatibility record vector remains empty.
        candidate.records.clear();
        report.journal_count = 0u;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_private_next_store"
                << " stroke_id=" << runtime.stroke_id
                << " result=finalized"
                << " update_serial=" << runtime.ready.update_serial
                << " applied_record_count="
                << candidate.private_next_store_applied_record_count
                << " applied_delta_count="
                << candidate.private_next_store_applied_delta_count
                << " tail_record_count="
                << candidate.private_next_store_tail_record_count
                << " touched_root_count="
                << candidate.private_next_store_touched_root_count
                << " physical_touched_root_count="
                << candidate.private_next_store_physical_touched_root_count
                << " transaction_hash="
                << candidate.private_next_store_transaction_hash
                << " worker_wait_us=" << private_next_worker_wait_us
                << " full_chain_revisit=0";
        });
    }
    report.journal_streaming_active = layers != nullptr &&
        layers->journal_store_streaming_active;
    report.journal_store_record_count = raw_store_record_count;
    report.journal_store_host_bytes =
        store_transaction_ready ? layers->ready_journal_blocks.host_bytes() : 0u;
    // The Store path already includes the current READY tail; the legacy path
    // fed base_records and delta_records through the same coalescer above. Do
    // not merge delta_records again here: doing so would compare a record's
    // final value against its own before-value and falsely reject every
    // non-idempotent final tail.

    for (uint32_t index = 0u; index < candidate.records.size(); ++index) {
        const auto& record = candidate.records[index];
        const uint64_t path = static_cast<uint64_t>(record.path_lo) |
            (static_cast<uint64_t>(record.path_hi) << 32u);
        const uint32_t used_bits = record.level * 2u;
        const bool path_valid = record.level <= 31u &&
            (record.level == 0u ? path == 0u :
             (used_bits == 64u || (path >> used_bits) == 0u));
        const bool before_valid =
            (record.before_kind == 0u &&
             surface_paint_hierarchy_state_code_is_valid(record.before_state) &&
             record.before_slot == kGpuPaintSparseInvalidSlot &&
             record.before_generation == kGpuPaintSparseInvalidGeneration) ||
            (record.before_kind == 1u && record.before_state == 255u &&
             (store_transaction_ready || record.before_slot < page_capacity) &&
             record.before_slot != kGpuPaintSparseInvalidSlot &&
             record.before_generation != kGpuPaintSparseInvalidGeneration);
        const bool after_valid =
            (record.after_kind == 0u &&
             surface_paint_hierarchy_state_code_is_valid(record.after_state) &&
             record.after_slot == kGpuPaintSparseInvalidSlot &&
             record.after_generation == kGpuPaintSparseInvalidGeneration) ||
            (record.after_kind == 1u && record.after_state == 255u &&
             (store_transaction_ready || record.after_slot < page_capacity) &&
             record.after_slot != kGpuPaintSparseInvalidSlot &&
             record.after_generation != kGpuPaintSparseInvalidGeneration);
        if (!path_valid || !before_valid || !after_valid ||
            record.append_ordinal != index || record.physical_node_kind > 1u ||
            (record.physical_node_kind == 0u &&
             record.physical_node_index != record.facet_id) ||
            (record.physical_node_kind == 1u &&
             (record.physical_expected_generation == kGpuPaintSparseInvalidGeneration ||
              record.physical_observed_generation == kGpuPaintSparseInvalidGeneration ||
              record.physical_expected_generation !=
                  record.physical_observed_generation ||
              (!store_transaction_ready &&
               static_cast<uint64_t>(record.physical_node_index) >=
                   static_cast<uint64_t>(page_capacity) * 4u))) ||
            (record.physical_node_kind == 0u &&
             (record.physical_expected_generation != kGpuPaintSparseInvalidGeneration ||
              record.physical_observed_generation != kGpuPaintSparseInvalidGeneration)) ||
            record.reserved0 != 0u || record.reserved1 != 0u ||
            record.reserved2 != 0u) {
            out_report = report;
            return fail(GpuPaintPersistentHierarchyWorkingRuntimeStatus::PublicationRejected,
                        out_report);
        }
    }

    if (store_transaction_ready) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_journal_block_store"
                << " stroke_id=" << runtime.stroke_id
                << " result=transaction_sealed"
                << " transaction_id="
                << layers->journal_transaction.id
                << " final_update_serial="
                << runtime.ready.update_serial
                << " block_count="
                << layers->ready_journal_blocks.block_count()
                << " raw_record_count=" << raw_store_record_count
                << " canonical_readback_record_count="
                << candidate.records.size()
                << " store_host_bytes="
                << layers->ready_journal_blocks.host_bytes()
                << " payload_consumption="
                << (private_next_store_ready ?
                        "private_next_tail_only" :
                        "zero_copy_block_visit")
                << " store_raw_materialization_bytes=0"
                << " private_next_store_ready="
                << (private_next_store_ready ? 1 : 0)
                << " private_next_store_tail_record_count="
                << candidate.private_next_store_tail_record_count
                << " transaction_receipt=sealed"
                << " streaming_active="
                << (layers->journal_store_streaming_active ? 1 : 0)
                << " legacy_flat_compatibility="
                << (layers->journal_store_streaming_active ? 0 : 1);
        });
    }
    out_readback = std::move(candidate);
    report.status = GpuPaintPersistentHierarchyWorkingRuntimeStatus::Success;
    out_report = report;
    return report.status;
}


// Legacy terminal Page-vs-Journal Store reconciliation
// Original source line: 13685
bool gpu_paint_persistent_hierarchy_working_begin_page_receipt_shadow(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const SurfacePaintSparseStructuralSnapshotReceipt& target_store_receipt,
    const SurfacePaintRevision& target_revision,
    const SurfacePaintSparseStructuralIdentity& target_identity,
    uint32_t root_count,
    SurfacePaintState default_state,
    uint64_t expected_working_update_serial,
    GpuPaintCanonicalPageAuthorityOperation authority_operation,
    std::shared_ptr<GpuPaintCanonicalStoreOwner> shadow_owner)
{
    if (!bind_owner(runtime)) return false;
    LayeredWorkingState* layers = find_layered_state(runtime);
    const bool ta_layers = layers != nullptr;
    const bool ta_page_cache = ta_layers && layers->page_cache != nullptr;
    const bool ta_archive = ta_page_cache &&
        layers->page_cache->archive != nullptr;
    const bool ta_canonical_source = ta_archive &&
        layers->page_cache->archive->canonical_source != nullptr;
    const bool ta_shared_base = ta_layers && layers->shared_base_valid;
    const bool ta_ready_uses_shared_base = ta_layers &&
        layers->ready_uses_shared_base;
    const bool ta_generation_match = ta_layers &&
        layers->ready_generation == layers->generation;
    const bool ta_publication_verified = runtime.ready.publication_verified;
    const bool ta_no_continuation = !runtime.ready.continuation_pending;
    const bool ta_no_root_overrides =
        runtime.ready.cow_root_override_count == 0u;
    const bool ta_no_page_overrides =
        runtime.ready.cow_override_page_count == 0u;
    const bool ta_serial_nonzero = expected_working_update_serial != 0u;
    const bool ta_serial_match = runtime.ready.update_serial ==
        expected_working_update_serial;
    const bool ta_root_count_match =
        runtime.ready.hierarchy.root_count == root_count;
    const bool ta_mesh_revision_match =
        target_revision.mesh_revision == runtime.mesh_revision;
    const bool ta_domain_revision_match =
        target_revision.domain_revision == runtime.domain_revision;
    const bool ta_stroke_match =
        target_revision.stroke_id == runtime.stroke_id;
    const bool ta_base_revision_valid =
        runtime.base_commit_revision != UINT64_MAX;
    const bool ta_commit_revision_next = ta_base_revision_valid &&
        target_revision.commit_revision == runtime.base_commit_revision + 1u;

    // Stable V1 bit assignment for offline log analysis. Dependent predicates
    // deliberately remain separate, so one line shows both the missing owner
    // and every readiness guarantee that could not be established from it.
    uint64_t terminal_archive_failure_mask = 0u;
    const auto record_terminal_failure =
        [&](bool condition, uint32_t bit) {
            if (!condition)
                terminal_archive_failure_mask |= uint64_t{1} << bit;
        };
    record_terminal_failure(ta_layers, 0u);
    record_terminal_failure(ta_page_cache, 1u);
    record_terminal_failure(ta_archive, 2u);
    record_terminal_failure(ta_canonical_source, 3u);
    record_terminal_failure(ta_shared_base, 4u);
    record_terminal_failure(ta_ready_uses_shared_base, 5u);
    record_terminal_failure(ta_generation_match, 6u);
    record_terminal_failure(ta_publication_verified, 7u);
    record_terminal_failure(ta_no_continuation, 8u);
    record_terminal_failure(ta_no_root_overrides, 9u);
    record_terminal_failure(ta_no_page_overrides, 10u);
    record_terminal_failure(ta_serial_nonzero, 11u);
    record_terminal_failure(ta_serial_match, 12u);
    record_terminal_failure(ta_root_count_match, 13u);
    record_terminal_failure(ta_mesh_revision_match, 14u);
    record_terminal_failure(ta_domain_revision_match, 15u);
    record_terminal_failure(ta_stroke_match, 16u);
    record_terminal_failure(ta_base_revision_valid, 17u);
    record_terminal_failure(ta_commit_revision_next, 18u);
    const bool terminal_archive_ready = terminal_archive_failure_mask == 0u;
    const bool target_receipt_valid = target_store_receipt.valid();
    const bool target_receipt_identity_match = target_receipt_valid &&
        target_store_receipt.identity() == target_identity;
    if (!terminal_archive_ready || !target_receipt_valid ||
        !target_receipt_identity_match) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_canonical_page_receipt"
                << " stroke_id=" << runtime.stroke_id
                << " result=shadow_skipped"
                << " reason=" << (!terminal_archive_ready ?
                    "terminal_archive_unavailable" :
                    (!target_receipt_valid ?
                        "target_store_receipt_invalid" :
                        "target_store_identity_mismatch"))
                << " update_serial=" << expected_working_update_serial
                << " terminal_archive_check_version=1"
                << " terminal_archive_failure_mask="
                << terminal_archive_failure_mask
                << " terminal_archive_failed=";
            bool wrote_failure = false;
            const auto append_failure =
                [&](bool condition, const char* name) {
                    if (condition) return;
                    if (wrote_failure) log << ',';
                    log << name;
                    wrote_failure = true;
                };
            append_failure(ta_layers, "layers");
            append_failure(ta_page_cache, "page_cache");
            append_failure(ta_archive, "archive");
            append_failure(ta_canonical_source, "canonical_source");
            append_failure(ta_shared_base, "shared_base");
            append_failure(
                ta_ready_uses_shared_base, "ready_uses_shared_base");
            append_failure(ta_generation_match, "generation_match");
            append_failure(
                ta_publication_verified, "publication_verified");
            append_failure(ta_no_continuation, "no_continuation");
            append_failure(ta_no_root_overrides, "no_root_overrides");
            append_failure(ta_no_page_overrides, "no_page_overrides");
            append_failure(ta_serial_nonzero, "serial_nonzero");
            append_failure(ta_serial_match, "serial_match");
            append_failure(ta_root_count_match, "root_count_match");
            append_failure(ta_mesh_revision_match, "mesh_revision_match");
            append_failure(
                ta_domain_revision_match, "domain_revision_match");
            append_failure(ta_stroke_match, "stroke_match");
            append_failure(
                ta_base_revision_valid, "base_revision_valid");
            append_failure(
                ta_commit_revision_next, "commit_revision_next");
            if (!wrote_failure) log << "none";
            log << " target_receipt_valid="
                << (target_receipt_valid ? 1 : 0)
                << " target_receipt_identity_match="
                << (target_receipt_identity_match ? 1 : 0)
                << " ready_generation="
                << (ta_layers ? layers->ready_generation : 0u)
                << " working_generation="
                << (ta_layers ? layers->generation : 0u)
                << " ready_update_serial=" << runtime.ready.update_serial
                << " expected_update_serial="
                << expected_working_update_serial
                << " ready_root_count="
                << runtime.ready.hierarchy.root_count
                << " expected_root_count=" << root_count
                << " runtime_mesh_revision=" << runtime.mesh_revision
                << " target_mesh_revision=" << target_revision.mesh_revision
                << " runtime_domain_revision=" << runtime.domain_revision
                << " target_domain_revision="
                << target_revision.domain_revision
                << " runtime_stroke_id=" << runtime.stroke_id
                << " target_stroke_id=" << target_revision.stroke_id
                << " base_commit_revision=" << runtime.base_commit_revision
                << " target_commit_revision="
                << target_revision.commit_revision
                << " authority_operation="
                << gpu_paint_canonical_page_authority_operation_name(authority_operation)
                << " authority_eligible=0 authority_unchanged=1"
                << " fallback=journal_store";
        });
        return false;
    }

    if (layers->page_receipt_shadow) {
        const auto previous = layers->page_receipt_shadow;
        {
            std::lock_guard<std::mutex> lock(previous->mutex);
            if (!previous->prepublication_candidate &&
                previous->working_update_serial ==
                    expected_working_update_serial &&
                previous->target_commit_revision ==
                    target_revision.commit_revision)
                return true;
        }
        // Strong Store reconciliation supersedes the pre-publication task.
        previous->cancel_requested.store(true, std::memory_order_relaxed);
    }

    try {
        const auto archive = layers->page_cache->archive;
        const uint64_t base_commit_revision = runtime.base_commit_revision;
        auto task = std::make_shared<CanonicalPageReceiptShadowTask>();
        task->working_update_serial = expected_working_update_serial;
        task->target_commit_revision = target_revision.commit_revision;
        task->prepublication_candidate = false;
        layers->page_receipt_shadow = task;
        std::thread([task, archive, target_store_receipt, target_revision,
                     target_identity, root_count, default_state,
                     base_commit_revision,
                     expected_working_update_serial,
                     authority_operation,
                     shadow_owner = std::move(shadow_owner)]() mutable {
            GpuPaintCanonicalPageReceipt value;
            const uint64_t started_us = PaintProfiling::timestamp_us();
            const bool prepared =
                GpuPaintCanonicalPageReceipt::prepare_terminal_working_shadow(
                    archive, target_store_receipt, target_revision,
                    target_identity, root_count, default_state,
                    base_commit_revision, expected_working_update_serial,
                    authority_operation,
                    value, &task->cancel_requested);
            std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt;
            GpuPaintCanonicalPageReceiptShadowStatus status =
                GpuPaintCanonicalPageReceiptShadowStatus::Rejected;
            bool cancelled =
                task->cancel_requested.load(std::memory_order_relaxed);
            if (prepared && !cancelled) {
                try {
                    receipt = std::make_shared<GpuPaintCanonicalPageReceipt>(
                        std::move(value));
                    status = receipt->shadow_matches_store() ?
                        GpuPaintCanonicalPageReceiptShadowStatus::Match :
                        GpuPaintCanonicalPageReceiptShadowStatus::Mismatch;
                } catch (...) {
                    status =
                        GpuPaintCanonicalPageReceiptShadowStatus::Rejected;
                }
            }
            cancelled = cancelled ||
                task->cancel_requested.load(std::memory_order_relaxed);
            if (cancelled) {
                receipt.reset();
                status =
                    GpuPaintCanonicalPageReceiptShadowStatus::Cancelled;
            }
            {
                std::lock_guard<std::mutex> lock(task->mutex);
                task->receipt = receipt;
                task->target_identity = receipt != nullptr ?
                    receipt->identity() :
                    SurfacePaintSparseStructuralIdentity{};
                task->status = status;
            }
            GpuPaintCanonicalStoreShadowReport store_report;
            bool store_report_available = false;
            if (!cancelled && receipt != nullptr &&
                receipt->canonical_shadow_matches_store() &&
                shadow_owner != nullptr) {
                (void)shadow_owner->publish_terminal_shadow(
                    receipt, target_revision, target_identity, nullptr,
                    kSurfacePaintDefaultHistoryHorizon, store_report);
                store_report_available = true;
                gpu_paint_log_canonical_store_shadow(
                    "terminal_working_receipt", target_revision,
                    store_report);
                if (receipt->authority_eligible() &&
                    store_report.status !=
                        GpuPaintCanonicalStoreShadowStatus::Stale &&
                    !store_report.page_authority_active &&
                    !store_report.authority_circuit_broken) {
                    GpuPaintCanonicalStoreShadowReport rejection_report;
                    (void)shadow_owner->reject_terminal_page_authority(
                        target_revision,
                        GpuPaintCanonicalPageAuthorityFailureOwnerRejected,
                        rejection_report);
                    gpu_paint_log_canonical_store_shadow(
                        "terminal_working_owner_rejected", target_revision,
                        rejection_report);
                    store_report = rejection_report;
                    store_report_available = true;
                }
            } else if (!cancelled &&
                       gpu_paint_canonical_page_authority_operation_enabled(
                           authority_operation) &&
                       shadow_owner != nullptr) {
                GpuPaintCanonicalStoreShadowReport rejection_report;
                const uint64_t failure = receipt != nullptr ?
                    GpuPaintCanonicalPageAuthorityFailureSemanticMismatch :
                    GpuPaintCanonicalPageAuthorityFailureReceiptRejected;
                (void)shadow_owner->reject_terminal_page_authority(
                    target_revision, failure, rejection_report);
                gpu_paint_log_canonical_store_shadow(
                    "terminal_journal_shadow_rejected", target_revision,
                    rejection_report);
                store_report = rejection_report;
                store_report_available = true;
            }
            const auto* root_digest_tree = receipt != nullptr ?
                receipt->root_digest_tree().root() : nullptr;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_canonical_page_receipt"
                    << " stroke_id=" << target_revision.stroke_id
                    << " result=" <<
                        (status == GpuPaintCanonicalPageReceiptShadowStatus::Match ?
                            "shadow_match" :
                         status == GpuPaintCanonicalPageReceiptShadowStatus::Mismatch ?
                            "shadow_mismatch" :
                         status == GpuPaintCanonicalPageReceiptShadowStatus::Cancelled ?
                            "shadow_cancelled" : "shadow_rejected")
                    << " update_serial=" << expected_working_update_serial
                    << " base_commit_revision=" << base_commit_revision
                    << " target_commit_revision="
                    << target_revision.commit_revision
                    << " changed_root_count="
                    << (receipt ? receipt->changed_root_count() : 0u)
                    << " changed_root_manifest_hash="
                    << (receipt ? receipt->changed_root_manifest_hash() : 0u)
                    << " raw_mismatch_root_count="
                    << (receipt ? receipt->raw_mismatch_root_count() : 0u)
                    << " canonical_mismatch_root_count="
                    << (receipt ?
                        receipt->canonical_mismatch_root_count() : 0u)
                    << " canonical_shadow_matches_store="
                    << (receipt &&
                        receipt->canonical_shadow_matches_store() ? 1 : 0)
                    << " root_digest_tree_version="
                    << (receipt ?
                        receipt->root_digest_tree().version : 0u)
                    << " root_digest_tree_chunk_count="
                    << (receipt ?
                        receipt->root_digest_tree().chunk_count : 0u)
                    << " root_digest_tree_visible_hash="
                    << (root_digest_tree != nullptr ?
                        root_digest_tree->visible_hash : 0u)
                    << " root_digest_tree_structure_hash="
                    << (root_digest_tree != nullptr ?
                        root_digest_tree->structure_hash : 0u)
                    << " root_digest_tree_explicit_nodes="
                    << (root_digest_tree != nullptr ?
                        root_digest_tree->explicit_node_count : 0u)
                    << " comparison_classification="
                    << (!receipt ? "unavailable" :
                        (receipt->shadow_matches_store() ?
                            "raw_exact_match" :
                            (receipt->canonical_shadow_matches_store() ?
                                "redundant_subdivision_only" :
                                "canonical_state_mismatch")))
                    << " first_mismatch_facet="
                    << (receipt ? receipt->first_mismatch_facet() : UINT32_MAX)
                    << " first_canonical_mismatch_facet="
                    << (receipt ?
                        receipt->first_canonical_mismatch_facet() : UINT32_MAX)
                    << " archive_revision=" << archive->revision;
                if (receipt &&
                    receipt->first_mismatch_evidence().available) {
                    const auto& mismatch =
                        receipt->first_mismatch_evidence();
                    const auto root_kind_name = [](uint32_t kind) {
                        return kind == 3u ? "mixed" :
                            (kind == 1u ? "uniform" : "invalid");
                    };
                    log << " mismatch_manifest_root="
                        << (mismatch.changed_manifest_root ? 1 : 0)
                        << " archive_root_source="
                        << (mismatch.changed_manifest_root ?
                            "terminal_delta" : "canonical_baseline")
                        << " archive_root_kind="
                        << root_kind_name(mismatch.archive_root_kind)
                        << " archive_final_state="
                        << mismatch.archive_final_state
                        << " archive_root_digest_version="
                        << mismatch.archive_digest.version
                        << " archive_root_visible_hash="
                        << mismatch.archive_digest.visible_hash
                        << " archive_root_structure_hash="
                        << mismatch.archive_digest.structure_hash
                        << " archive_root_explicit_nodes="
                        << mismatch.archive_digest.explicit_node_count
                        << " store_root_kind="
                        << root_kind_name(mismatch.store_root_kind)
                        << " store_final_state="
                        << mismatch.store_final_state
                        << " store_root_digest_version="
                        << mismatch.store_digest.version
                        << " store_root_visible_hash="
                        << mismatch.store_digest.visible_hash
                        << " store_root_structure_hash="
                        << mismatch.store_digest.structure_hash
                        << " store_root_explicit_nodes="
                        << mismatch.store_digest.explicit_node_count
                        << " archive_folded_digest_available="
                        << (mismatch.archive_folded_digest_available ? 1 : 0)
                        << " archive_folded_matches_store="
                        << (mismatch.archive_folded_matches_store ? 1 : 0)
                        << " archive_folded_root_kind="
                        << root_kind_name(
                            mismatch.archive_folded_root_kind)
                        << " archive_folded_final_state="
                        << mismatch.archive_folded_final_state
                        << " archive_folded_digest_version="
                        << mismatch.archive_folded_digest.version
                        << " archive_folded_visible_hash="
                        << mismatch.archive_folded_digest.visible_hash
                        << " archive_folded_structure_hash="
                        << mismatch.archive_folded_digest.structure_hash
                        << " archive_folded_explicit_nodes="
                        << mismatch.archive_folded_digest.
                            explicit_node_count;
                }
                log << " archive_blocks=" << archive->blocks.size()
                    << " elapsed_us="
                    << (PaintProfiling::timestamp_us() - started_us)
                    << " page_graph_validated=" << (prepared ? 1 : 0)
                    << " authority_operation="
                    << gpu_paint_canonical_page_authority_operation_name(authority_operation)
                    << " journal_shadow_result="
                    << (!receipt ? "unavailable" :
                        (receipt->canonical_shadow_matches_store() ?
                            "semantic_match" : "semantic_mismatch"))
                    << " page_receipt_shadow_only="
                    << (receipt != nullptr &&
                                receipt->authority_eligible() ? 0 : 1)
                    << " authority_eligible="
                    << (receipt != nullptr &&
                                receipt->authority_eligible() ? 1 : 0)
                    << " authority_published="
                    << (store_report_available &&
                                store_report.authority_published ? 1 : 0)
                    << " page_authority_active="
                    << (store_report_available &&
                                store_report.page_authority_active ? 1 : 0)
                    << " authority_circuit_broken="
                    << (store_report_available &&
                                store_report.authority_circuit_broken ? 1 : 0)
                    << " authority_failure_mask="
                    << (store_report_available ?
                            store_report.authority_failure_mask : 0u)
                    << " fallback="
                    << (store_report_available &&
                                store_report.page_authority_active ?
                            "none" : "journal_store")
                    << " page_owner_retained="
                    << (store_report_available &&
                                store_report.page_owner_retained ? 1 : 0)
                    << " history_page_owner_reused="
                    << (store_report_available &&
                                store_report.history_page_owner_reused ? 1 : 0)
                    << " cpu_compatibility_materialization=background_on_demand"
                    << " authority_unchanged="
                    << (store_report_available &&
                                store_report.authority_published ? 0 : 1)
                    << " history_unchanged=1";
            });
        }).detach();
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_canonical_page_receipt"
                << " stroke_id=" << runtime.stroke_id
                << " result=shadow_queued"
                << " update_serial=" << expected_working_update_serial
                << " archive_revision=" << archive->revision
                << " changed_root_count="
                << archive->canonical_replaced_roots.size()
                << " authority_operation="
                << gpu_paint_canonical_page_authority_operation_name(authority_operation)
                << " ui_yielding=1 background=1 authority_eligible=0"
                << " journal_shadow=queued";
        });
        return true;
    } catch (...) {
        layers->page_receipt_shadow.reset();
        return false;
    }
}


// Private-next worker public startup/result transfer
// Original source line: 14280
bool gpu_paint_persistent_hierarchy_working_begin_private_next_store(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    std::shared_ptr<const SurfacePaintSparseHierarchy> baseline,
    const SurfacePaintRevision& revision,
    uint32_t facet_count,
    size_t node_budget,
    const GpuPaintSparseHierarchyStoreOwner& baseline_owner)
{
    if (!baseline_owner.initialized ||
        baseline_owner.store.hierarchy_shared() != baseline ||
        baseline_owner.facet_count != facet_count ||
        baseline_owner.store.node_budget() != node_budget ||
        !bind_owner(runtime) || baseline == nullptr || facet_count == 0u ||
        node_budget == 0u || runtime.stroke_id == 0u ||
        revision.mesh_revision != runtime.mesh_revision ||
        revision.domain_revision != runtime.domain_revision ||
        revision.commit_revision != runtime.base_commit_revision ||
        revision.stroke_id != runtime.stroke_id)
        return false;
    LayeredWorkingState* layers = find_layered_state(runtime);
    if (layers == nullptr || !layers->journal_store_enabled ||
        layers->journal_store_failed)
        return false;

    try {
        layers->candidate_private_next_store_blocks.clear();
        layers->private_next_store_budget_reported = false;
        layers->private_next_store_finalize_requested = false;
        layers->private_next_store_tail_record_count = 0u;
        layers->private_next_store_worker =
            std::make_unique<PrivateNextStoreWorker>(
                std::move(baseline), revision, facet_count, node_budget,
                baseline_owner);
    } catch (const std::exception&) {
        layers->private_next_store_worker.reset();
        return false;
    }
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_private_next_store"
            << " stroke_id=" << runtime.stroke_id
            << " result=worker_started"
            << " mesh_revision=" << runtime.mesh_revision
            << " domain_revision=" << runtime.domain_revision
            << " base_commit_revision=" << runtime.base_commit_revision
            << " facet_count=" << facet_count
            << " node_budget=" << node_budget
            << " baseline_copy_on_pointer_down=0";
    });
    return true;
}

bool gpu_paint_persistent_hierarchy_working_take_private_next_store(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const GpuPaintPersistentHierarchyWorkingJournalReadback& readback,
    SurfacePaintHierarchySnapshot& out_baseline_snapshot,
    SurfacePaintSparseStructuralIdentity& out_baseline_identity,
    SurfacePaintHierarchySnapshot& out_result_snapshot,
    SurfacePaintSparseStructuralIdentity& out_result_identity,
    std::shared_ptr<const SurfacePaintSparseHierarchy>& out_result_hierarchy,
    std::vector<SurfacePaintCellKey>& out_touched_roots,
    std::vector<SurfacePaintCellKey>& out_physical_touched_roots,
    GpuPaintPersistentHierarchyPrivateNextStoreReport& out_report,
    GpuPaintSparseHierarchyStoreCandidate& out_store_candidate,
    GpuPaintSparseHierarchyStorePrepareReport& out_store_report)
{
    GpuPaintPersistentHierarchyPrivateNextStoreReport report;
    LayeredWorkingState* layers = find_layered_state(runtime);
    const bool receipt_matches = bind_owner(runtime) && layers != nullptr &&
        layers->private_next_store_worker != nullptr &&
        readback.private_next_store_ready &&
        readback.private_next_store_transaction_hash != 0u &&
        readback.stroke_id == runtime.stroke_id &&
        readback.mesh_revision == runtime.mesh_revision &&
        readback.domain_revision == runtime.domain_revision &&
        readback.base_commit_revision == runtime.base_commit_revision &&
        readback.update_serial == runtime.ready.update_serial &&
        readback.update_serial == runtime.latest_requested_update_serial &&
        readback.private_next_store_applied_record_count ==
            readback.store_raw_record_count &&
        readback.private_next_store_tail_record_count <=
            readback.private_next_store_applied_record_count;
    if (!receipt_matches) {
        out_report = report;
        return false;
    }

    PrivateNextStoreFinalValue value;
    if (!layers->private_next_store_worker->take(value) || !value.ready ||
        value.transaction_hash !=
            readback.private_next_store_transaction_hash ||
        value.applied_record_count !=
            readback.private_next_store_applied_record_count ||
        value.applied_delta_count !=
            readback.private_next_store_applied_delta_count ||
        value.tail_record_count !=
            readback.private_next_store_tail_record_count ||
        value.touched_roots.size() !=
            readback.private_next_store_touched_root_count ||
        value.physical_touched_roots.size() !=
            readback.private_next_store_physical_touched_root_count ||
        value.result_hierarchy == nullptr) {
        out_report = report;
        return false;
    }

    report.ready = true;
    report.transaction_hash = value.transaction_hash;
    report.applied_record_count = value.applied_record_count;
    report.applied_delta_count = value.applied_delta_count;
    report.tail_record_count = value.tail_record_count;
    report.applied_block_count = value.applied_block_count;
    report.touched_root_count = static_cast<uint32_t>(
        value.touched_roots.size());
    report.physical_touched_root_count = static_cast<uint32_t>(
        value.physical_touched_roots.size());
    report.worker_wait_us = value.worker_wait_us;
    report.snapshot_apply_us = value.snapshot_apply_us;
    report.hierarchy_bulk_build_us = value.hierarchy_bulk_build_us;
    report.baseline_snapshot_us = value.baseline_snapshot_us;
    report.journal_canonicalize_us = value.journal_canonicalize_us;
    report.root_partition_snapshot_input_node_count =
        value.root_partition_snapshot_input_node_count;
    report.root_partition_snapshot_output_node_count =
        value.root_partition_snapshot_output_node_count;
    report.final_snapshot_merge_us = value.final_snapshot_merge_us;
    report.final_identity_us = value.final_identity_us;
    report.root_partition_apply_count =
        value.root_partition_apply_count;
    report.peak_root_partition_count =
        value.peak_root_partition_count;
    report.retired_logical_key_count =
        value.retired_logical_key_count;
    report.retired_root_partition_count =
        value.retired_root_partition_count;
    report.retired_descendant_index_entry_count =
        value.retired_descendant_index_entry_count;
    report.retired_descendant_index_run_count =
        value.retired_descendant_index_run_count;
    report.descendant_index_query_count =
        value.descendant_index_query_count;
    report.descendant_index_hit_count =
        value.descendant_index_hit_count;
    report.descendant_index_probe_count =
        value.descendant_index_probe_count;
    report.descendant_index_max_probe_count =
        value.descendant_index_max_probe_count;
    report.descendant_index_compaction_count =
        value.descendant_index_compaction_count;
    report.descendant_index_publish_us =
        value.descendant_index_publish_us;
    report.background_reclaim_enqueued =
        value.background_reclaim_enqueued;
    report.canonical_boundary_noop_count =
        value.canonical_boundary_noop_count;
    report.implicit_ancestor_rebase_count =
        value.implicit_ancestor_rebase_count;
    report.canonical_lineage_rebase_count =
        value.canonical_lineage_rebase_count;

    out_baseline_snapshot = std::move(value.baseline_snapshot);
    out_baseline_identity = value.baseline_identity;
    out_result_snapshot = std::move(value.result_snapshot);
    out_result_identity = value.result_identity;
    out_result_hierarchy = std::move(value.result_hierarchy);
    out_touched_roots = std::move(value.touched_roots);
    out_physical_touched_roots = std::move(value.physical_touched_roots);
    out_store_candidate = std::move(value.store_candidate);
    out_store_report = value.store_report;
    layers->prepared_canonical_rebase = std::move(value.canonical_rebase);
    out_report = report;
    return true;
}


// Qualification and renderer normalization after Journal replay
// Original source line: 14638
bool gpu_paint_persistent_hierarchy_working_qualify_latest(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    uint64_t expected_update_serial,
    const SurfacePaintSparseStructuralIdentity& structural_identity,
    uint64_t journal_identity_hash)
{
    if (!bind_owner(runtime) || expected_update_serial == 0u ||
        !structural_identity_is_qualified(structural_identity) ||
        journal_identity_hash == 0u || !source_tuple_matches(runtime) ||
        !runtime.ready.publication_verified ||
        !ready_page_layout_is_valid(runtime, find_layered_state(runtime)) ||
        runtime.ready.continuation_pending ||
        runtime.latest_requested_update_serial != expected_update_serial ||
        runtime.ready.update_serial != expected_update_serial)
        return false;
    runtime.ready.hierarchy.logical_hash = structural_identity.visible_hash;
    // A working image is physically mutable, so its ordinary image wire hash
    // is not available without a full-pool readback. Journal identity is the
    // bounded, allocation-independent integrity proof carried here instead.
    runtime.ready.hierarchy.wire_hash = journal_identity_hash;
    LayeredWorkingState& layers = layered_state(runtime);
    layers.qualified_ready_structural_valid = true;
    layers.qualified_ready_update_serial = expected_update_serial;
    layers.qualified_ready_identity = structural_identity;
    return true;
}

bool gpu_paint_persistent_hierarchy_working_prepare_canonical_rebase(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    uint64_t expected_update_serial,
    const SurfacePaintSparseStructuralTransaction& transaction,
    const SurfacePaintHierarchySnapshot& canonical_before_snapshot,
    const SurfacePaintHierarchySnapshot& canonical_after_snapshot,
    const std::vector<SurfacePaintCellKey>& journal_touched_roots)
{
    LayeredWorkingState* layers = find_layered_state(runtime);
    if (!bind_owner(runtime) || layers == nullptr ||
        !layers->qualified_ready_structural_valid ||
        layers->qualified_ready_update_serial != expected_update_serial ||
        layers->qualified_ready_identity != transaction.after_identity) {
        if (layers != nullptr)
            layers->prepared_canonical_rebase = {};
        return false;
    }

    const CanonicalRebaseContext context = canonical_rebase_context(runtime);
    if (!context.direct_rebase_eligible) {
        layers->prepared_canonical_rebase = {};
        return false;
    }
    const auto& cached = layers->prepared_canonical_rebase;
    const bool worker_prepared = cached.prepared &&
        cached.expected_update_serial == expected_update_serial &&
        cached.expected_base_page_capacity == context.base_page_capacity &&
        cached.source_identity == transaction.before_identity &&
        cached.target_identity == transaction.after_identity &&
        cached.root_facets.size() == journal_touched_roots.size();
    if (!worker_prepared) {
        CanonicalRebasePatch patch;
        try {
            if (!build_canonical_rebase_patch(
                    context, expected_update_serial, transaction,
                    canonical_before_snapshot, canonical_after_snapshot,
                    journal_touched_roots, patch)) {
                layers->prepared_canonical_rebase = {};
                return false;
            }
        } catch (const std::bad_alloc&) {
            layers->prepared_canonical_rebase = {};
            return false;
        }
        layers->prepared_canonical_rebase = std::move(patch);
    }
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_persistent_hierarchy_canonical_rebase"
            << " stroke_id=" << runtime.stroke_id
            << " result=prepared"
            << " worker_prepared=" << (worker_prepared ? 1 : 0)
            << " update_serial=" << expected_update_serial
            << " root_count="
            << layers->prepared_canonical_rebase.root_facets.size()
            << " journal_touched_root_count="
            << journal_touched_roots.size()
            << " authority_replacement_root_count="
            << transaction.replacements.size()
            << " normalization_only_root_count="
            << journal_touched_roots.size() -
                   transaction.replacements.size()
            << " page_count="
            << layers->prepared_canonical_rebase.pages.size()
            << " source_structure_hash="
            << transaction.before_identity.structure_hash
            << " target_structure_hash="
            << transaction.after_identity.structure_hash
            << " full_model_scan=0 full_root_upload=0";
    });
    return true;
}


// Final Journal transaction acknowledgement and fail-closed ownership
// Original source line: 15228
bool gpu_paint_persistent_hierarchy_working_commit_journal_transaction(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime,
    const GpuPaintPersistentHierarchyWorkingJournalReadback& readback,
    uint64_t expected_journal_identity_hash,
    uint64_t published_commit_revision)
{
    // A legacy-flat readback has no Store transaction to acknowledge. It is
    // retained only for short-stroke compatibility when Stage-2 streaming never
    // retired history from the GPU.
    if (!readback.authoritative_store_transaction)
        return true;

    LayeredWorkingState* layers = find_layered_state(runtime);
    const bool revision_in_range =
        published_commit_revision == runtime.base_commit_revision ||
        (runtime.base_commit_revision != std::numeric_limits<uint64_t>::max() &&
         published_commit_revision == runtime.base_commit_revision + 1u);
    const bool receipt_matches = layers != nullptr &&
        layers->journal_store_enabled && !layers->journal_store_failed &&
        layers->journal_transaction.id == readback.store_transaction_id &&
        layers->journal_transaction.generation ==
            readback.store_transaction_generation &&
        layers->journal_store_streaming_active ==
            readback.streaming_store_transaction &&
        layers->ready_journal_blocks.block_count() ==
            readback.store_block_count &&
        layers->ready_journal_blocks.record_count() ==
            readback.store_raw_record_count &&
        (!readback.private_next_store_ready ||
         (readback.private_next_store_transaction_hash ==
              expected_journal_identity_hash &&
          readback.private_next_store_applied_record_count ==
              readback.store_raw_record_count &&
          readback.private_next_store_tail_record_count <=
              readback.private_next_store_applied_record_count));
    const bool authority_matches = bind_owner(runtime) &&
        source_tuple_matches(runtime) && receipt_matches &&
        layers->journal_store.snapshot_is_valid(
            layers->ready_journal_blocks) &&
        readback.stroke_id == runtime.stroke_id &&
        readback.mesh_revision == runtime.mesh_revision &&
        readback.domain_revision == runtime.domain_revision &&
        readback.base_commit_revision == runtime.base_commit_revision &&
        readback.update_serial != 0u &&
        readback.update_serial == runtime.ready.update_serial &&
        readback.update_serial == runtime.latest_requested_update_serial &&
        runtime.ready.hierarchy.logical_hash != 0u &&
        expected_journal_identity_hash != 0u &&
        runtime.ready.hierarchy.wire_hash ==
            expected_journal_identity_hash && revision_in_range;

    auto result = GpuPaintPersistentHierarchyJournalStoreResult::
        InvalidSnapshot;
    if (authority_matches) {
        result = layers->journal_store.commit_transaction(
            layers->journal_transaction);
    }
    const bool committed = result ==
        GpuPaintPersistentHierarchyJournalStoreResult::Success &&
        layers != nullptr && layers->journal_store.transaction_state() ==
            GpuPaintPersistentHierarchyJournalTransactionState::Committed;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_persistent_hierarchy_journal_block_store"
            << " stroke_id=" << runtime.stroke_id
            << " result=" << (committed ?
                    "authority_transaction_committed" :
                    "authority_transaction_commit_rejected")
            << " transaction_id=" << readback.store_transaction_id
            << " transaction_generation="
            << readback.store_transaction_generation
            << " final_update_serial=" << readback.update_serial
            << " published_commit_revision=" << published_commit_revision
            << " journal_identity_hash="
            << expected_journal_identity_hash
            << " raw_record_count=" << readback.store_raw_record_count
            << " canonical_record_count=" << readback.records.size()
            << " private_next_store="
            << (readback.private_next_store_ready ? 1 : 0)
            << " private_next_store_tail_record_count="
            << readback.private_next_store_tail_record_count
            << " streaming_active="
            << (readback.streaming_store_transaction ? 1 : 0)
            << " receipt_matches=" << (receipt_matches ? 1 : 0)
            << " authority_matches=" << (authority_matches ? 1 : 0)
            << " store_result="
            << gpu_paint_persistent_hierarchy_journal_store_result_name(
                   result)
            << " transaction_state="
            << (layers != nullptr ?
                    gpu_paint_persistent_hierarchy_journal_transaction_state_name(
                        layers->journal_store.transaction_state()) :
                    "detached");
    });
    return committed;
}

bool gpu_paint_persistent_hierarchy_working_abort_journal_transaction(
    GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    if (!bind_owner(runtime))
        return false;
    LayeredWorkingState* layers = find_layered_state(runtime);
    if (layers == nullptr ||
        layers->journal_store.transaction_state() ==
            GpuPaintPersistentHierarchyJournalTransactionState::Empty ||
        layers->journal_store.transaction_state() ==
            GpuPaintPersistentHierarchyJournalTransactionState::Aborted)
        return true;
    if (layers->journal_store.transaction_state() ==
        GpuPaintPersistentHierarchyJournalTransactionState::Committed)
        return false;

    const auto result = layers->journal_store.abort_transaction(
        layers->journal_transaction);
    const bool aborted = result ==
        GpuPaintPersistentHierarchyJournalStoreResult::Success;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_persistent_hierarchy_journal_block_store"
            << " stroke_id=" << runtime.stroke_id
            << " result=" << (aborted ?
                    "authority_transaction_aborted" :
                    "authority_transaction_abort_rejected")
            << " transaction_id=" << layers->journal_transaction.id
            << " streaming_active="
            << (layers->journal_store_streaming_active ? 1 : 0)
            << " store_result="
            << gpu_paint_persistent_hierarchy_journal_store_result_name(
                   result)
            << " transaction_state="
            << gpu_paint_persistent_hierarchy_journal_transaction_state_name(
                   layers->journal_store.transaction_state());
    });
    return aborted;
}

bool gpu_paint_persistent_hierarchy_working_journal_transaction_fail_closed(
    const GpuPaintPersistentHierarchyWorkingRuntime& runtime)
{
    const LayeredWorkingState* layers = find_layered_state(runtime);
    if (layers == nullptr || !layers->journal_store_streaming_active)
        return false;
    const auto state = layers->journal_store.transaction_state();
    // Once the first checkpoint retires a GPU journal window, both Open and
    // Sealed depend on Store-owned history. Neither state may switch authority
    // representation to TriangleSelector replay.
    return state ==
               GpuPaintPersistentHierarchyJournalTransactionState::Open ||
           state ==
               GpuPaintPersistentHierarchyJournalTransactionState::Sealed;
}


