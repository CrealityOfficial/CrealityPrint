// Included by test_streamed_compatibility.cpp inside its private namespace.
void incremental_root_fragments()
{
    constexpr uint32_t facets = 49u;
    const auto unlimited = SurfacePaintCompatibilityBudget::unlimited();
    std::vector<SurfacePaintHierarchyNodeSnapshot> nodes;
    for (uint32_t facet = 0u; facet + 1u < facets; ++facet)
        add_tree(nodes, surface_paint_root_cell_key(facet), 1u);
    for (auto& node : nodes)
        if (node.key.facet_id != 0u && node.state == static_cast<SurfacePaintState>(63u))
            node.state = static_cast<SurfacePaintState>(4u);
    std::sort(nodes.begin(), nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    SurfacePaintHierarchySnapshot snapshot;
    snapshot.nodes.assign(nodes.begin(), nodes.end());
    SurfacePaintCanonicalCompatibilityTopology canonical;
    SurfacePaintCompatibilityBuildReport report;
    check(surface_paint_build_canonical_compatibility_topology(topology(facets, true), canonical, report) == Result::Success,
        "incremental topology");
    SurfacePaintCompatibilityFragmentCache cache, no_retention(0u);
    SurfacePaintHierarchySnapshot root;
    root.nodes.insert(root.nodes.end(), snapshot.nodes.begin(), snapshot.nodes.begin() + 5u);
    check(surface_paint_warm_compatibility_root_cache(root, facets, unlimited, cache, report) == Result::Success &&
        cache.stats().charged_bytes > 0u, "single-root warm did not retain an exact compact proof");
    SurfacePaintCompatibilityMaterializationPlan first, cold, legacy;
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, unlimited,
            first, report, nullptr, 1u, &cache) == Result::Success && report.streamed_cache_reused_batches == 1u &&
        first.plan_version == kSurfacePaintCompatibilityHybridPlanVersion,
        "single-root warm cannot be consumed by final conversion");
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, unlimited,
            cold, report, nullptr, 1u, &no_retention) == Result::Success && cold == first,
        "cache changed root proof or canonical accounting");
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, unlimited,
            legacy, report) == Result::Success && legacy.selector_nibbles == first.selector_nibbles &&
        legacy.used_state_mask == first.used_state_mask, "v7 changed existing v5 selector grammar");
    check(surface_paint_validate_compatibility_materialization(snapshot, canonical, first, report) == Result::Success,
        "v7 full validation must rebuild independently of cache");
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, unlimited,
            cold, report, nullptr, 4u, &cache) == Result::Success && cold == first &&
        report.streamed_cache_reused_batches == facets - 1u, "unchanged cross-revision roots were not reused");

    auto changed_nodes = nodes;
    for (auto& node : changed_nodes)
        if (node.state == static_cast<SurfacePaintState>(63u)) node.state = static_cast<SurfacePaintState>(4u);
    SurfacePaintHierarchySnapshot changed;
    changed.nodes.assign(changed_nodes.begin(), changed_nodes.end());
    SurfacePaintCompatibilityMaterializationPlan replacement;
    check(surface_paint_build_streamed_compatibility_materialization(changed, canonical, unlimited,
            replacement, report, nullptr, 1u, &cache) == Result::Success &&
        report.streamed_cache_reused_batches == facets - 2u &&
        (replacement.used_state_mask[63u / 32u] & (1u << (63u % 32u))) == 0u,
        "same-shape recolor reused changed input or retained erased state");
    check(surface_paint_build_streamed_compatibility_materialization(changed, canonical, unlimited,
            cold, report, nullptr, 1u, &no_retention) == Result::Success && cold == replacement,
        "exact recolor differs from uncached root reference");

    std::vector<SurfacePaintHierarchyNodeSnapshot> reshaped_nodes;
    add_tree(reshaped_nodes, surface_paint_root_cell_key(0u), 3u);
    for (const auto& node : changed_nodes) if (node.key.facet_id != 0u) reshaped_nodes.push_back(node);
    std::sort(reshaped_nodes.begin(), reshaped_nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    SurfacePaintHierarchySnapshot reshaped;
    reshaped.nodes.assign(reshaped_nodes.begin(), reshaped_nodes.end());
    SurfacePaintCompatibilityMaterializationPlan branch;
    check(surface_paint_build_streamed_compatibility_materialization(reshaped, canonical, unlimited,
            branch, report, nullptr, 1u, &cache) == Result::Success && report.streamed_cache_reused_batches == facets - 2u,
        "early root split invalidated unrelated later roots");
    check(surface_paint_build_streamed_compatibility_materialization(reshaped, canonical, unlimited,
            cold, report, nullptr, 1u, &no_retention) == Result::Success && cold == branch,
        "root size change failed to relocate later nibble offsets");
    TriangleSelector::TriangleSplittingData a, b;
    check(surface_paint_materialize_triangle_splitting_data_verified(branch, a, report) == Result::Success &&
        surface_paint_build_streamed_compatibility_materialization(reshaped, canonical, unlimited, legacy, report) == Result::Success &&
        surface_paint_materialize_triangle_splitting_data_verified(legacy, b, report) == Result::Success && a == b,
        "v7 packed annotation differs from v5 after refinement");

    SurfacePaintHierarchySnapshot cleared;
    check(surface_paint_build_streamed_compatibility_materialization(cleared, canonical, unlimited,
            cold, report, nullptr, 1u, &cache) == Result::Success && cold.facets.empty() &&
        cold.selector_nibbles.empty() && cold.used_state_mask == SurfacePaintCompatibilityStateMask{},
        "ClearAll replayed old cached roots");
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, unlimited,
            cold, report, nullptr, 1u, &cache) == Result::Success && cold == first &&
        report.streamed_cache_reused_batches == 0u &&
        surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, unlimited,
            cold, report, nullptr, 1u, &cache) == Result::Success && cold == first &&
        report.streamed_cache_reused_batches == facets - 1u, "Undo/new branch could not safely rewarm retired fragments");
    auto corrupt = cold;
    corrupt.streamed_proof_hash ^= 1u;
    corrupt.plan_hash = surface_paint_compatibility_plan_hash(corrupt);
    check(surface_paint_validate_compatibility_materialization(snapshot, canonical, corrupt, report) == Result::PlanMismatch,
        "rehashed v7 root proof bypassed full validation");
    SurfacePaintCompatibilityBarrierRequest request;
    request.volume_id = 7u; request.mesh_revision = request.domain_revision = request.commit_revision = 1u;
    request.store_logical_hash = request.expected_hierarchy_hash = cold.source_hierarchy_hash;
    request.committed_snapshot_published = true; request.has_pending_work = false;
    SurfacePaintCompatibilityBarrierToken token;
    check(surface_paint_make_compatibility_barrier_token(request, cold, token) == Result::Success, "v7 barrier rejected");
    const auto retained = cache.stats().charged_bytes;
    std::atomic<bool> cancel{true};
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, unlimited,
            cold, report, &cancel, 1u, &cache) == Result::PendingWork && cold == first &&
        cache.stats().charged_bytes == retained, "cancelled envelope destroyed useful fragments or replaced output");
    auto invalid = root;
    std::vector<SurfacePaintHierarchyNodeSnapshot> broken(root.nodes.begin(), root.nodes.end());
    broken.pop_back(); invalid.nodes.assign(broken.begin(), broken.end());
    check(surface_paint_warm_compatibility_root_cache(invalid, facets, unlimited, cache, report) == Result::InvalidSnapshot &&
        cache.stats().charged_bytes == retained, "invalid warm polluted exact proofs");
    SurfacePaintCompatibilityMaterializationPlan root_proof;
    check(surface_paint_build_compatibility_materialization(root, facets, unlimited, root_proof, report) == Result::Success,
        "warm proof budget reference");
    auto root_budget = unlimited;
    root_budget.max_accounted_bytes = report.required.total_accounted_bytes;
    check(surface_paint_warm_compatibility_root_cache(root, facets, root_budget, cache, report) == Result::Success &&
        cache.stats().charged_bytes == retained, "one-root scratch budget shrank previously retained cache");
    --root_budget.max_accounted_bytes;
    check(surface_paint_warm_compatibility_root_cache(root, facets, root_budget, cache, report) == Result::BudgetExceeded &&
        cache.stats().charged_bytes == retained, "cached proof bypassed exact warm scratch admission");

    // More roots than fit must still reuse the resident prefix. Unrestricted
    // scan insertion/eviction would produce zero hits on every repeated scan.
    SurfacePaintCompatibilityFragmentCache tiny(4096u);
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, unlimited,
            cold, report, nullptr, 1u, &tiny) == Result::Success && cold == first &&
        tiny.stats().charged_bytes <= 4096u, "tiny cache exceeded retained input/output quota");
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, unlimited,
            cold, report, nullptr, 1u, &tiny) == Result::Success && cold == first &&
        report.streamed_cache_reused_batches > 0u && report.streamed_cache_reused_batches < facets - 1u,
        "sequential scan thrashed bounded cache");
    SurfacePaintCompatibilityFragmentCache pressure;
    const auto ledger = surface_paint_host_memory().stats();
    const auto previous_rejections = surface_paint_host_memory_thread_rejections();
    surface_paint_host_memory().set_limit(ledger.used_bytes);
    const auto optional = surface_paint_warm_compatibility_root_cache(root, facets, unlimited, pressure, report);
    surface_paint_host_memory().set_limit(ledger.limit_bytes);
    check(optional == Result::Success && pressure.stats().charged_bytes == 0u &&
        report.root_warm.calls == 1u && report.root_warm.mixed_calls == 1u &&
        report.root_warm.outcome == SurfacePaintCompatibilityRootWarmOutcome::MemoryRejected &&
        report.root_warm.stored_roots == 0u && report.root_warm.exact_reused_roots == 0u &&
        surface_paint_host_memory_thread_rejections() == previous_rejections,
        "optional retention pressure poisoned materialization admission");

    std::atomic<bool> healthy{true};
    std::vector<std::thread> workers;
    for (unsigned i = 0u; i < 4u; ++i) workers.emplace_back([&] {
        try {
            for (unsigned pass = 0u; pass < 4u; ++pass) {
                SurfacePaintCompatibilityBuildReport own_report;
                SurfacePaintCompatibilityMaterializationPlan own_plan;
                if (surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, unlimited,
                        own_plan, own_report, nullptr, 1u, &tiny) != Result::Success || own_plan != first ||
                    tiny.stats().charged_bytes > tiny.stats().limit_bytes ||
                    tiny.stats().process_charged_bytes > (32ull << 20)) healthy.store(false);
                tiny.clear();
            }
        } catch (...) { healthy.store(false); }
    });
    for (auto& worker : workers) worker.join();
    check(healthy.load(), "concurrent leases/eviction changed proof or exceeded cache budget");
    cache.clear(); tiny.clear();
    check(cache.stats().charged_bytes == 0u && tiny.stats().charged_bytes == 0u,
        "last worker lease did not release input/output charges");
}

