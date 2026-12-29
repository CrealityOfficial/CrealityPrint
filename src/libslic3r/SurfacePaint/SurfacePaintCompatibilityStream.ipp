// Included by SurfacePaintCompatibilityMaterialization.cpp in namespace Slic3r.
// No GUI/GL ownership and no process budget changes occur in this adapter.
static uint64_t compatibility_root_fragment_hash(
    const SurfacePaintHierarchySnapshot& snapshot, uint32_t facet_count, size_t begin, size_t end,
    const SurfacePaintCompatibilityFacet* facets, size_t facet_size,
    const uint8_t* nibbles, size_t nibble_size, const SurfacePaintCompatibilityStateMask& state_mask,
    uint64_t stitch_count, const std::atomic<bool>* cancel = nullptr,
    const SurfacePaintBackgroundWorkControl* work = nullptr)
{
    uint64_t hash = 14695981039346656037ULL;
    fnv1a_append_integer(hash, kSurfacePaintCompatibilityRootFragmentPlanVersion);
    fnv1a_append_integer(hash, kSurfacePaintTriangleSelectorPermutationVersion);
    fnv1a_append_integer(hash, snapshot.snapshot_version);
    fnv1a_append_integer(hash, facet_count);
    fnv1a_append_integer(hash, uint8_t(snapshot.default_state));
    fnv1a_append_integer(hash, uint64_t(end - begin));
    size_t scanned = 0u;
    const auto stopped = [&] { return (cancel && cancel->load(std::memory_order_relaxed)) ||
        (work && !work->wait(cancel)); };
    for (auto cursor = snapshot.nodes.begin() + begin; cursor != snapshot.nodes.begin() + end; ++cursor) {
        if ((scanned++ & 4095u) == 0u && stopped()) return 0u;
        fnv1a_append_integer(hash, cursor->key.facet_id);
        fnv1a_append_integer(hash, cursor->key.level);
        fnv1a_append_integer(hash, cursor->key.child_path);
        fnv1a_append_integer(hash, uint8_t(cursor->kind));
        fnv1a_append_integer(hash, uint16_t(cursor->state));
        fnv1a_append_integer(hash, uint8_t(cursor->subdivision));
    }
    fnv1a_append_integer(hash, uint64_t(facet_size));
    for (size_t i = 0u; i < facet_size; ++i) {
        fnv1a_append_integer(hash, facets[i].facet_id);
        fnv1a_append_integer(hash, facets[i].selector_nibble_count);
        fnv1a_append_integer(hash, facets[i].leaf_count);
        fnv1a_append_integer(hash, facets[i].max_level);
        fnv1a_append_integer(hash, uint8_t(facets[i].implicit_default));
    }
    fnv1a_append_integer(hash, uint64_t(nibble_size));
    for (size_t i = 0u; i < nibble_size; ++i) {
        if ((i & 4095u) == 0u && stopped()) return 0u;
        fnv1a_append_integer(hash, nibbles[i]);
    }
    for (auto value : state_mask) fnv1a_append_integer(hash, value);
    fnv1a_append_integer(hash, stitch_count);
    return hash;
}

// v7 binds this compact proof to the exact whole-input logical hash in the
// plan header. Each component is admitted only by a full cold reference proof
// or a private warmed proof plus exact immutable input comparison. Re-hashing
// all cold source nodes here adds no proof and penalizes a sparse cache miss.
static uint64_t compatibility_hybrid_root_hash(const SurfacePaintCompatibilityFacet& facet,
    const uint8_t* nibbles, uint64_t stitches, SurfacePaintCompatibilityStateMask& mask, const std::atomic<bool>* cancel,
    const SurfacePaintBackgroundWorkControl* work)
{
    uint64_t hash = 14695981039346656037ULL;
    fnv1a_append_integer(hash, kSurfacePaintCompatibilityHybridPlanVersion);
    fnv1a_append_integer(hash, kSurfacePaintTriangleSelectorPermutationVersion);
    fnv1a_append_integer(hash, facet.facet_id);
    fnv1a_append_integer(hash, facet.selector_nibble_count);
    fnv1a_append_integer(hash, facet.leaf_count);
    fnv1a_append_integer(hash, facet.max_level);
    fnv1a_append_integer(hash, uint8_t(facet.implicit_default));
    mask = {};
    bool extended = false;
    uint32_t state = 0u;
    for (size_t i = 0u; i < facet.selector_nibble_count; ++i) {
        if ((i & 4095u) == 0u && ((cancel && cancel->load(std::memory_order_relaxed)) ||
            (work && !work->wait(cancel)))) return 0u;
        const auto nibble = nibbles[i];
        if (nibble > 15u) return 0u;
        fnv1a_append_integer(hash, nibble);
        if (extended) {
            state += nibble;
            if (state >= mask.size() * 32u) return 0u;
            if (nibble != 15u) { mask[state / 32u] |= uint32_t{1u} << (state % 32u); extended = false; }
        } else if (nibble & 3u) {
            SurfacePaintSubdivision split;
            if (!surface_paint_subdivision_from_selector(nibble & 3u, nibble >> 2u, split)) return 0u;
        } else {
            state = nibble >> 2u;
            if (state == 3u) extended = true;
            else mask[state / 32u] |= uint32_t{1u} << (state % 32u);
        }
    }
    if (extended) return 0u;
    for (const auto word : mask) fnv1a_append_integer(hash, word);
    fnv1a_append_integer(hash, stitches);
    return hash;
}

// A validated level-zero uniform root needs no expanded node/edge plan and no
// retention allocation. This is especially important for million-root scans.
static size_t compatibility_uniform_root_nibbles(SurfacePaintState state, uint8_t* output)
{
    const uint8_t code = selector_state_code(state);
    if (code < 3u) { output[0] = uint8_t(code << 2u); return 1u; }
    size_t count = 0u;
    output[count++] = 0x0cu;
    uint32_t remainder = code - 3u;
    while (remainder >= 15u) { output[count++] = 0x0fu; remainder -= 15u; }
    output[count++] = uint8_t(remainder);
    return count;
}

