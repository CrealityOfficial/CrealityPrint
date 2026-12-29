// Included inside the Page provider test namespace after check/tree helpers.
namespace page_artifact_admission_tests {
using Cache = GpuPaintPageCompatibilityArtifacts;
using Policy = Cache::AdmissionPolicy;
using Outcome = Cache::AdmissionOutcome;
struct Fixture {
    std::shared_ptr<const GpuPaintWorkingPageArchive> origin, archive;
    std::vector<std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot>> encoded;
    explicit Fixture(const std::vector<uint32_t>& depths) {
        origin = CanonicalPageSource::create_default(uint32_t(depths.size()), SurfacePaintState::Unpainted);
        const auto source = origin->source_page_capacity;
        GpuPaintArchiveInput input; input.base_page_capacity = source;
        for (uint32_t facet = 0u; facet < depths.size(); ++facet) tree(input, source, facet, depths[facet]);
        archive = GpuPaintWorkingPageArchive::prepare(origin, uint32_t(depths.size()), source, {input});
        check(bool(archive), "admission archive fixture");
        for (uint32_t facet = 0u; facet < depths.size(); ++facet) {
            SurfacePaintHierarchySnapshot snapshot; snapshot.default_state = SurfacePaintState::Unpainted;
            std::vector<SurfacePaintHierarchyNodeSnapshot> nodes;
            const auto append = [&](const auto& self, SurfacePaintCellKey key, uint32_t depth, uint32_t child) -> void {
                nodes.push_back({key, depth ? SurfacePaintHierarchyNodeKind::Mixed : SurfacePaintHierarchyNodeKind::Uniform,
                    depth ? SurfacePaintState::Invalid : static_cast<SurfacePaintState>(1u + (child & 1u))});
                if (depth) for (uint32_t c = 0u; c < 4u; ++c) {
                    SurfacePaintCellKey next;
                    check(surface_paint_child_cell_key(key, static_cast<SurfacePaintChild>(c), next), "admission child key");
                    self(self, next, depth - 1u, c);
                }
            };
            append(append, surface_paint_root_cell_key(facet), depths[facet], 0u);
            std::sort(nodes.begin(), nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
            snapshot.nodes.assign(nodes.begin(), nodes.end());
            std::shared_ptr<const SurfacePaintCompatibilityEncodedRoot> root;
            SurfacePaintCompatibilityBuildReport report;
            check(surface_paint_encode_compatibility_root(snapshot, uint32_t(depths.size()), facet,
                SurfacePaintCompatibilityBudget::unlimited(), root, report) == SurfacePaintCompatibilityResult::Success,
                "admission encoded fixture");
            encoded.push_back(std::move(root));
        }
    }
    bool store(Cache& cache, uint32_t facet, Cache::AdmissionReport* report = nullptr,
        bool evict = false, Policy policy = Policy::PreserveResident) const {
        return cache.remember(*archive, *archive->root(facet), encoded[facet], evict, policy, report);
    }
};
void density_and_lease_regression() {
    Fixture f({2u, 2u, 4u, 5u, 1u});
    Cache::Options options; options.maximum_entries = 2u; options.maximum_bytes = 1u << 20u;
    Cache cache(options);
    check(f.store(cache, 0u) && f.store(cache, 1u), "admission initial small roots");
    const auto before = cache.stats();
    Cache::AdmissionReport report;
    check(!f.store(cache, 4u, &report, true, Policy::ValueAware) && report.outcome == Outcome::ValueRejected &&
        !report.evicted_roots && cache.stats().entry_count == 2u, "low value scan polluted resident artifacts");
    check(f.store(cache, 3u, &report, true, Policy::ValueAware) && report.outcome == Outcome::Stored &&
        report.evicted_roots == 1u && report.candidate_examined <= Cache::admission_scan_limit &&
        cache.stats().resident_nodes > before.resident_nodes && cache.stats().entry_count == 2u,
        "high conversion cost density failed to improve retained node coverage");
    const auto high = cache.find(*f.archive, *f.archive->root(3u));
    check(bool(high) && high.encoded().packed_bytes() == f.encoded[3u]->packed_bytes(),
        "density admission changed exact packed root output");
    std::cout << "BENCH artifact value admission before_nodes=" << before.resident_nodes
        << " after_nodes=" << cache.stats().resident_nodes << " evicted_roots=" << report.evicted_roots
        << " candidates=" << report.candidate_examined << " exact_packed=1\n";

    uint64_t small_pair_bytes = 0u;
    { Cache probe; check(f.store(probe, 0u) && f.store(probe, 1u), "small quota sizing");
      small_pair_bytes = probe.stats().retained_bytes; }
    Cache::Options small; small.maximum_bytes = small_pair_bytes; small.maximum_entries = 16u;
    Cache bounded(small);
    check(f.store(bounded, 0u) && f.store(bounded, 1u), "small quota initial roots");
    auto lease = bounded.find(*f.archive, *f.archive->root(0u));
    check(!f.store(bounded, 2u, &report, true, Policy::ValueAware) && !report.evicted_roots &&
        report.leased_candidate_skipped == 1u && bounded.stats().entry_count == 2u,
        "insufficient reclaim evicted roots or bypassed a live reader charge");
    lease = {};
    check(f.store(bounded, 2u, &report, true, Policy::ValueAware) && report.evicted_roots == 2u &&
        bounded.stats().entry_count == 1u && bounded.stats().retained_bytes <= small.maximum_bytes,
        "planned multi-victim admission exceeded the small retained quota");
    lease = bounded.find(*f.archive, *f.archive->root(2u));
    const auto retained = bounded.stats();
    GpuPaintArchiveInput changed;
    changed.base_page_capacity = f.origin->source_page_capacity + f.archive->page_capacity();
    tree(changed, changed.base_page_capacity, 2u, 4u, 3u);
    auto current = GpuPaintWorkingPageArchive::prepare(f.archive, 5u, f.origin->source_page_capacity, {changed});
    check(!bounded.find(*current, *current->root(2u)) && !bounded.stats().entry_count &&
        bounded.stats().retained_bytes == retained.retained_bytes &&
        bounded.stats().retained_nodes == retained.retained_nodes && bounded.stats().proof_mismatch_roots == 1u,
        "mismatched lookup revoked a reader or retired retained accounting early");
    check(!f.store(bounded, 0u, &report, true, Policy::ValueAware) &&
        report.outcome == Outcome::CapacityRejected && bounded.stats().retained_bytes == retained.retained_bytes,
        "retired leased storage escaped the local quota");
    {
        SurfacePaintHostMemoryScope foreign(1024u); lease = {};
        check(foreign.valid && !foreign.used_bytes && !bounded.stats().retained_bytes &&
            !bounded.stats().retained_nodes && !bounded.stats().payload_bytes && !bounded.stats().metadata_bytes,
            "retired lease released into a foreign scope or leaked accounting");
    }
    Cache::Options disabled; disabled.maximum_bytes = 1u; Cache tiny(disabled);
    check(!f.store(tiny, 0u, &report) && report.outcome == Outcome::OversizedRejected &&
        !tiny.stats().retained_bytes, "oversized artifact bypassed the configured cap");
}
void bounded_scan_and_prune_regression() {
    std::vector<uint32_t> depths(71u, 1u); depths.back() = 4u;
    Fixture f(depths);
    Cache::Options options; options.maximum_entries = 70u; options.maximum_bytes = 1u << 20u;
    Cache cache(options);
    std::array<Cache::Lease, 64u> leases;
    for (uint32_t facet = 0u; facet < 70u; ++facet) {
        check(f.store(cache, facet), "bounded scan fixture store");
        if (facet < leases.size()) leases[facet] = cache.find(*f.archive, *f.archive->root(facet));
    }
    Cache::AdmissionReport report;
    check(!f.store(cache, 70u, &report, true, Policy::ValueAware) &&
        report.candidate_examined == 64u && report.leased_candidate_skipped == 64u &&
        !report.evicted_roots && cache.stats().entry_count == 70u, "value scan exceeded its 64 candidate bound");
    leases[0] = {};
    check(f.store(cache, 70u, &report, true, Policy::ValueAware) && report.evicted_roots == 1u &&
        report.candidate_examined == 64u, "bounded value scan could not replace an available low-value root");
    GpuPaintArchiveInput clear;
    clear.base_page_capacity = f.origin->source_page_capacity + f.archive->page_capacity();
    for (uint32_t facet = 1u; facet < 71u; ++facet) { clear.facets.push_back(facet); clear.roots.push_back(uniform(0u)); }
    auto empty = GpuPaintWorkingPageArchive::prepare(f.archive, 71u, f.origin->source_page_capacity, {clear});
    auto prune = cache.prune_mismatches(*empty, 0u, 3u);
    check(prune.examined == 3u && prune.pruned_roots == 3u && !prune.done &&
        cache.stats().entry_count == 67u, "metadata prune ignored its visit bound");
    std::atomic<bool> cancelled{true};
    auto stopped = cache.prune_mismatches(*empty, prune.next_facet, 4096u, &cancelled);
    check(stopped.cancelled && !stopped.examined && stopped.next_facet == prune.next_facet,
        "metadata prune ignored cancellation or skipped unvisited roots");
    cancelled.store(false);
    while (!prune.done) prune = cache.prune_mismatches(*empty, prune.next_facet, 3u, &cancelled);
    check(!cache.stats().entry_count && cache.stats().retained_bytes > 0u &&
        cache.stats().pruned_roots == 70u, "metadata prune failed to clear all stale residents or lost live leases");
    for (auto& lease : leases) lease = {};
    check(!cache.stats().retained_bytes && !cache.stats().retained_nodes,
        "bounded prune reader retirement leaked the local retained quota");
}
void run() {
    const auto pool = SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes();
    const auto cache = Cache::globally_retained_bytes();
    density_and_lease_regression(); bounded_scan_and_prune_regression();
    check(Cache::globally_retained_bytes() == cache &&
        SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes() == pool,
        "artifact admission tests leaked process quota");
    std::cout << "PASS artifact admission density=1 bounded64=1 planned_eviction=1 leased_local_quota=1 metadata_prune=1\n";
}
} // namespace page_artifact_admission_tests
void run_page_artifact_admission_regressions() { page_artifact_admission_tests::run(); }