void incremental_root_fragment_selection()
{
    constexpr uint32_t facets = 129u;
    std::vector<SurfacePaintHierarchyNodeSnapshot> nodes;
    for (uint32_t facet = 0u; facet + 1u < facets; ++facet)
        add_tree(nodes, surface_paint_root_cell_key(facet), 1u);
    std::sort(nodes.begin(), nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    SurfacePaintHierarchySnapshot snapshot; snapshot.nodes.assign(nodes.begin(), nodes.end());
    SurfacePaintCompatibilityFragmentCache cache, tiny(4096u);
    check(!surface_paint_compatibility_fragment_cache_worthwhile(snapshot, facets, cache),
        "cold large input selected per-root conversion");
    SurfacePaintSparseStructuralSnapshotReceipt receipt, invalid;
    check(SurfacePaintSparseStructuralSnapshotReceipt::validate(snapshot, receipt) &&
        !surface_paint_compatibility_fragment_cache_worthwhile(invalid, facets, cache), "selection receipt validation");
    SurfacePaintCanonicalCompatibilityTopology canonical;
    SurfacePaintCompatibilityBuildReport report;
    check(surface_paint_build_canonical_compatibility_topology(topology(facets, true), canonical, report) == Result::Success,
        "selection topology");
    SurfacePaintCompatibilityMaterializationPlan plan;
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical,
        SurfacePaintCompatibilityBudget::unlimited(), plan, report, nullptr, 1u, &cache) == Result::Success &&
        surface_paint_compatibility_fragment_cache_worthwhile(snapshot, facets, cache) &&
        surface_paint_compatibility_fragment_cache_worthwhile(receipt, facets, cache),
        "warm exact samples did not enable root-fragment selection");
    check(!surface_paint_compatibility_fragment_cache_worthwhile(snapshot, facets + 1u, cache),
        "another facet-count scope qualified cache coverage");
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical,
        SurfacePaintCompatibilityBudget::unlimited(), plan, report, nullptr, 1u, &tiny) == Result::Success &&
        !surface_paint_compatibility_fragment_cache_worthwhile(snapshot, facets, tiny),
        "low-coverage retention selected expensive cold root conversion");
    auto changed = nodes;
    for (auto& node : changed) if (node.kind == SurfacePaintHierarchyNodeKind::Uniform)
        node.state = node.state == SurfacePaintState::Material2 ? SurfacePaintState::Material3 : SurfacePaintState::Material2;
    SurfacePaintHierarchySnapshot recolored; recolored.nodes.assign(changed.begin(), changed.end());
    check(!surface_paint_compatibility_fragment_cache_worthwhile(recolored, facets, cache),
        "coverage without matching sample values qualified cache selection");
    cache.clear();
    check(!surface_paint_compatibility_fragment_cache_worthwhile(snapshot, facets, cache), "clear left stale coverage metadata");
    SurfacePaintHierarchySnapshot small;
    small.nodes.insert(small.nodes.end(), snapshot.nodes.begin(), snapshot.nodes.begin() + 5u);
    check(surface_paint_compatibility_fragment_cache_worthwhile(small, facets, cache), "small input did not enable root fragments");
}

void incremental_root_fragment_process_budget()
{
    constexpr uint32_t facets = 45'001u;
    std::vector<SurfacePaintHierarchyNodeSnapshot> nodes;
    for (uint32_t facet = 0u; facet + 1u < facets; ++facet)
        add_tree(nodes, surface_paint_root_cell_key(facet), 1u);
    std::sort(nodes.begin(), nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    SurfacePaintHierarchySnapshot snapshot; snapshot.nodes.assign(nodes.begin(), nodes.end());
    SurfacePaintCanonicalCompatibilityTopology canonical;
    SurfacePaintCompatibilityBuildReport report;
    check(surface_paint_build_canonical_compatibility_topology(topology(facets, true), canonical, report) == Result::Success,
        "aggregate cache topology");
    SurfacePaintCompatibilityFragmentCache first_cache(20ull << 20), second_cache(20ull << 20);
    // Large mandatory scans favor expensive roots; explicit warming remains
    // able to retain any complete mixed root and exercise the global cap.
    for (auto* selected : {&first_cache, &second_cache}) {
        for (size_t begin = 0u; begin < snapshot.nodes.size(); begin += 5u) {
            SurfacePaintHierarchySnapshot root;
            root.nodes.insert(root.nodes.end(), snapshot.nodes.begin() + begin, snapshot.nodes.begin() + begin + 5u);
            const auto before = selected->stats().charged_bytes;
            check(surface_paint_warm_compatibility_root_cache(root, facets, SurfacePaintCompatibilityBudget::unlimited(),
                *selected, report) == Result::Success, "explicit aggregate quota warming");
            if (selected->stats().charged_bytes == before) break;
        }
    }
    SurfacePaintCompatibilityMaterializationPlan first, second;
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical,
            SurfacePaintCompatibilityBudget::unlimited(), first, report, nullptr, 1u, &first_cache) == Result::Success &&
        surface_paint_build_streamed_compatibility_materialization(snapshot, canonical,
            SurfacePaintCompatibilityBudget::unlimited(), second, report, nullptr, 1u, &second_cache) == Result::Success && first == second,
        "aggregate cache pressure changed exact root proof");
    const auto a = first_cache.stats(), b = second_cache.stats();
    check(a.charged_bytes > (19ull << 20) && a.charged_bytes <= (20ull << 20) && b.charged_bytes > 0u &&
        a.charged_bytes + b.charged_bytes <= (32ull << 20) &&
        a.process_charged_bytes == a.charged_bytes + b.charged_bytes,
        "independent cache instances exceeded one process retention ceiling");
    first_cache.clear(); second_cache.clear();
    check(first_cache.stats().process_charged_bytes == 0u, "process cache quota was not released");
}