static SurfacePaintCompatibilityResult build_streamed_compatibility_materialization_impl(
    const SurfacePaintHierarchySnapshot& snapshot,
    const SurfacePaintCanonicalCompatibilityTopology& topology,
    const SurfacePaintCompatibilityBudget& budget,
    SurfacePaintCompatibilityMaterializationPlan& out_plan,
    SurfacePaintCompatibilityBuildReport& out_report,
    const std::atomic<bool>* cancel,
    uint32_t max_parallel_batches,
    const SurfacePaintSparseStructuralSnapshotReceipt* validated,
    SurfacePaintCompatibilityFragmentCache* cache,
    const SurfacePaintBackgroundWorkControl* work,
    bool root_fragments,
    bool hybrid = false)
{
    using Result = SurfacePaintCompatibilityResult;
    SurfacePaintCompatibilityBuildReport report;
    report.source_node_count = snapshot.nodes.size();
    report.streamed_snapshot_receipt_reused = validated != nullptr;
    const auto preflight_start = std::chrono::steady_clock::now();
    const auto stopped = [&] { return (cancel && cancel->load(std::memory_order_relaxed)) ||
        (work && !work->wait(cancel)); };
    const auto reject = [&](Result result) { out_report = report; return fail(result, out_report); };
    if (stopped()) return reject(Result::PendingWork);
    if (snapshot.default_state != SurfacePaintState::Unpainted)
        return reject(Result::InvalidInput);
    if (topology.facet_count > uint32_t(INT_MAX) || topology.hash == 0u ||
        topology.canonical.size() != size_t(topology.facet_count) * 3u)
        return reject(Result::InvalidTopology);
    try {
        // Recheck frozen topology in-place; do not clone its model-sized array.
        uint64_t topology_hash = 14695981039346656037ULL;
        fnv1a_append_integer(topology_hash, kSurfacePaintCompatibilityTopologyVersion);
        fnv1a_append_integer(topology_hash, topology.facet_count);
        fnv1a_append_integer(topology_hash, uint64_t(topology.canonical.size()));
        for (size_t i = 0u; i < topology.canonical.size(); ++i) {
            if ((i & 4095u) == 0u && stopped()) return reject(Result::PendingWork);
            const auto& edge = topology.canonical[i];
            bool valid = edge.facet_id == i / 3u && edge.source_edge == i % 3u;
            if (edge.neighbor_facet_id == kSurfacePaintCompatibilityInvalidIndex) {
                valid = valid && edge.neighbor_source_edge == kSurfacePaintCompatibilityInvalidEdge &&
                    !edge.reverse_interval;
            } else {
                valid = valid && edge.neighbor_facet_id < topology.facet_count &&
                    edge.neighbor_facet_id != edge.facet_id && edge.neighbor_source_edge < 3u;
                if (valid) {
                    const auto& reverse = topology.canonical[size_t(edge.neighbor_facet_id) * 3u + edge.neighbor_source_edge];
                    valid = reverse.neighbor_facet_id == edge.facet_id &&
                        reverse.neighbor_source_edge == edge.source_edge &&
                        reverse.reverse_interval == edge.reverse_interval;
                }
            }
            if (!valid) {
                report.first_failed_edge_index = i;
                return reject(Result::InvalidTopology);
            }
            fnv1a_append_integer(topology_hash, edge.facet_id);
            fnv1a_append_integer(topology_hash, edge.source_edge);
            fnv1a_append_integer(topology_hash, edge.neighbor_facet_id);
            fnv1a_append_integer(topology_hash, edge.neighbor_source_edge);
            fnv1a_append_integer(topology_hash, uint8_t(edge.reverse_interval));
        }
        if (topology_hash != topology.hash) return reject(Result::InvalidTopology);
        if (!validated && !surface_paint_hierarchy_snapshot_is_valid(snapshot)) return reject(Result::InvalidSnapshot);

        uint64_t roots = 0u, leaves = 0u, nibbles = 0u;
        size_t scanned = 0u;
        for (const auto& node : snapshot.nodes) {
            if ((scanned++ & 4095u) == 0u && stopped()) return reject(Result::PendingWork);
            if (node.key.facet_id >= topology.facet_count) {
                report.first_failed_key = node.key;
                return reject(Result::FacetOutOfRange);
            }
            roots += node.key.level == 0u;
            leaves += node.kind == SurfacePaintHierarchyNodeKind::Uniform;
            nibbles = saturating_add(nibbles, node.kind == SurfacePaintHierarchyNodeKind::Uniform ?
                selector_nibbles_for_state(node.state) : 1u);
        }
        const auto edges = saturating_multiply(leaves, 3u);
        if (snapshot.nodes.size() > UINT32_MAX || edges > UINT32_MAX || nibbles > uint64_t(INT_MAX / 4))
            return reject(Result::LegacyIndexOverflow);

        // Final facets/nibbles plus BOTH packed selector/annotation copies.
        // Shared Store blocks and canonical topology are retained inputs, not
        // freshly allocated plan nodes. A range directory is charged per batch.
        static_assert(sizeof(SurfacePaintCompatibilityFacet) + 2u * sizeof(std::pair<int, int>) <= 64u);
        const uint64_t output_bytes = saturating_add(kAccountingHeaderBytes,
            saturating_add(saturating_multiply(roots, 64u), saturating_multiply(nibbles, 2u)));
        report.retained_output_bytes = output_bytes;
        report.required = make_usage(roots, snapshot.nodes.size(), leaves, edges, 0u, nibbles);
        report.required.accounting_version = hybrid ? 7u : root_fragments ? 6u : 5u;
        report.required.total_accounted_bytes = output_bytes;
        // The overlap count of two gap-free partitions is at most n + m - 1.
        // Every explicit boundary segment appears in one adjacency; at most
        // three virtual level-zero neighbors per explicit root are added.
        // v5 charges a conservative seam count, without constructing records.
        const uint64_t seam_bound = saturating_add(edges, saturating_multiply(roots, 3u));
        report.required.stitch_pairs = seam_bound;
        if (!within_budget(report.required, budget)) return reject(Result::BudgetExceeded);
        report.streamed_preflight_us = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - preflight_start).count());

        SurfacePaintCompatibilityMaterializationPlan candidate;
        candidate.plan_version = hybrid ? kSurfacePaintCompatibilityHybridPlanVersion :
            root_fragments ? kSurfacePaintCompatibilityRootFragmentPlanVersion :
            kSurfacePaintCompatibilityStreamPlanVersion;
        candidate.facet_count = topology.facet_count;
        candidate.default_state = snapshot.default_state;
        candidate.source_hierarchy_hash = validated ? validated->identity().visible_hash :
            surface_paint_hierarchy_snapshot_logical_hash(snapshot);
        candidate.source_topology_hash = topology.hash;
        candidate.streamed_proof_hash = 14695981039346656037ULL;
        candidate.facets.reserve(size_t(roots));
        candidate.selector_nibbles.reserve(size_t(nibbles));

        // Fixed partitioning makes the proof reproducible independently of RAM
        // availability. Never split a source root across batches. A single
        // exceptional root that exceeds the hard workspace bound fails closed.
        constexpr size_t target_nodes = 65'536u;
        constexpr uint64_t workspace_limit = 256ull << 20;
        // Keep retained input/output beside, rather than inside or in addition
        // to, the existing hard preparation budget. V5 accounting stays exact.
        const uint64_t cache_limit = cache && budget.max_accounted_bytes > output_bytes &&
            budget.max_accounted_bytes - output_bytes > workspace_limit ?
            std::min(cache->stats().limit_bytes, budget.max_accounted_bytes - output_bytes - workspace_limit) : 0u;
        if (cache) {
            SurfacePaintCompatibilityFragmentCacheAccess::trim(*cache, cache_limit);
            if (cache->stats().charged_bytes > cache_limit || cache_limit == 0u) cache = nullptr;
            else {
                report.cache_audit = SurfacePaintCompatibilityFragmentCacheAccess::audit(*cache,
                    snapshot, topology.facet_count, false, true, cancel, work);
                if (report.cache_audit.cancelled || stopped()) return reject(Result::PendingWork);
            }
        }
        struct HybridRoot {
            size_t begin = 0u, end = 0u, cold_facet_index = 0u;
            std::shared_ptr<const SurfacePaintCompatibilityFragmentCacheAccess::Entry> cached;
            uint64_t proof_hash = 0u, stitches = 0u;
        };
        // Reserve the root directory exactly. Charging roots separately keeps
        // an oversized single root within the original serial workspace.
        static_assert(sizeof(HybridRoot) <= 64u);
        struct Batch {
            size_t begin = 0u, end = 0u;
            size_t source_root_count = 0u;
            uint64_t range_bytes = 0u;
            SurfacePaintCompatibilityMaterializationPlan proof;
            SurfacePaintCompatibilityBuildReport report;
            SurfacePaintCompatibilityResult result = SurfacePaintCompatibilityResult::PendingWork;
            std::shared_ptr<const SurfacePaintCompatibilityFragmentCacheAccess::Entry> cached;
            bool uniform = false;
            SurfacePaintCompatibilityFacet uniform_facet;
            std::array<uint8_t, 64u> uniform_nibbles{};
            SurfacePaintCompatibilityStateMask uniform_mask{};
            size_t uniform_nibble_count = 0u;
            uint64_t root_proof_hash = 0u;
            std::vector<HybridRoot> hybrid_roots;
            SurfacePaintCompatibilityStateMask hybrid_mask{};
            uint64_t hybrid_stitches = 0u, cold_nodes = 0u;
            bool cold_built = false;
        };
        // Fixed-size bookkeeping; no model-sized task list or thread per root.
        std::array<Batch, 4u> batches;
        const uint64_t available_workspace = std::min(
            workspace_limit, budget.max_accounted_bytes - output_bytes);
        // Prefer at least 64 MiB per lane. A batch that still needs more gets
        // the original full serial allowance, after EVERY peer is released.
        const size_t width = std::min({batches.size(), size_t(std::max(1u, max_parallel_batches)),
            size_t(std::max(1, tbb::this_task_arena::max_concurrency())),
            size_t(std::max<uint64_t>(1u, available_workspace / (64ull << 20)))});
        bool parallel_enabled = width > 1u;
        tbb::task_arena batch_arena{int(width)};
        size_t begin = 0u;
        uint64_t internal_stitches = 0u, seen_nodes = 0u, seen_leaves = 0u;
        const auto build_hybrid_batch = [&](Batch& batch, const SurfacePaintCompatibilityBudget& batch_budget) {
            batch.hybrid_roots.clear(); batch.hybrid_mask = {};
            batch.hybrid_roots.reserve(batch.source_root_count);
            batch.hybrid_stitches = batch.cold_nodes = 0u; batch.cold_built = false;
            SurfacePaintHierarchySnapshot cold;
            uint64_t batch_leaves = 0u, batch_nibbles = 0u, largest_root_leaves = 0u;
            size_t source = batch.begin, cold_facet_index = 0u, cold_run_begin = batch.begin;
            auto cursor = snapshot.nodes.begin() + source;
            auto next_cached_facet = cache ? SurfacePaintCompatibilityFragmentCacheAccess::next_cached_facet(
                *cache, snapshot, topology.facet_count, cursor->key.facet_id) : kSurfacePaintCompatibilityInvalidIndex;
            while (source < batch.end) {
                if (stopped()) return;
                HybridRoot root; root.begin = source;
                const auto facet = cursor->key.facet_id;
                uint64_t root_leaves = 0u;
                do {
                    root_leaves += cursor->kind == SurfacePaintHierarchyNodeKind::Uniform;
                    batch_nibbles = saturating_add(batch_nibbles, cursor->kind == SurfacePaintHierarchyNodeKind::Uniform ?
                        selector_nibbles_for_state(cursor->state) : 1u);
                    ++source; ++cursor;
                    if ((source & 4095u) == 0u && stopped()) return;
                } while (source < batch.end && cursor->key.facet_id == facet);
                root.end = source;
                batch_leaves += root_leaves;
                largest_root_leaves = std::max(largest_root_leaves, root_leaves);
                if (cache && facet >= next_cached_facet) {
                    if (facet > next_cached_facet) next_cached_facet = SurfacePaintCompatibilityFragmentCacheAccess::next_cached_facet(
                        *cache, snapshot, topology.facet_count, facet);
                    if (facet == next_cached_facet && root.end - root.begin > 1u)
                        root.cached = SurfacePaintCompatibilityFragmentCacheAccess::find(*cache, snapshot,
                            topology.facet_count, root.begin, root.end, cancel, work);
                    next_cached_facet = SurfacePaintCompatibilityFragmentCacheAccess::next_cached_facet(
                        *cache, snapshot, topology.facet_count, facet + 1u);
                }
                if (stopped()) return;
                if (root.cached) {
                    if (root.cached->facet_size != 1u || root.cached->leaf_count != root_leaves ||
                        root.cached->facets[0].facet_id != facet) { batch.result = Result::PlanMismatch; return; }
                    root.stitches = root.cached->stitch_count;
                    if (cold_run_begin < root.begin) cold.nodes.insert(cold.nodes.end(),
                        snapshot.nodes.begin() + cold_run_begin, snapshot.nodes.begin() + root.begin);
                    cold_run_begin = root.end;
                    for (size_t i = 0u; i < batch.hybrid_mask.size(); ++i)
                        batch.hybrid_mask[i] |= root.cached->state_mask[i];
                } else {
                    root.cold_facet_index = cold_facet_index++;
                    batch.cold_nodes += root.end - root.begin;
                }
                batch.hybrid_stitches += root.stitches;
                batch.hybrid_roots.push_back(std::move(root));
            }
            if (batch.hybrid_roots.size() != batch.source_root_count) {
                batch.result = Result::PlanMismatch; return;
            }
            if (cold_run_begin < batch.end) cold.nodes.insert(cold.nodes.end(),
                snapshot.nodes.begin() + cold_run_begin, snapshot.nodes.begin() + batch.end);
            const auto canonical_usage = [&] {
                return make_usage(batch.hybrid_roots.size(), batch.end - batch.begin,
                    batch_leaves, saturating_multiply(batch_leaves, 3u), batch.hybrid_stitches,
                    batch_nibbles, 0u, saturating_multiply(largest_root_leaves, 512u));
            };
            batch.report.required = canonical_usage();
            if (!within_budget(batch.report.required, batch_budget)) { batch.result = Result::BudgetExceeded; return; }
            if (!cold.nodes.empty()) {
                batch.result = build_compatibility_materialization_impl(cold, topology.facet_count, {}, 0u, false,
                    batch_budget, batch.proof, batch.report, true);
                if (batch.result != Result::Success) return;
                if (batch.proof.plan_hash == 0u || surface_paint_compatibility_plan_hash(batch.proof) != batch.proof.plan_hash) {
                    batch.result = Result::PlanMismatch; return;
                }
                batch.cold_built = true;
                if (batch.proof.facets.size() != cold_facet_index) { batch.result = Result::PlanMismatch; return; }
                for (size_t i = 0u; i < batch.hybrid_mask.size(); ++i)
                    batch.hybrid_mask[i] |= batch.proof.used_state_mask[i];
                // The verified coarse edge indices are ordered by facet, so
                // root stitch counts require one forward sweep, not a map.
                size_t root_index = 0u, scanned_stitches = 0u;
                for (const auto& stitch : batch.proof.internal_stitches) {
                    if ((scanned_stitches++ & 4095u) == 0u && stopped()) { batch.result = Result::PendingWork; return; }
                    if (stitch.coarse_edge_index >= batch.proof.leaf_edges.size()) { batch.result = Result::PlanMismatch; return; }
                    const auto node = batch.proof.leaf_edges[stitch.coarse_edge_index].leaf_node_index;
                    if (node >= batch.proof.nodes.size()) { batch.result = Result::PlanMismatch; return; }
                    const auto facet = batch.proof.nodes[node].key.facet_id;
                    while (root_index < batch.hybrid_roots.size() && snapshot.nodes[batch.hybrid_roots[root_index].begin].key.facet_id < facet)
                        ++root_index;
                    if (root_index == batch.hybrid_roots.size() || batch.hybrid_roots[root_index].cached ||
                        snapshot.nodes[batch.hybrid_roots[root_index].begin].key.facet_id != facet) {
                        batch.result = Result::PlanMismatch; return;
                    }
                    ++batch.hybrid_roots[root_index].stitches;
                }
                batch.hybrid_stitches += batch.proof.internal_stitches.size();
                const uint64_t cold_required_bytes = batch.report.required.total_accounted_bytes;
                batch.report.required = canonical_usage();
                if (cold_required_bytes > batch.report.required.total_accounted_bytes) { batch.result = Result::PlanMismatch; return; }
                if (!within_budget(batch.report.required, batch_budget)) { batch.result = Result::BudgetExceeded; return; }
            }
            // Hash canonical compact slices, identical for cold and hot roots.
            // No per-root reference builder or repeated cold input hash runs.
            const auto expected_mask = batch.hybrid_mask;
            batch.hybrid_mask = {};
            for (auto& root : batch.hybrid_roots) {
                if (stopped()) { batch.result = Result::PendingWork; return; }
                const auto& facet = root.cached ? root.cached->facets[0] : batch.proof.facets[root.cold_facet_index];
                if (facet.facet_id != snapshot.nodes[root.begin].key.facet_id ||
                    (!root.cached && (facet.first_selector_nibble > batch.proof.selector_nibbles.size() ||
                    facet.selector_nibble_count > batch.proof.selector_nibbles.size() - facet.first_selector_nibble))) {
                    batch.result = Result::PlanMismatch; return;
                }
                const auto* nibbles_data = root.cached ? root.cached->nibbles.get() :
                    batch.proof.selector_nibbles.data() + facet.first_selector_nibble;
                SurfacePaintCompatibilityStateMask mask{};
                root.proof_hash = compatibility_hybrid_root_hash(facet, nibbles_data, root.stitches, mask, cancel, work);
                if (root.proof_hash == 0u) { batch.result = stopped() ? Result::PendingWork : Result::PlanMismatch; return; }
                if (root.cached && mask != root.cached->state_mask) { batch.result = Result::PlanMismatch; return; }
                for (size_t i = 0u; i < batch.hybrid_mask.size(); ++i) batch.hybrid_mask[i] |= mask[i];
                // Sparse large scans favor expensive roots. Warming can still
                // retain any root; avoid thousands of tiny mandatory entries
                // whose allocation/lock cost exceeds their next proof savings.
                if (cache && !root.cached && root.end - root.begin > 1u &&
                    (snapshot.nodes.size() <= target_nodes || root.end - root.begin >= 64u) &&
                    SurfacePaintCompatibilityFragmentCacheAccess::can_remember_fragment(*cache, cache_limit,
                        root.end - root.begin, 1u, size_t(facet.selector_nibble_count))) {
                    // Retention remains compatible with standalone v6 root
                    // proofs. This extra input digest runs only for admission.
                    const auto retained_proof_hash = compatibility_root_fragment_hash(snapshot, topology.facet_count,
                        root.begin, root.end, &facet, 1u, nibbles_data, size_t(facet.selector_nibble_count), mask, root.stitches, cancel, work);
                    if (retained_proof_hash == 0u) { batch.result = Result::PendingWork; return; }
                    const auto root_usage = make_usage(1u, root.end - root.begin, facet.leaf_count,
                        saturating_multiply(facet.leaf_count, 3u), root.stitches, facet.selector_nibble_count,
                        0u, saturating_multiply(facet.leaf_count, 512u));
                    SurfacePaintCompatibilityFragmentCacheAccess::remember_fragment(*cache, cache_limit,
                        snapshot, topology.facet_count, root.begin, root.end, &facet, 1u, nibbles_data,
                        size_t(facet.selector_nibble_count), facet.leaf_count, root.stitches, root_usage, mask,
                        retained_proof_hash, false, cancel, work);
                }
            }
            if (batch.hybrid_mask != expected_mask) { batch.result = Result::PlanMismatch; return; }
            batch.result = Result::Success;
        };
        const auto build_batch = [&](Batch& batch, uint64_t allowance) {
            batch.report = {};
            batch.result = Result::PendingWork;
            batch.cached.reset(); batch.uniform = false; batch.uniform_mask = {};
            if (stopped()) return;
            if (batch.range_bytes > allowance || batch.range_bytes >= workspace_limit) {
                batch.report.required.total_accounted_bytes = 0u;
                batch.report.first_failed_key = snapshot.nodes[batch.begin].key;
                batch.result = Result::BudgetExceeded;
                return;
            }
            auto batch_budget = budget;
            batch_budget.max_accounted_bytes = allowance - batch.range_bytes;
            if (hybrid) { build_hybrid_batch(batch, batch_budget); return; }
            if (root_fragments && batch.end - batch.begin == 1u) {
                const auto& node = snapshot.nodes[batch.begin];
                batch.uniform = true;
                batch.uniform_nibble_count = compatibility_uniform_root_nibbles(node.state, batch.uniform_nibbles.data());
                const auto code = selector_state_code(node.state);
                batch.uniform_mask[code / 32u] |= uint32_t{1u} << (code % 32u);
                batch.uniform_facet = {};
                batch.uniform_facet.facet_id = node.key.facet_id;
                batch.uniform_facet.selector_nibble_count = batch.uniform_nibble_count;
                batch.uniform_facet.leaf_count = 1u;
                batch.report.required = make_usage(1u, 1u, 1u, 3u, 0u, batch.uniform_nibble_count);
                batch.result = within_budget(batch.report.required, batch_budget) ? Result::Success : Result::BudgetExceeded;
                batch.root_proof_hash = compatibility_root_fragment_hash(snapshot, topology.facet_count,
                    batch.begin, batch.end, &batch.uniform_facet, 1u, batch.uniform_nibbles.data(),
                    batch.uniform_nibble_count, batch.uniform_mask, 0u);
                return;
            }
            if (root_fragments && cache) {
                batch.cached = SurfacePaintCompatibilityFragmentCacheAccess::find(*cache, snapshot,
                    topology.facet_count, batch.begin, batch.end, cancel, work);
                if (batch.cached) {
                    batch.report.required = batch.cached->usage;
                    batch.root_proof_hash = batch.cached->proof_hash;
                    batch.result = within_budget(batch.report.required, batch_budget) ? Result::Success : Result::BudgetExceeded;
                    return;
                }
                if (stopped()) return;
            }
            SurfacePaintHierarchySnapshot input;
            // Only intersecting immutable blocks are shared; node payloads
            // and the model-sized directory are never copied into each lane.
            input.nodes.insert(input.nodes.end(), snapshot.nodes.begin() + batch.begin,
                snapshot.nodes.begin() + batch.end);
            // Complete facet ranges preserve the immutable snapshot's exact
            // structural proof. This private qualification cannot be supplied
            // through any public snapshot/materialization entry point.
            batch.result = build_compatibility_materialization_impl(
                input, topology.facet_count, {}, 0u, false, batch_budget,
                batch.proof, batch.report, true);
            // Hash the private proof on its producing lane too. Ordered merge
            // below retains the same v5 hash and grammar as serial execution.
            if (batch.result == Result::Success && (batch.proof.plan_hash == 0u ||
                surface_paint_compatibility_plan_hash(batch.proof) != batch.proof.plan_hash))
                batch.result = Result::PlanMismatch;
            if (root_fragments && batch.result == Result::Success) {
                batch.root_proof_hash = compatibility_root_fragment_hash(snapshot, topology.facet_count,
                    batch.begin, batch.end, batch.proof.facets.data(), batch.proof.facets.size(),
                    batch.proof.selector_nibbles.data(), batch.proof.selector_nibbles.size(),
                    batch.proof.used_state_mask, batch.proof.internal_stitches.size(), cancel, work);
                if (batch.root_proof_hash == 0u) { batch.result = Result::PendingWork; return; }
                if (cache) SurfacePaintCompatibilityFragmentCacheAccess::remember(*cache, cache_limit,
                    snapshot, topology.facet_count, batch.begin, batch.end, batch.proof, batch.report,
                    batch.root_proof_hash, false, cancel, work);
            }
        };
        const auto append_batch = [&](const Batch& batch) -> Result {
            const auto& proof = batch.proof;
            report.peak_batch_bytes = std::max(report.peak_batch_bytes,
                saturating_add(batch.range_bytes, batch.report.required.total_accounted_bytes));
            // Canonical accounting describes the minimum serial workspace,
            // so a plan built on another CPU/budget still hashes identically.
            report.peak_scratch_bytes = report.peak_batch_bytes;
            report.required.total_accounted_bytes = saturating_add(output_bytes, report.peak_batch_bytes);
            if (batch.result != Result::Success) {
                report.streamed_workspace_exceeded = batch.result == Result::BudgetExceeded &&
                    (batch.range_bytes >= workspace_limit || report.peak_batch_bytes > workspace_limit);
                report.first_failed_key = batch.report.first_failed_key;
                report.first_failed_edge_index = batch.report.first_failed_edge_index;
                return batch.result;
            }
            ++report.streamed_snapshot_validation_reused_batches;
            ++report.streamed_linear_link_batches;
            report.node_link_resolve_us = saturating_add(
                report.node_link_resolve_us, batch.report.node_link_resolve_us);
            const uint64_t stitches = hybrid ? batch.hybrid_stitches : batch.cached ? batch.cached->stitch_count :
                batch.uniform ? 0u : proof.internal_stitches.size();
            internal_stitches = saturating_add(internal_stitches, stitches);
            report.required.stitch_pairs = saturating_add(seam_bound, internal_stitches);
            if (!within_budget(report.required, budget)) return Result::BudgetExceeded;
            if (hybrid) {
                fnv1a_append_integer(candidate.streamed_proof_hash, uint64_t(batch.begin));
                fnv1a_append_integer(candidate.streamed_proof_hash, uint64_t(batch.end));
                fnv1a_append_integer(candidate.streamed_proof_hash, uint64_t(batch.hybrid_roots.size()));
                for (const auto& root : batch.hybrid_roots) {
                    if (stopped()) return Result::PendingWork;
                    const auto* facet = root.cached ? root.cached->facets.get() : &proof.facets[root.cold_facet_index];
                    const auto* data = root.cached ? root.cached->nibbles.get() :
                        proof.selector_nibbles.data() + facet->first_selector_nibble;
                    fnv1a_append_integer(candidate.streamed_proof_hash, facet->facet_id);
                    fnv1a_append_integer(candidate.streamed_proof_hash, root.proof_hash);
                    auto relocated = *facet;
                    relocated.root_node_index = kSurfacePaintCompatibilityInvalidIndex;
                    relocated.first_selector_nibble = candidate.selector_nibbles.size();
                    candidate.facets.push_back(relocated);
                    // Merge may include a large root: pause/cancel between
                    // bounded copies rather than one uninterruptible insert.
                    for (size_t offset = 0u; offset < facet->selector_nibble_count;) {
                        if (stopped()) return Result::PendingWork;
                        const size_t size = std::min(size_t(4096u), size_t(facet->selector_nibble_count) - offset);
                        candidate.selector_nibbles.insert(candidate.selector_nibbles.end(), data + offset, data + offset + size);
                        offset += size;
                    }
                    if (root.cached) {
                        ++report.streamed_cache_reused_batches;
                        report.streamed_cache_reused_nodes += root.end - root.begin;
                    }
                }
                for (size_t i = 0u; i < candidate.used_state_mask.size(); ++i)
                    candidate.used_state_mask[i] |= batch.hybrid_mask[i];
                seen_nodes += batch.end - batch.begin; seen_leaves += batch.report.required.leaves;
                ++report.streamed_batches;
                report.streamed_cold_batches += batch.cold_built;
                report.streamed_cold_nodes += batch.cold_nodes;
                return Result::Success;
            }
            if (root_fragments) {
                fnv1a_append_integer(candidate.streamed_proof_hash, snapshot.nodes[batch.begin].key.facet_id);
                fnv1a_append_integer(candidate.streamed_proof_hash, batch.root_proof_hash);
            } else {
                fnv1a_append_integer(candidate.streamed_proof_hash, uint64_t(batch.begin));
                fnv1a_append_integer(candidate.streamed_proof_hash, uint64_t(batch.end));
                fnv1a_append_integer(candidate.streamed_proof_hash, proof.plan_hash);
            }
            const auto nibble_base = candidate.selector_nibbles.size();
            const auto* facets_data = batch.cached ? batch.cached->facets.get() :
                batch.uniform ? &batch.uniform_facet : proof.facets.data();
            const size_t facet_size = batch.cached ? size_t(batch.cached->facet_size) :
                batch.uniform ? 1u : proof.facets.size();
            const auto* nibble_data = batch.cached ? batch.cached->nibbles.get() :
                batch.uniform ? batch.uniform_nibbles.data() : proof.selector_nibbles.data();
            const size_t nibble_size = batch.cached ? size_t(batch.cached->nibble_size) :
                batch.uniform ? batch.uniform_nibble_count : proof.selector_nibbles.size();
            for (size_t i = 0u; i < facet_size; ++i) {
                auto facet = facets_data[i];
                facet.root_node_index = kSurfacePaintCompatibilityInvalidIndex;
                facet.first_selector_nibble += nibble_base;
                candidate.facets.push_back(facet);
            }
            candidate.selector_nibbles.insert(candidate.selector_nibbles.end(),
                nibble_data, nibble_data + nibble_size);
            const auto& state_mask = batch.cached ? batch.cached->state_mask :
                batch.uniform ? batch.uniform_mask : proof.used_state_mask;
            for (size_t i = 0u; i < candidate.used_state_mask.size(); ++i)
                candidate.used_state_mask[i] |= state_mask[i];
            seen_nodes += batch.end - batch.begin;
            seen_leaves += batch.cached ? batch.cached->leaf_count : batch.uniform ? 1u : proof.leaf_node_indices.size();
            if (batch.cached) {
                ++report.streamed_cache_reused_batches;
                report.streamed_cache_reused_nodes += batch.cached->node_count;
            }
            ++report.streamed_batches;
            return Result::Success;
        };
        while (begin < snapshot.nodes.size()) {
            if (stopped()) return reject(Result::PendingWork);
            size_t count = 0u;
            const size_t wave_width = parallel_enabled ? width : 1u;
            while (count < wave_width && begin < snapshot.nodes.size()) {
                auto& batch = batches[count++];
                batch.begin = begin;
                batch.source_root_count = 0u;
                auto cursor = snapshot.nodes.begin() + begin;
                do {
                    ++batch.source_root_count;
                    const auto facet = cursor->key.facet_id;
                    do {
                        ++begin; ++cursor;
                        if ((begin & 4095u) == 0u && stopped()) return reject(Result::PendingWork);
                    } while (cursor != snapshot.nodes.end() && cursor->key.facet_id == facet);
                } while ((!root_fragments || hybrid) && begin < snapshot.nodes.size() && begin - batch.begin < target_nodes);
                batch.end = begin;
                report.largest_batch_nodes = std::max(report.largest_batch_nodes, uint64_t(batch.end - batch.begin));
                // Cold range-view span growth uses the original v5 reservation.
                // The exact root directory is charged from source counts, so
                // accounting stays identical for hot and cold cache shapes.
                batch.range_bytes = saturating_add(hybrid ? 512u : 256u,
                    saturating_multiply(batch.end - batch.begin, 128u));
                if (hybrid) batch.range_bytes = saturating_add(batch.range_bytes,
                    saturating_multiply(batch.source_root_count, 128u));
            }
            bool retry_serial = false;
            const bool parallel_wave = count > 1u && (!root_fragments ||
                std::any_of(batches.begin(), batches.begin() + count,
                    [](const Batch& batch) { return batch.end - batch.begin > 1u; }));
            if (parallel_wave) {
                const uint64_t allowance = available_workspace / count;
                report.peak_concurrent_workspace_budget_bytes = std::max(
                    report.peak_concurrent_workspace_budget_bytes, allowance * count);
                report.streamed_parallel_width = std::max(report.streamed_parallel_width, uint32_t(count));
                report.streamed_parallel_batches += count;
                // Nested reference-builder parallel work stays in this arena;
                // no global TBB setting or foreground scheduling is changed.
                batch_arena.execute([&] {
                    tbb::parallel_for(size_t(0u), count, [&](size_t i) {
                        try { build_batch(batches[i], allowance); }
                        catch (const std::bad_alloc&) { batches[i].result = Result::BudgetExceeded; }
                    });
                }); // Joins every lane before cancellation, merge or fallback.
                if (stopped()) return reject(Result::PendingWork);
                for (size_t i = 0u; i < count; ++i)
                    retry_serial |= batches[i].result == Result::BudgetExceeded;
                if (retry_serial) {
                    // Discard even successful peers before retrying. Otherwise
                    // their retained expanded arrays could exceed the budget.
                    for (auto& batch : batches) {
                        batch.proof = {}; batch.cached.reset();
                        std::vector<HybridRoot>().swap(batch.hybrid_roots);
                    }
                    report.streamed_serial_retry_batches += count;
                    parallel_enabled = false; // Do not repeat a failed speculation every wave.
                }
            }
            for (size_t i = 0u; i < count; ++i) {
                if (stopped()) return reject(Result::PendingWork);
                auto& batch = batches[i];
                if (!parallel_wave || retry_serial) {
                    report.streamed_parallel_width = std::max(report.streamed_parallel_width, uint32_t(1u));
                    // Preserve the caller's arena limit for the reference
                    // builder's nested parallel work, including width one.
                    batch_arena.execute([&] { build_batch(batch, available_workspace); });
                }
                const auto result = append_batch(batch);
                if (result != Result::Success) return reject(result);
                batch.proof = {}; // Release before reusing this lane or serial retrying a peer.
                batch.cached.reset();
                std::vector<HybridRoot>().swap(batch.hybrid_roots);
            }
        }
        if (stopped()) return reject(Result::PendingWork);
        if (candidate.facets.size() != roots || candidate.selector_nibbles.size() != nibbles ||
            seen_nodes != snapshot.nodes.size() || seen_leaves != leaves)
            return reject(Result::PlanMismatch);

        // Every batch checked internal coverage and all three root-edge
        // partitions. Reciprocal t -> t or 1-t maps preserve these partitions:
        // the common refinement covers each side exactly, including neighbors
        // in another batch and omitted uniform Unpainted roots. No precision,
        // child permutation or T-junction requirement is weakened. The strict
        // TriangleSelector consumer reconstructs that refinement from its tree.
        candidate.memory_usage = report.required;
        candidate.plan_hash = surface_paint_compatibility_plan_hash(candidate);
        report.expected_plan_hash = report.actual_plan_hash = candidate.plan_hash;
        report.result = Result::Success;
        if (cache) report.streamed_cache_retained_bytes = cache->stats().charged_bytes;
        out_plan = std::move(candidate);
        out_report = report;
        return Result::Success;
    } catch (const std::bad_alloc&) { return reject(Result::BudgetExceeded); }
}