void sparse_hybrid_root_fragments()
{
    constexpr uint32_t facets = 30'001u, hot_facet = 17'000u;
    std::vector<SurfacePaintHierarchyNodeSnapshot> nodes;
    for (uint32_t facet = 0u; facet + 1u < facets; ++facet) {
        if (facet == 26'002u) continue; // Legal omitted default root.
        if (facet == 26'000u || facet == 26'001u) {
            nodes.push_back({surface_paint_root_cell_key(facet), SurfacePaintHierarchyNodeKind::Uniform,
                facet == 26'000u ? static_cast<SurfacePaintState>(63u) : SurfacePaintState::Material2});
            continue;
        }
        add_tree(nodes, surface_paint_root_cell_key(facet), facet == hot_facet ? 5u :
            facet == 5000u ? 4u : facet == 21'000u ? 6u : 1u);
    }
    std::sort(nodes.begin(), nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    SurfacePaintHierarchySnapshot snapshot; snapshot.nodes.assign(nodes.begin(), nodes.end());
    const auto first = std::lower_bound(nodes.begin(), nodes.end(), hot_facet,
        [](const auto& node, uint32_t facet) { return node.key.facet_id < facet; });
    const auto last = std::upper_bound(first, nodes.end(), hot_facet,
        [](uint32_t facet, const auto& node) { return facet < node.key.facet_id; });
    SurfacePaintHierarchySnapshot root; root.nodes.assign(first, last);
    SurfacePaintCanonicalCompatibilityTopology canonical;
    SurfacePaintCompatibilityBuildReport report;
    const auto unlimited = SurfacePaintCompatibilityBudget::unlimited();
    check(surface_paint_build_canonical_compatibility_topology(topology(facets, true), canonical, report) == Result::Success,
        "sparse hybrid topology");
    SurfacePaintCompatibilityFragmentCache cache(2048u), no_retention(0u);
    check(surface_paint_warm_compatibility_root_cache(root, facets, unlimited, cache, report) == Result::Success &&
        cache.stats().charged_bytes > 0u, "sparse hybrid warm admission");
    SurfacePaintCompatibilityMaterializationPlan cold, hot, parallel, legacy;
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, unlimited,
        cold, report, nullptr, 1u, &no_retention) == Result::Success && report.streamed_batches >= 3u &&
        report.streamed_cold_batches == report.streamed_batches && report.streamed_cold_nodes == snapshot.nodes.size(),
        "zero-hit v7 did not retain fixed source batches");
    const auto source_batches = report.streamed_batches;
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, unlimited,
        hot, report, nullptr, 1u, &cache) == Result::Success && hot == cold &&
        report.streamed_batches == source_batches && report.streamed_cold_batches == source_batches &&
        report.streamed_cold_nodes == snapshot.nodes.size() - root.nodes.size() &&
        report.streamed_cache_reused_batches == 1u && report.streamed_cache_reused_nodes == root.nodes.size(),
        "one sparse hot root changed batch boundaries, proof or accounting");
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, unlimited,
        parallel, report, nullptr, 4u, &cache) == Result::Success && parallel == cold &&
        report.streamed_batches == source_batches && report.streamed_cold_batches == source_batches &&
        report.streamed_cache_reused_batches >= 1u && report.peak_concurrent_workspace_budget_bytes <= (256ull << 20),
        "parallel sparse merge changed canonical proof or workspace admission");
    check(surface_paint_validate_compatibility_materialization(snapshot, canonical, hot, report) == Result::Success,
        "independent zero-cache v7 validator rejected sparse proof");
    check(hot.memory_usage.stitch_pairs > cold.memory_usage.leaf_edges + cold.facets.size() * 3u,
        "hybrid fixture did not exercise nonzero stitches in multiple cold/hot roots");
    TriangleSelector::TriangleSplittingData a, b;
    check(surface_paint_materialize_triangle_splitting_data_verified(hot, a, report) == Result::Success &&
        surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, unlimited, legacy, report) == Result::Success &&
        surface_paint_materialize_triangle_splitting_data_verified(legacy, b, report) == Result::Success && a == b,
        "sparse hybrid changed saved selector grammar");
    auto tight = unlimited; tight.max_accounted_bytes = cold.memory_usage.total_accounted_bytes;
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, tight,
        parallel, report, nullptr, 4u, &cache) == Result::Success && parallel == cold,
        "exact canonical sparse quota rejected serial fallback");
    --tight.max_accounted_bytes;
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, tight,
        parallel, report, nullptr, 4u, &cache) == Result::BudgetExceeded && parallel == cold,
        "hot root weakened canonical quota or failure overwrote output");
    // A different complete path distribution has the same node count. Cache
    // metadata cannot qualify it: full immutable input comparison must miss.
    std::vector<SurfacePaintHierarchyNodeSnapshot> reshaped;
    for (const auto& node : nodes) if (node.key.facet_id != hot_facet) reshaped.push_back(node);
    const auto root_key = surface_paint_root_cell_key(hot_facet);
    reshaped.push_back({root_key, SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid});
    for (uint8_t i = 0u; i < 4u; ++i) {
        SurfacePaintCellKey child;
        check(surface_paint_child_cell_key(root_key, static_cast<SurfacePaintChild>(i), child), "reshaped root child");
        add_tree(reshaped, child, i == 1u ? 4u : 0u);
    }
    std::sort(reshaped.begin(), reshaped.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    SurfacePaintHierarchySnapshot changed; changed.nodes.assign(reshaped.begin(), reshaped.end());
    check(changed.nodes.size() == snapshot.nodes.size() && surface_paint_hierarchy_snapshot_is_valid(changed),
        "same-count different-path fixture");
    cache.clear();
    check(surface_paint_warm_compatibility_root_cache(root, facets, unlimited, cache, report) == Result::Success,
        "restore stale exact source for sparse miss");
    check(surface_paint_build_streamed_compatibility_materialization(changed, canonical, unlimited,
        parallel, report, nullptr, 1u, &cache) == Result::Success && report.streamed_cache_reused_batches == 0u &&
        report.streamed_cold_nodes == changed.nodes.size(), "same-count root path change bypassed exact match");
    check(surface_paint_build_streamed_compatibility_materialization(changed, canonical, unlimited,
        hot, report, nullptr, 4u, &no_retention) == Result::Success && hot == parallel,
        "stale sparse root changed cold output");
    std::atomic<bool> cancel{true};
    const auto retained = cache.stats().charged_bytes;
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, unlimited,
        parallel, report, &cancel, 4u, &cache) == Result::PendingWork && parallel == hot &&
        cache.stats().charged_bytes == retained, "cancelled hybrid envelope changed output or useful retention");
    auto invalid = snapshot;
    invalid.nodes.push_back({surface_paint_root_cell_key(facets - 1u), SurfacePaintHierarchyNodeKind::Uniform,
        SurfacePaintState::Unpainted});
    check(surface_paint_build_streamed_compatibility_materialization(invalid, canonical, unlimited,
        parallel, report, nullptr, 4u, &cache) == Result::InvalidSnapshot && parallel == hot,
        "hybrid hot cache admitted an explicit default root");
}