SurfacePaintCompatibilityResult surface_paint_build_streamed_compatibility_materialization(
    const SurfacePaintHierarchySnapshot& snapshot,
    const SurfacePaintCanonicalCompatibilityTopology& topology,
    const SurfacePaintCompatibilityBudget& budget,
    SurfacePaintCompatibilityMaterializationPlan& out_plan,
    SurfacePaintCompatibilityBuildReport& out_report,
    const std::atomic<bool>* cancel,
    uint32_t max_parallel_batches,
    SurfacePaintCompatibilityFragmentCache* cache,
    const SurfacePaintBackgroundWorkControl* work)
{
    return build_streamed_compatibility_materialization_impl(
        snapshot, topology, budget, out_plan, out_report, cancel, max_parallel_batches, nullptr,
        cache, work, cache != nullptr, cache != nullptr);
}

SurfacePaintCompatibilityResult surface_paint_build_streamed_compatibility_materialization(
    const SurfacePaintSparseStructuralSnapshotReceipt& receipt,
    const SurfacePaintCanonicalCompatibilityTopology& topology,
    const SurfacePaintCompatibilityBudget& budget,
    SurfacePaintCompatibilityMaterializationPlan& out_plan,
    SurfacePaintCompatibilityBuildReport& out_report,
    const std::atomic<bool>* cancel,
    uint32_t max_parallel_batches,
    SurfacePaintCompatibilityFragmentCache* cache,
    const SurfacePaintBackgroundWorkControl* work)
{
    if (cancel && cancel->load(std::memory_order_relaxed)) {
        out_report = {};
        return fail(SurfacePaintCompatibilityResult::PendingWork, out_report);
    }
    if (!receipt.valid()) {
        out_report = {};
        return fail(SurfacePaintCompatibilityResult::InvalidSnapshot, out_report);
    }
    return build_streamed_compatibility_materialization_impl(
        receipt.snapshot(), topology, budget, out_plan, out_report, cancel, max_parallel_batches, &receipt,
        cache, work, cache != nullptr, cache != nullptr);
}