void value_ranked_root_fragments()
{
    constexpr uint32_t facets = 1003u, expensive_facet = 1000u;
    const auto unlimited = SurfacePaintCompatibilityBudget::unlimited();
    SurfacePaintCompatibilityFragmentCache cache(64u << 10), disabled(0u);
    SurfacePaintCompatibilityBuildReport report;
    std::vector<SurfacePaintHierarchyNodeSnapshot> nodes;
    for (uint32_t facet = 0u; facet < expensive_facet; ++facet) {
        std::vector<SurfacePaintHierarchyNodeSnapshot> own;
        add_tree(own, surface_paint_root_cell_key(facet), 1u);
        SurfacePaintHierarchySnapshot root; root.nodes.assign(own.begin(), own.end());
        check(surface_paint_warm_compatibility_root_cache(root, facets, unlimited, cache, report) == Result::Success,
            "cheap-root value warm");
        nodes.insert(nodes.end(), own.begin(), own.end());
    }
    const auto cheap = cache.stats();
    check(cheap.retained_roots > 0u && cheap.retained_roots < expensive_facet &&
        cheap.retained_nodes == cheap.retained_roots * 5u && cheap.value_rejected_roots > 0u &&
        report.root_warm.outcome == SurfacePaintCompatibilityRootWarmOutcome::ValueRejected &&
        report.root_warm.calls == 1u && report.root_warm.current_nodes == 5u && report.root_warm.stored_roots == 0u &&
        cheap.value_evicted_roots == 0u, "equal cheap scan thrashed value retention");
    SurfacePaintHierarchySnapshot uniform;
    uniform.nodes.push_back({surface_paint_root_cell_key(expensive_facet + 1u),
        SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState::Material2});
    check(surface_paint_warm_compatibility_root_cache(uniform, facets, unlimited, cache, report) == Result::Success &&
        cache.stats().charged_bytes == cheap.charged_bytes && cache.stats().retained_nodes == cheap.retained_nodes,
        "uniform root consumed fragment retention");
    std::vector<SurfacePaintHierarchyNodeSnapshot> expensive;
    add_tree(expensive, surface_paint_root_cell_key(expensive_facet), 5u, true);
    std::sort(expensive.begin(), expensive.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    SurfacePaintHierarchySnapshot root; root.nodes.assign(expensive.begin(), expensive.end());
    check(surface_paint_warm_compatibility_root_cache(root, facets, unlimited, cache, report) == Result::Success,
        "expensive-root value warm");
    const auto preferred = cache.stats();
    check(preferred.value_evicted_roots > 0u && preferred.value_evicted_nodes < expensive.size() &&
        preferred.retained_roots > 1u && preferred.retained_roots < cheap.retained_roots &&
        preferred.retained_nodes > cheap.retained_nodes * 3u && preferred.charged_bytes <= preferred.limit_bytes &&
        preferred.process_charged_bytes <= (32u << 20), "valuable mixed root did not displace cheap metadata");
    check(surface_paint_warm_compatibility_root_cache(root, facets, unlimited, cache, report) == Result::Success &&
        report.streamed_cache_reused_nodes == expensive.size() && report.root_warm.calls == 1u &&
        report.root_warm.outcome == SurfacePaintCompatibilityRootWarmOutcome::ExactReused &&
        report.root_warm.exact_reused_roots == 1u && report.root_warm.exact_reused_nodes == expensive.size() &&
        report.root_warm.stored_roots == 0u, "valuable root was not exactly reusable");
    // A new scan reaches many cheap roots before the expensive retained root.
    // Their lower density must not evict it, even with the explicit flag.
    for (uint32_t facet = 0u; facet < expensive_facet; ++facet) {
        SurfacePaintHierarchySnapshot cheap_root;
        cheap_root.nodes.assign(nodes.begin() + facet * 5u, nodes.begin() + facet * 5u + 5u);
        check(surface_paint_warm_compatibility_root_cache(cheap_root, facets, unlimited, cache,
            report, nullptr, nullptr, true) == Result::Success, "repeat cheap explicit warm");
    }
    const auto repeated = cache.stats();
    check(repeated.value_evicted_roots == preferred.value_evicted_roots &&
        repeated.retained_nodes >= preferred.retained_nodes &&
        surface_paint_warm_compatibility_root_cache(root, facets, unlimited, cache, report) == Result::Success &&
        report.streamed_cache_reused_nodes == expensive.size(), "cheap repeated scan evicted the expensive root");
    nodes.insert(nodes.end(), expensive.begin(), expensive.end());
    nodes.push_back(uniform.nodes.front());
    SurfacePaintHierarchySnapshot snapshot; snapshot.nodes.assign(nodes.begin(), nodes.end());
    SurfacePaintCanonicalCompatibilityTopology canonical;
    check(surface_paint_build_canonical_compatibility_topology(topology(facets, true), canonical, report) == Result::Success,
        "value topology");
    SurfacePaintCompatibilityMaterializationPlan cold, hot;
    check(surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, unlimited,
        cold, report, nullptr, 1u, &disabled) == Result::Success &&
        surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, unlimited,
        hot, report, nullptr, 4u, &cache) == Result::Success && hot == cold &&
        report.streamed_cache_reused_batches > 1u && report.streamed_cache_reused_nodes >= expensive.size() &&
        surface_paint_validate_compatibility_materialization(snapshot, canonical, hot, report) == Result::Success,
        "value selection weakened v7 proof or excluded cheap resident hits");
    auto changed = expensive;
    for (auto& node : changed) if (node.kind == SurfacePaintHierarchyNodeKind::Uniform &&
        node.state == SurfacePaintState::Material2)
        node.state = SurfacePaintState::Material3;
    SurfacePaintHierarchySnapshot recolored; recolored.nodes.assign(changed.begin(), changed.end());
    check(surface_paint_warm_compatibility_root_cache(recolored, facets, unlimited, cache, report) == Result::Success &&
        report.streamed_cache_reused_nodes == 0u &&
        surface_paint_warm_compatibility_root_cache(recolored, facets, unlimited, cache, report) == Result::Success &&
        report.streamed_cache_reused_nodes == expensive.size(), "value rank qualified changed input or failed replacement");
    check(surface_paint_warm_compatibility_root_cache(root, facets, unlimited, cache, report) == Result::Success &&
        report.streamed_cache_reused_nodes == 0u, "value-ranked Undo replayed changed cached colors");
    std::atomic<bool> healthy{true};
    std::vector<std::thread> workers;
    for (unsigned worker = 0u; worker < 4u; ++worker) workers.emplace_back([&, worker] {
        try {
            for (unsigned pass = 0u; pass < 8u; ++pass) {
                SurfacePaintCompatibilityBuildReport own_report;
                SurfacePaintCompatibilityMaterializationPlan own;
                if ((worker & 1u) ? surface_paint_warm_compatibility_root_cache(root, facets, unlimited,
                    cache, own_report) != Result::Success :
                    surface_paint_build_streamed_compatibility_materialization(snapshot, canonical, unlimited,
                    own, own_report, nullptr, 1u, &cache) != Result::Success || own != cold)
                    healthy.store(false);
                const auto observed = cache.stats();
                if (observed.charged_bytes > observed.limit_bytes || observed.process_charged_bytes > (32u << 20))
                    healthy.store(false);
                if ((pass & 3u) == 0u) cache.clear();
            }
        } catch (...) { healthy.store(false); }
    });
    for (auto& worker : workers) worker.join();
    check(healthy.load(), "value eviction/concurrent leases changed proof or exceeded one budget");
    cache.clear();
    check(cache.stats().retained_roots == 0u && cache.stats().retained_nodes == 0u && cache.stats().charged_bytes == 0u,
        "value clear left resident metadata or charged leases");
}

void audited_root_fragments()
{
    constexpr uint32_t facets = 7u;
    const auto unlimited = SurfacePaintCompatibilityBudget::unlimited();
    SurfacePaintCompatibilityFragmentCache cache;
    SurfacePaintCompatibilityBuildReport report;
    std::vector<SurfacePaintHierarchyNodeSnapshot> original;
    for (uint32_t facet = 0u; facet < 5u; ++facet) {
        std::vector<SurfacePaintHierarchyNodeSnapshot> nodes;
        add_tree(nodes, surface_paint_root_cell_key(facet), facet == 0u ? 3u : facet == 4u ? 2u : 1u);
        std::sort(nodes.begin(), nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
        SurfacePaintHierarchySnapshot root; root.nodes.assign(nodes.begin(), nodes.end());
        check(surface_paint_warm_compatibility_root_cache(root, facets, unlimited, cache, report) == Result::Success,
            "audit warm fixture");
        original.insert(original.end(), nodes.begin(), nodes.end());
    }
    std::vector<SurfacePaintHierarchyNodeSnapshot> changed;
    add_tree(changed, surface_paint_root_cell_key(0u), 2u);
    for (auto node : original) {
        if (node.key.facet_id == 0u || node.key.facet_id == 2u) continue;
        if (node.key.facet_id == 1u && node.state == SurfacePaintState::Material2)
            node.state = SurfacePaintState::Material4;
        if (node.key.facet_id == 4u) {
            if (node.key.level == 1u && node.key.child_path == 0u) {
                node.kind = SurfacePaintHierarchyNodeKind::Uniform; node.state = SurfacePaintState::Material2;
            } else if (node.key.level == 1u && node.key.child_path == 1u) {
                node.kind = SurfacePaintHierarchyNodeKind::Mixed; node.state = SurfacePaintState::Invalid;
            } else if (node.key.level >= 2u) node.key.child_path |= 1u;
        }
        changed.push_back(node);
    }
    std::sort(changed.begin(), changed.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    SurfacePaintHierarchySnapshot current; current.nodes.assign(changed.begin(), changed.end());
    SurfacePaintSparseStructuralSnapshotReceipt receipt, invalid;
    check(SurfacePaintSparseStructuralSnapshotReceipt::validate(current, receipt), "audit current receipt");
    const auto before = cache.stats();
    const auto audit = surface_paint_audit_compatibility_fragment_cache(receipt, facets, cache);
    check(audit.valid_input && audit.completed && !audit.cancelled && audit.examined.roots == 5u &&
        audit.exact_match.roots == 1u && audit.missing_root.roots == 1u && audit.node_count_changed.roots == 1u &&
        audit.state_changed.roots == 1u && audit.kind_changed.roots == 1u && audit.retired.roots == 0u &&
        audit.count_changed_now_mixed.roots == 1u && audit.count_changed_now_uniform.roots == 0u &&
        audit.count_changed_current_nodes == 9u && audit.count_changed_sample_count == 1u &&
        audit.count_changed_samples[0].facet == 0u && audit.count_changed_samples[0].cached_nodes == 13u &&
        audit.count_changed_samples[0].current_nodes == 9u && audit.count_changed_samples[0].current_kind_known &&
        audit.compared_nodes <= before.retained_nodes && cache.stats().charged_bytes == before.charged_bytes,
        "cache audit did not classify exact current values independently of input hashes");
    const auto other_scope = surface_paint_audit_compatibility_fragment_cache(receipt, facets + 1u, cache, true);
    check(other_scope.completed && other_scope.scope_skipped.roots == 5u && other_scope.retired.roots == 0u &&
        cache.stats().charged_bytes == before.charged_bytes, "current audit retired another facet-count scope");
    std::atomic<bool> cancel{true};
    const auto cancelled = surface_paint_audit_compatibility_fragment_cache(receipt, facets, cache, true, &cancel);
    check(cancelled.valid_input && cancelled.cancelled && !cancelled.completed && cancelled.retired.roots == 0u &&
        !surface_paint_audit_compatibility_fragment_cache(invalid, facets, cache, true).valid_input &&
        cache.stats().charged_bytes == before.charged_bytes, "invalid/cancelled audit classified or retired entries");
    const auto cleaned = surface_paint_audit_compatibility_fragment_cache(receipt, facets, cache, true);
    check(cleaned.completed && cleaned.retired.roots == 4u && cleaned.retired_leased_bytes == 0u &&
        cache.stats().retained_roots == 1u && cache.stats().charged_bytes == before.charged_bytes - cleaned.retired.bytes &&
        cache.stats().audit_retired_roots == 4u && cache.stats().audit_retired_bytes == cleaned.retired.bytes,
        "audit cleanup lost unchanged input or failed charged resident accounting");
    SurfacePaintCanonicalCompatibilityTopology canonical;
    check(surface_paint_build_canonical_compatibility_topology(topology(facets, true), canonical, report) == Result::Success,
        "audit topology");
    SurfacePaintCompatibilityMaterializationPlan hot, cold;
    SurfacePaintCompatibilityFragmentCache disabled(0u);
    check(surface_paint_build_streamed_compatibility_materialization(receipt, canonical, unlimited, hot, report,
        nullptr, 1u, &cache) == Result::Success && report.cache_audit.exact_match.roots == 1u &&
        report.streamed_cache_reused_batches == 1u &&
        surface_paint_build_streamed_compatibility_materialization(current, canonical, unlimited, cold, report,
            nullptr, 1u, &disabled) == Result::Success && hot == cold &&
        surface_paint_validate_compatibility_materialization(current, canonical, hot, report) == Result::Success,
        "audited cache changed the independently verified v7 result");
    cache.clear();

    // One-root preparation knows only that facet: it must not classify the
    // other retained facet as missing, and it removes obsolete count variants.
    SurfacePaintHierarchySnapshot old_root, new_root, unrelated;
    std::vector<SurfacePaintHierarchyNodeSnapshot> own;
    add_tree(own, surface_paint_root_cell_key(0u), 3u);
    std::sort(own.begin(), own.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    old_root.nodes.assign(own.begin(), own.end());
    own.clear(); add_tree(own, surface_paint_root_cell_key(0u), 1u);
    new_root.nodes.assign(own.begin(), own.end());
    own.clear(); add_tree(own, surface_paint_root_cell_key(3u), 1u);
    unrelated.nodes.assign(own.begin(), own.end());
    check(surface_paint_warm_compatibility_root_cache(old_root, facets, unlimited, cache, report) == Result::Success &&
        surface_paint_warm_compatibility_root_cache(unrelated, facets, unlimited, cache, report) == Result::Success &&
        surface_paint_warm_compatibility_root_cache(new_root, facets, unlimited, cache, report) == Result::Success &&
        report.cache_audit.node_count_changed.roots == 1u && report.cache_audit.retired.roots == 1u &&
        report.cache_audit.missing_root.roots == 0u && cache.stats().retained_roots == 2u &&
        cache.stats().retained_nodes == new_root.nodes.size() + unrelated.nodes.size(),
        "single-root audit left stale count variants or retired an unrelated facet");
    auto broken = new_root;
    broken.nodes.assign(new_root.nodes.begin(), new_root.nodes.end() - 1u);
    const auto retained = cache.stats().charged_bytes;
    check(surface_paint_warm_compatibility_root_cache(broken, facets, unlimited, cache, report) == Result::InvalidSnapshot &&
        surface_paint_warm_compatibility_root_cache(old_root, facets, unlimited, cache, report, &cancel) == Result::PendingWork &&
        cache.stats().charged_bytes == retained, "invalid/cancelled single-root preparation retired valid cache");
    check(surface_paint_warm_compatibility_root_cache(old_root, facets, unlimited, cache, report) == Result::Success &&
        report.streamed_cache_reused_nodes == 0u && report.cache_audit.node_count_changed.roots == 1u &&
        surface_paint_warm_compatibility_root_cache(old_root, facets, unlimited, cache, report) == Result::Success &&
        report.streamed_cache_reused_nodes == old_root.nodes.size() && report.cache_audit.exact_match.roots == 1u,
        "Undo could not rewarm or reuse an exact retired root");
    SurfacePaintHierarchySnapshot uniform;
    uniform.nodes.push_back({surface_paint_root_cell_key(0u), SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState::Material2});
    check(surface_paint_warm_compatibility_root_cache(uniform, facets, unlimited, cache, report) == Result::Success &&
        report.cache_audit.node_count_changed.roots == 1u && cache.stats().retained_roots == 1u,
        "uniform replacement retained obsolete mixed input");
    cache.clear();
}

void audited_fragment_leases()
{
    constexpr uint32_t facets = 3u;
    const auto unlimited = SurfacePaintCompatibilityBudget::unlimited();
    std::vector<SurfacePaintHierarchyNodeSnapshot> nodes;
    add_tree(nodes, surface_paint_root_cell_key(0u), 9u, true);
    std::sort(nodes.begin(), nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    SurfacePaintHierarchySnapshot snapshot; snapshot.nodes.assign(nodes.begin(), nodes.end());
    SurfacePaintSparseStructuralSnapshotReceipt receipt, cleared;
    check(SurfacePaintSparseStructuralSnapshotReceipt::validate(snapshot, receipt) &&
        SurfacePaintSparseStructuralSnapshotReceipt::validate({}, cleared), "audit lease receipts");
    SurfacePaintCompatibilityFragmentCache cache(9u << 20);
    SurfacePaintCompatibilityBuildReport report;
    check(surface_paint_warm_compatibility_root_cache(snapshot, facets, unlimited, cache, report) == Result::Success &&
        cache.stats().retained_roots == 1u, "audit lease root was not retained");
    const auto retained = cache.stats().charged_bytes;
    SurfacePaintBackgroundWorkControl work;
    work.pause_for_ms(30'000u);
    std::atomic<bool> cancel{false}, stop{false}, cancelled_incomplete{false};
    std::thread reader([&] {
        while (!stop.load()) {
            const auto result = surface_paint_audit_compatibility_fragment_cache(receipt, facets, cache, false, &cancel, &work);
            if (result.cancelled && !result.completed && result.retired.roots == 0u) cancelled_incomplete.store(true);
        }
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (cache.stats().audit_active_leases == 0u && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    const bool paused_with_lease = cache.stats().audit_active_leases == 1u;
    const auto retired = surface_paint_audit_compatibility_fragment_cache(cleared, facets, cache, true);
    const auto during = cache.stats();
    bool charged_until_release = paused_with_lease && retired.completed && retired.missing_root.roots == 1u &&
        retired.retired.roots == 1u && retired.retired_leased_bytes == retained &&
        during.retained_roots == 0u && during.charged_bytes == retained;
    if (charged_until_release) {
        charged_until_release = surface_paint_warm_compatibility_root_cache(snapshot, facets, unlimited, cache, report) ==
            Result::Success && cache.stats().retained_roots == 0u && cache.stats().charged_bytes == retained &&
            report.root_warm.outcome == SurfacePaintCompatibilityRootWarmOutcome::CapacityRejected &&
            report.root_warm.stored_roots == 0u && report.root_warm.exact_reused_roots == 0u &&
            cache.stats().charged_bytes <= cache.stats().limit_bytes && cache.stats().process_charged_bytes <= (32u << 20);
    }
    const auto cancelling = std::chrono::steady_clock::now();
    stop.store(true); cancel.store(true); reader.join();
    const auto cancellation_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - cancelling).count();
    check(charged_until_release && cancelled_incomplete.load() && cancellation_us < 2'000'000 &&
        cache.stats().charged_bytes == 0u && cache.stats().audit_active_leases == 0u,
        "retired audit lease was freed early, exceeded cap, or did not release on cancellation");
    check(surface_paint_warm_compatibility_root_cache(snapshot, facets, unlimited, cache, report) == Result::Success &&
        cache.stats().retained_roots == 1u && cache.stats().charged_bytes == retained &&
        report.root_warm.outcome == SurfacePaintCompatibilityRootWarmOutcome::Stored &&
        report.root_warm.stored_roots == 1u && report.root_warm.stored_nodes == snapshot.nodes.size(),
        "lease release did not restore bounded rewarming capacity");
    cache.clear();
    std::cout << "PASS audit lease: retired_leased_bytes=" << retired.retired_leased_bytes
        << " charged_while_leased=" << during.charged_bytes << " after_cancel=0 cancel_us="
        << cancellation_us << '\n';
}

void resident_facet_refresh()
{
    using HintStatus = SurfacePaintCompatibilityResidentFacetHintStatus;
    using WarmOutcome = SurfacePaintCompatibilityRootWarmOutcome;
    constexpr uint32_t facets = 8u;
    const auto unlimited = SurfacePaintCompatibilityBudget::unlimited();
    SurfacePaintCompatibilityResidentFacetHintRequest scope;
    scope.facet_count = facets;
    SurfacePaintCompatibilityFragmentCache cache;
    SurfacePaintCompatibilityBuildReport report;
    for (uint32_t facet : {5u, 1u, 3u}) {
        std::vector<SurfacePaintHierarchyNodeSnapshot> nodes;
        add_tree(nodes, surface_paint_root_cell_key(facet), 2u);
        std::sort(nodes.begin(), nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
        SurfacePaintHierarchySnapshot root; root.nodes.assign(nodes.begin(), nodes.end());
        check(surface_paint_warm_compatibility_root_cache(root, facets, unlimited, cache, report) == Result::Success &&
            report.root_warm.calls == 1u && report.root_warm.mixed_calls == 1u && report.root_warm.uniform_calls == 0u &&
            report.root_warm.current_nodes == nodes.size() && report.root_warm.outcome == WarmOutcome::Stored &&
            report.root_warm.stored_roots == 1u && report.root_warm.stored_nodes == nodes.size(),
            "resident hint fixture did not report actual single-call admission");
    }
    const auto resident = cache.stats();
    const auto ledger_before = surface_paint_host_memory().stats().used_bytes;
    uint64_t hint_bytes = 0u, hint_peak = 0u;
    {
        SurfacePaintHostMemoryScope worker_scope(24u << 20);
        const auto used_before = worker_scope.used_bytes;
        {
            auto hints = surface_paint_collect_compatibility_resident_facet_hints(scope, cache);
            hint_bytes = hints.accounted_bytes;
            check(hints.status == HintStatus::Ready && hints.completed && hints.examined_entries == 3u &&
                hints.facets.size() == 3u && hints.facets[0] == 1u && hints.facets[1] == 3u && hints.facets[2] == 5u &&
                hint_bytes == 44u &&
                worker_scope.used_bytes == used_before + hint_bytes && worker_scope.peak_bytes >= hint_bytes &&
                cache.stats().audit_active_leases == 0u && cache.stats().charged_bytes == resident.charged_bytes,
                "resident hints were not scope-filtered, sorted, bounded and charged without payload leases");
        }
        hint_peak = worker_scope.peak_bytes;
        check(worker_scope.valid && worker_scope.used_bytes == used_before,
            "same-worker hint destruction did not return allocation to its original scope");
    }
    check(surface_paint_host_memory().stats().used_bytes == ledger_before,
        "resident hints leaked their shared ledger charge");
    auto capped = scope; capped.max_facets = 2u;
    auto hints = surface_paint_collect_compatibility_resident_facet_hints(capped, cache);
    check(hints.status == HintStatus::Truncated && !hints.completed &&
        hints.facets.size() == 2u && hints.facets[0] == 1u && hints.facets[1] == 3u && hints.accounted_bytes == 40u,
        "resident facet configured cap did not truncate ordered hints");
    hints = {}; capped.max_facets = 0u;
    hints = surface_paint_collect_compatibility_resident_facet_hints(capped, cache);
    check(hints.status == HintStatus::Truncated && hints.facets.empty() && hints.accounted_bytes == 0u,
        "zero facet hint cap allocated or provided an unbounded list");
    auto other = scope; other.facet_count += 1u;
    hints = surface_paint_collect_compatibility_resident_facet_hints(other, cache);
    check(hints.status == HintStatus::Ready && hints.completed && hints.facets.empty(),
        "resident facet hints crossed facet-count scope");
    other = scope; other.default_state = SurfacePaintState::Material2;
    hints = surface_paint_collect_compatibility_resident_facet_hints(other, cache);
    check(hints.status == HintStatus::Ready && hints.facets.empty(), "resident hints crossed default-state scope");
    other = scope; ++other.snapshot_version;
    hints = surface_paint_collect_compatibility_resident_facet_hints(other, cache);
    check(hints.status == HintStatus::InvalidInput && hints.facets.empty(), "unsupported hint scope was accepted");
    std::atomic<bool> cancel{true};
    hints = surface_paint_collect_compatibility_resident_facet_hints(scope, cache, &cancel);
    check(hints.status == HintStatus::Cancelled && !hints.completed && hints.facets.empty() && hints.accounted_bytes == 0u,
        "cancelled resident hint collection exposed partial scheduling input");
    {
        SurfacePaintHostMemoryScope exhausted(43u);
        hints = surface_paint_collect_compatibility_resident_facet_hints(scope, cache);
        check(hints.status == HintStatus::MemoryRejected && hints.facets.empty() && hints.accounted_bytes == 0u &&
            exhausted.used_bytes == 0u && exhausted.valid,
            "hint scope refusal allocated unaccounted scheduling storage");
    }
    SurfacePaintBackgroundWorkControl work;
    work.pause_for_ms(30'000u); cancel.store(false);
    std::atomic<bool> began{false}, hint_cancelled{false};
    std::thread collector([&] {
        began.store(true);
        auto paused = surface_paint_collect_compatibility_resident_facet_hints(scope, cache, &cancel, &work);
        hint_cancelled.store(paused.status == HintStatus::Cancelled && !paused.completed && paused.facets.empty());
    });
    while (!began.load()) std::this_thread::yield();
    const auto cancelling = std::chrono::steady_clock::now();
    cancel.store(true); collector.join();
    const auto cancel_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - cancelling).count();
    check(hint_cancelled.load() && cancel_us < 2'000'000 && cache.stats().audit_active_leases == 0u,
        "paused hint collection held payloads or ignored cancellation");

    // The current Page supplies default uniform metadata without creating an
    // invalid explicit-default Snapshot or folding all current model roots.
    auto audit = surface_paint_refresh_compatibility_uniform_root_fragments(scope, 1u,
        SurfacePaintState::Unpainted, cache);
    check(audit.valid_input && audit.completed && audit.node_count_changed.roots == 1u && audit.retired.roots == 1u &&
        audit.count_changed_now_uniform.roots == 1u && audit.count_changed_now_mixed.roots == 0u &&
        audit.count_changed_current_nodes == 1u && audit.count_changed_sample_count == 1u &&
        audit.count_changed_samples[0].facet == 1u && audit.count_changed_samples[0].cached_nodes == 9u &&
        audit.count_changed_samples[0].current_nodes == 1u && audit.count_changed_samples[0].current_kind_known &&
        cache.stats().retained_roots == 2u, "current default uniform metadata did not retire only its stale mixed root");
    const auto charge = cache.stats().charged_bytes;
    audit = surface_paint_refresh_compatibility_uniform_root_fragments(scope, 3u, SurfacePaintState::Invalid, cache);
    check(!audit.valid_input && audit.retired.roots == 0u && cache.stats().charged_bytes == charge,
        "invalid uniform metadata retired resident inputs");
    cancel.store(true);
    audit = surface_paint_refresh_compatibility_uniform_root_fragments(scope, 3u, SurfacePaintState::Material2, cache, &cancel);
    check(audit.cancelled && !audit.completed && audit.retired.roots == 0u && cache.stats().charged_bytes == charge,
        "cancelled uniform metadata retired resident inputs");
    other = scope; ++other.facet_count;
    audit = surface_paint_refresh_compatibility_uniform_root_fragments(other, 3u, SurfacePaintState::Unpainted, cache);
    check(audit.completed && audit.examined.roots == 0u && cache.stats().charged_bytes == charge,
        "uniform metadata retired another scope");
    // Canonical count-only observations happen before expensive folding. They
    // never call equal counts exact or guess that count=1 means a known kind.
    audit = surface_paint_refresh_compatibility_root_count_fragments(scope, 3u, 9u, cache);
    check(audit.completed && audit.count_only_unchanged.roots == 1u && audit.exact_match.roots == 0u &&
        audit.retired.roots == 0u && audit.compared_nodes == 0u, "metadata counts were promoted to exact proof");
    audit = surface_paint_refresh_compatibility_root_count_fragments(scope, 3u, 1u, cache);
    check(audit.completed && audit.retired.roots == 1u && audit.count_changed_kind_unknown.roots == 1u &&
        audit.count_changed_unknown_current_nodes == 1u && audit.count_changed_now_uniform.roots == 0u &&
        audit.count_changed_now_mixed.roots == 0u && !audit.count_changed_samples[0].current_kind_known,
        "count-only cleanup invented a current uniform or mixed state");
    SurfacePaintHierarchySnapshot empty;
    check(surface_paint_hierarchy_snapshot_is_valid(empty), "uniform metadata changed hierarchy grammar");
    hints = surface_paint_collect_compatibility_resident_facet_hints(scope, cache);
    check(hints.facets.size() == 1u && hints.facets[0] == 5u, "refreshed default facets remained resident hints");
    cache.clear(); hints = {};
    std::cout << "PASS resident hints: unique_sorted=3 configured_cap=2 charged_bytes=" << hint_bytes
        << " same_scope_after=0 peak_bytes=" << hint_peak << " metadata_default_retired=1 cancel_us=" << cancel_us << '\n';

    // Exercise the hard ceiling with more retained roots than a caller may
    // request; this is still a cache-sized scan, never a model-sized vector.
    SurfacePaintCompatibilityFragmentCache many;
    auto large_scope = scope; large_scope.facet_count = 4100u; large_scope.max_facets = SIZE_MAX;
    for (uint32_t facet = 0u; facet < 4097u; ++facet) {
        std::vector<SurfacePaintHierarchyNodeSnapshot> nodes;
        add_tree(nodes, surface_paint_root_cell_key(facet), 1u);
        SurfacePaintHierarchySnapshot root; root.nodes.assign(nodes.begin(), nodes.end());
        check(surface_paint_warm_compatibility_root_cache(root, large_scope.facet_count, unlimited, many, report) == Result::Success &&
            report.root_warm.outcome == WarmOutcome::Stored, "hard-cap resident fixture admission");
    }
    hints = surface_paint_collect_compatibility_resident_facet_hints(large_scope, many);
    check(hints.status == HintStatus::Truncated && hints.facets.size() == 4096u && hints.facets.front() == 0u &&
        hints.facets.back() == 4095u && hints.accounted_bytes == 16'416u && many.stats().audit_active_leases == 0u,
        "resident hint hard cap allowed more than4096 accountable facets");
    std::atomic<bool> healthy{true};
    std::thread writer([&] { for (unsigned pass = 0u; pass < 8u; ++pass) many.clear(); });
    for (unsigned pass = 0u; pass < 8u; ++pass) {
        auto observed = surface_paint_collect_compatibility_resident_facet_hints(large_scope, many);
        if (observed.facets.size() > 4096u || !std::is_sorted(observed.facets.begin(), observed.facets.end()) ||
            std::adjacent_find(observed.facets.begin(), observed.facets.end()) != observed.facets.end() ||
            many.stats().process_charged_bytes > (32u << 20)) healthy.store(false);
    }
    writer.join();
    check(healthy.load(), "resident index races exceeded cap, duplicated or reordered facet hints");
    std::cout << "PASS resident hard cap: retained_fixture=4097 hints=4096 accounted_bytes=16416 payload_leases=0\n";
}

void late_resident_fragment_budget()
{
    auto warm_budget = SurfacePaintCompatibilityBudget::unlimited();
    warm_budget.max_accounted_bytes = 16u << 20;
    auto final_budget = SurfacePaintCompatibilityBudget::unlimited();
    final_budget.max_accounted_bytes = 512u << 20;
    for (const auto fixture : {std::pair<uint32_t, uint32_t>{8192u, 5000u}, {70004u, 66000u}}) {
        const auto facets = fixture.first, hot_facet = fixture.second;
        std::vector<SurfacePaintHierarchyNodeSnapshot> nodes, own;
        add_tree(own, surface_paint_root_cell_key(hot_facet), 5u);
        std::sort(own.begin(), own.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
        for (uint32_t facet = 0u; facet < facets; ++facet) {
            if (facet == hot_facet) nodes.insert(nodes.end(), own.begin(), own.end());
            else nodes.push_back({surface_paint_root_cell_key(facet), SurfacePaintHierarchyNodeKind::Uniform,
                SurfacePaintState::Material1});
        }
        SurfacePaintHierarchySnapshot snapshot, root;
        snapshot.nodes.assign(nodes.begin(), nodes.end()); root.nodes.assign(own.begin(), own.end());
        SurfacePaintSparseStructuralSnapshotReceipt receipt;
        check(SurfacePaintSparseStructuralSnapshotReceipt::validate(snapshot, receipt), "late resident full receipt");
        SurfacePaintCompatibilityFragmentCache cache, disabled(0u);
        SurfacePaintCompatibilityBuildReport report;
        SurfacePaintCanonicalCompatibilityTopology canonical;
        check(surface_paint_build_canonical_compatibility_topology(topology(facets, true), canonical, report) == Result::Success &&
            surface_paint_warm_compatibility_root_cache(root, facets, warm_budget, cache, report) == Result::Success &&
            report.root_warm.stored_nodes == 21u, "late resident root did not actually warm under its own scratch budget");
        const auto exact = surface_paint_audit_compatibility_fragment_cache(receipt, facets, cache);
        check(exact.completed && exact.exact_match.roots == 1u && exact.node_count_changed.roots == 0u,
            "late resident producer differed from its complete current snapshot");
        SurfacePaintCompatibilityMaterializationPlan hot, cold, parallel;
        check(surface_paint_build_streamed_compatibility_materialization(receipt, canonical, final_budget, hot,
            report, nullptr, 1u, &cache) == Result::Success && report.cache_audit.exact_match.roots == 1u &&
            report.cache_audit.missing_root.roots == 0u && report.streamed_cache_reused_batches == 1u &&
            report.streamed_cache_reused_nodes == 21u && cache.stats().retained_nodes == 21u &&
            (facets <= 65'536u || report.streamed_batches >= 2u),
            "late resident was incorrectly retired or missed beyond a uniform prefix or earlier source batch");
        const auto batches = report.streamed_batches;
        check(surface_paint_build_streamed_compatibility_materialization(receipt, canonical, final_budget, parallel,
            report, nullptr, 4u, &cache) == Result::Success && report.streamed_cache_reused_nodes == 21u && parallel == hot &&
            surface_paint_build_streamed_compatibility_materialization(receipt, canonical, final_budget, cold,
                report, nullptr, 1u, &disabled) == Result::Success && cold == hot &&
            surface_paint_validate_compatibility_materialization(snapshot, canonical, hot, report) == Result::Success,
            "late hot/cold and parallel proofs differed under the complete final budget");
        if (facets == 8192u) {
            // A root's scratch allowance is not the complete final allowance:
            // final preparation reserves up to256MiB beside retained cache.
            // Its smaller budget may still convert cold successfully, but must
            // not advertise a hit or hold cache beyond that admission limit.
            check(surface_paint_build_streamed_compatibility_materialization(receipt, canonical, warm_budget, cold,
                report, nullptr, 1u, &cache) == Result::Success && report.streamed_cache_reused_nodes == 0u &&
                cache.stats().charged_bytes == 0u && cold == hot,
                "small final budget bypassed cache headroom or changed canonical cold output");
        }
        std::cout << "PASS late resident v7: facet=" << hot_facet << " source_nodes=" << snapshot.nodes.size()
            << " source_batches=" << batches << " root_warm_budget=16777216 final_budget=536870912 hot_nodes=21\n";
        cache.clear();
    }
}

void audited_shape_admission()
{
    constexpr uint32_t facets = 3u;
    const auto unlimited = SurfacePaintCompatibilityBudget::unlimited();
    SurfacePaintCompatibilityBuildReport report;
    std::vector<SurfacePaintHierarchyNodeSnapshot> nodes;
    add_tree(nodes, surface_paint_root_cell_key(0u), 5u, true);
    std::sort(nodes.begin(), nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    SurfacePaintHierarchySnapshot old_root; old_root.nodes.assign(nodes.begin(), nodes.end());
    SurfacePaintCompatibilityFragmentCache sizing;
    check(surface_paint_warm_compatibility_root_cache(old_root, facets, unlimited, sizing, report) == Result::Success,
        "shape admission sizing");
    const auto exact_cap = sizing.stats().charged_bytes;
    sizing.clear();
    {
        SurfacePaintCompatibilityFragmentCache pre_fold(exact_cap);
        check(surface_paint_warm_compatibility_root_cache(old_root, facets, unlimited, pre_fold, report) == Result::Success,
            "pre-fold oversized metadata fixture");
        std::vector<SurfacePaintHierarchyNodeSnapshot> large;
        add_tree(large, surface_paint_root_cell_key(0u), 7u, true);
        std::sort(large.begin(), large.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
        SurfacePaintHierarchySnapshot oversized; oversized.nodes.assign(large.begin(), large.end());
        SurfacePaintCompatibilityResidentFacetHintRequest scope; scope.facet_count = facets;
        const auto invalid_count = surface_paint_refresh_compatibility_root_count_fragments(scope, 0u, 0u, pre_fold);
        std::atomic<bool> cancel{true};
        const auto cancelled_count = surface_paint_refresh_compatibility_root_count_fragments(scope, 0u,
            oversized.nodes.size(), pre_fold, &cancel);
        check(!invalid_count.valid_input && cancelled_count.cancelled && !cancelled_count.completed &&
            pre_fold.stats().charged_bytes == exact_cap, "invalid/cancelled metadata count retired valid input");
        const auto retired = surface_paint_refresh_compatibility_root_count_fragments(scope, 0u,
            oversized.nodes.size(), pre_fold);
        check(retired.completed && retired.retired.roots == 1u && retired.retired.nodes == old_root.nodes.size() &&
            retired.count_changed_kind_unknown.roots == 1u && retired.count_changed_now_mixed.roots == 0u &&
            retired.count_changed_unknown_current_nodes == oversized.nodes.size() &&
            !retired.count_changed_samples[0].current_kind_known && pre_fold.stats().charged_bytes == 0u,
            "canonical oversized count could not free stale quota before proof construction");
        auto scratch = unlimited; scratch.max_accounted_bytes = 1u;
        check(surface_paint_warm_compatibility_root_cache(oversized, facets, scratch, pre_fold, report) == Result::BudgetExceeded &&
            report.root_warm.outcome == SurfacePaintCompatibilityRootWarmOutcome::ProofBudgetRejected &&
            report.root_warm.calls == 1u && report.root_warm.current_nodes == oversized.nodes.size() &&
            report.root_warm.stored_roots == 0u && pre_fold.stats().charged_bytes == 0u,
            "oversized proof rejection restored a stale resident count or lost precise warm diagnostics");
        SurfacePaintCompatibilityFragmentCache no_capacity(0u);
        check(surface_paint_warm_compatibility_root_cache(old_root, facets, unlimited, no_capacity, report) == Result::Success &&
            report.root_warm.outcome == SurfacePaintCompatibilityRootWarmOutcome::CapacityRejected &&
            report.root_warm.stored_roots == 0u && report.root_warm.calls == 1u,
            "optional zero-capacity admission changed Success or claimed a retained root");
        std::cout << "PASS resident pre-fold cleanup: old_nodes=" << old_root.nodes.size()
            << " oversized_current_nodes=" << oversized.nodes.size() << " retired_bytes=" << retired.retired.bytes
            << " proof_budget_rejected=1 cached_after=0\n";
    }
    SurfacePaintCompatibilityFragmentCache cache(exact_cap), before_cache(exact_cap), disabled(0u);
    check(surface_paint_warm_compatibility_root_cache(old_root, facets, unlimited, cache, report) == Result::Success &&
        surface_paint_warm_compatibility_root_cache(old_root, facets, unlimited, before_cache, report) == Result::Success &&
        cache.stats().charged_bytes == exact_cap, "high-density obsolete shape did not fill exact cap");
    nodes.clear(); add_tree(nodes, surface_paint_root_cell_key(0u), 2u);
    std::sort(nodes.begin(), nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    SurfacePaintHierarchySnapshot new_root; new_root.nodes.assign(nodes.begin(), nodes.end());
    SurfacePaintSparseStructuralSnapshotReceipt receipt;
    check(SurfacePaintSparseStructuralSnapshotReceipt::validate(new_root, receipt), "shape admission receipt");
    const auto audit = surface_paint_audit_compatibility_fragment_cache(receipt, facets, cache);
    check(audit.completed && audit.node_count_changed.roots == 1u && audit.exact_match.roots == 0u &&
        cache.stats().charged_bytes == exact_cap, "audit inferred current hit from obsolete dense residency");
    SurfacePaintCanonicalCompatibilityTopology canonical;
    check(surface_paint_build_canonical_compatibility_topology(topology(facets, true), canonical, report) == Result::Success,
        "shape admission topology");
    SurfacePaintCompatibilityMaterializationPlan before, after, cold;
    check(surface_paint_build_streamed_compatibility_materialization(receipt, canonical, unlimited, before, report,
        nullptr, 1u, &before_cache) == Result::Success && report.streamed_cache_reused_nodes == 0u &&
        report.cache_audit.node_count_changed.roots == 1u && report.cache_audit.retired.nodes == old_root.nodes.size(),
        "obsolete high-density shape was consumed before rewarming");
    check(surface_paint_warm_compatibility_root_cache(new_root, facets, unlimited, cache, report) == Result::Success &&
        report.cache_audit.node_count_changed.roots == 1u && report.cache_audit.retired.nodes == old_root.nodes.size() &&
        report.cache_audit.count_changed_now_mixed.roots == 1u &&
        report.cache_audit.count_changed_current_nodes == new_root.nodes.size() &&
        report.root_warm.outcome == SurfacePaintCompatibilityRootWarmOutcome::Stored &&
        report.root_warm.stored_roots == 1u && report.root_warm.stored_nodes == new_root.nodes.size() &&
        report.streamed_cache_reused_nodes == 0u && cache.stats().retained_roots == 1u &&
        cache.stats().retained_nodes == new_root.nodes.size() && cache.stats().charged_bytes < exact_cap &&
        surface_paint_build_streamed_compatibility_materialization(receipt, canonical, unlimited, after, report,
            nullptr, 4u, &cache) == Result::Success && report.streamed_cache_reused_batches == 1u &&
        report.streamed_cache_reused_nodes == new_root.nodes.size() && after == before &&
        surface_paint_build_streamed_compatibility_materialization(receipt, canonical, unlimited, cold, report,
            nullptr, 1u, &disabled) == Result::Success && cold == after &&
        surface_paint_validate_compatibility_materialization(new_root, canonical, after, report) == Result::Success,
        "bounded shape cleanup did not improve actual v7 hits from zero to the current exact root");
    std::cout << "PASS shape admission: obsolete_nodes=" << old_root.nodes.size()
        << " current_nodes=" << new_root.nodes.size() << " cap_bytes=" << exact_cap
        << " current_cache_bytes=" << cache.stats().charged_bytes << " v7_hot_nodes_before=0 after="
        << new_root.nodes.size() << '\n';
    cache.clear();
    resident_facet_refresh();
    late_resident_fragment_budget();
}