SurfacePaintCompatibilityResult surface_paint_warm_compatibility_root_cache(
    const SurfacePaintHierarchySnapshot& snapshot, uint32_t facet_count,
    const SurfacePaintCompatibilityBudget& budget, SurfacePaintCompatibilityFragmentCache& cache,
    SurfacePaintCompatibilityBuildReport& out_report, const std::atomic<bool>* cancel,
    const SurfacePaintBackgroundWorkControl* work, bool allow_eviction)
{
    using Result = SurfacePaintCompatibilityResult;
    using Outcome = SurfacePaintCompatibilityRootWarmOutcome;
    SurfacePaintCompatibilityBuildReport report;
    SurfacePaintCompatibilityFragmentCacheAuditReport audit;
    SurfacePaintCompatibilityRootWarmReport warm;
    warm.calls = 1u; warm.current_nodes = snapshot.nodes.size();
    if (!snapshot.nodes.empty()) {
        warm.facet = snapshot.nodes.front().key.facet_id;
        warm.uniform_calls = snapshot.nodes.front().kind == SurfacePaintHierarchyNodeKind::Uniform ? 1u : 0u;
        warm.mixed_calls = snapshot.nodes.front().kind == SurfacePaintHierarchyNodeKind::Mixed ? 1u : 0u;
    }
    const auto stopped = [&] { return (cancel && cancel->load(std::memory_order_relaxed)) ||
        (work && !work->wait(cancel)); };
    const auto finish = [&](Result result) {
        if (result == Result::PendingWork) { warm.outcome = Outcome::Cancelled; warm.cancelled = true; }
        else if (result == Result::InvalidInput) warm.outcome = Outcome::InvalidInput;
        else if (result == Result::InvalidSnapshot) warm.outcome = Outcome::InvalidSnapshot;
        else if (result == Result::BudgetExceeded) warm.outcome = Outcome::ProofBudgetRejected;
        else if (result == Result::PlanMismatch) warm.outcome = Outcome::ProofMismatch;
        else if (result != Result::Success) warm.outcome = Outcome::ProofRejected;
        // The reference builder replaces report, including on failure. Keep
        // these actual single-call events independently of that replacement
        // and independently of concurrently changing cache telemetry.
        report.root_warm = warm; report.cache_audit = audit;
        report.streamed_cache_retained_bytes = cache.stats().charged_bytes;
        report.result = result; out_report = report; return result;
    };
    if (stopped()) return finish(Result::PendingWork);
    if (facet_count == 0u || facet_count > uint32_t(INT_MAX) || snapshot.nodes.empty() ||
        snapshot.default_state != SurfacePaintState::Unpainted ||
        snapshot.nodes.front().key.level != 0u || snapshot.nodes.front().key.facet_id >= facet_count ||
        snapshot.nodes.back().key.facet_id != snapshot.nodes.front().key.facet_id)
        return finish(Result::InvalidInput);
    if (!surface_paint_hierarchy_snapshot_is_valid(snapshot)) return finish(Result::InvalidSnapshot);
    report.source_node_count = snapshot.nodes.size();
    audit = SurfacePaintCompatibilityFragmentCacheAccess::audit(cache, snapshot,
        facet_count, true, true, cancel, work);
    report.cache_audit = audit;
    if (audit.cancelled || stopped()) return finish(Result::PendingWork);
    if (snapshot.nodes.size() == 1u) {
        warm.outcome = Outcome::UniformNoRetention;
        std::array<uint8_t, 64u> nibbles;
        const size_t count = compatibility_uniform_root_nibbles(snapshot.nodes.front().state, nibbles.data());
        report.required = make_usage(1u, 1u, 1u, 3u, 0u, count);
        return finish(within_budget(report.required, budget) ? Result::Success : Result::BudgetExceeded);
    }
    // The caller reserves the shared persistent cache beside its per-root
    // scratch budget. Warming must not shrink useful previously retained
    // entries to the size of this one root's scratch allowance.
    const uint64_t cache_limit = cache.stats().limit_bytes;
    auto proof_budget = budget;
    if (auto existing = SurfacePaintCompatibilityFragmentCacheAccess::find(cache, snapshot,
            facet_count, 0u, snapshot.nodes.size(), cancel, work)) {
        report.required = existing->usage;
        report.streamed_cache_reused_batches = 1u;
        report.streamed_cache_reused_nodes = existing->node_count;
        warm.outcome = Outcome::ExactReused;
        warm.exact_reused_roots = 1u; warm.exact_reused_nodes = existing->node_count;
        return finish(within_budget(report.required, proof_budget) ? Result::Success : Result::BudgetExceeded);
    }
    if (stopped()) return finish(Result::PendingWork);
    try {
        SurfacePaintCompatibilityMaterializationPlan proof;
        // Warming is optional background work. Its nested proof construction
        // must not escape the single-worker allowance into the global pool.
        tbb::task_arena warm_arena(1);
        const auto result = warm_arena.execute([&] {
            return build_compatibility_materialization_impl(snapshot, facet_count, {}, 0u, false,
                proof_budget, proof, report, true);
        });
        report.cache_audit = audit; // The reference builder replaces its report.
        if (result != Result::Success) return finish(result);
        if (proof.plan_hash == 0u || surface_paint_compatibility_plan_hash(proof) != proof.plan_hash)
            return finish(Result::PlanMismatch);
        const auto hash = compatibility_root_fragment_hash(snapshot, facet_count, 0u, snapshot.nodes.size(),
            proof.facets.data(), proof.facets.size(), proof.selector_nibbles.data(), proof.selector_nibbles.size(),
            proof.used_state_mask, proof.internal_stitches.size(), cancel, work);
        if (hash == 0u) return finish(Result::PendingWork);
        SurfacePaintCompatibilityFragmentCacheAccess::remember(cache, cache_limit, snapshot, facet_count,
            0u, snapshot.nodes.size(), proof, report, hash, allow_eviction, cancel, work, &warm);
        // A complete immutable fragment remains useful even if supersession
        // arrives just before this worker reports its cancelled envelope.
        return finish(stopped() ? Result::PendingWork : Result::Success);
    } catch (const std::bad_alloc&) { return finish(Result::BudgetExceeded); }
}
