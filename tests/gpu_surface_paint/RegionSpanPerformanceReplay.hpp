// Included after the common real-GL runtime and connected-fill fixtures.
#ifndef GPU_PAINT_TEST_REGION_SPAN_PERFORMANCE_REPLAY_HPP
#define GPU_PAINT_TEST_REGION_SPAN_PERFORMANCE_REPLAY_HPP
#include "RegressionMetrics.hpp"
#include <functional>
#include <set>

namespace {
constexpr uint32_t region_performance_packet_cells = 4096u;
struct RegionSpanWork {
    uint64_t gpu_batches = 0u, visited = 0u, cell_tests = 0u, last_completion = 0u;
    uint64_t peak_scratch = 0u, peak_residency = 0u;
    uint32_t checkpoints = 0u, first_slice_segments = 0u;
    double elapsed_ms = 0.;
};

TriangleSelector::TriangleSplittingData region_mask_annotation(unsigned depth)
{
    TriangleSelector::TriangleSplittingData data;
    const auto nibble = [&](unsigned value) {
        for (unsigned bit = 0u; bit < 4u; ++bit) data.bitstream.push_back((value & (1u << bit)) != 0u);
    };
    data.triangles_to_split.emplace_back(0, 0);
    const std::function<void(unsigned, unsigned)> encode = [&](unsigned level, unsigned last_child) {
        if (level == depth) { const unsigned state = last_child == 0u ? 1u : 2u;
            data.used_states[state] = true; nibble(state << 2u); return; }
        nibble(3u);
        // Persisted selector serialization traverses physical children in reverse.
        for (int physical = 3; physical >= 0; --physical)
            for (unsigned child = 0u; child < 4u; ++child)
                if (surface_paint_triangle_selector_child_index(SurfacePaintChild(child)) == physical)
                    encode(level + 1u, child);
    };
    encode(0u, 0u);
    return data;
}

SurfacePaintSparseStructuralStore region_import_selector(const TriangleSelector& selector)
{
    GpuPaintAuthorityReloadImportRequest request;
    request.volume_id = 199u; request.facet_count = 3u; request.new_epoch_revision = {1u,1u,1u,0u};
    request.structural_node_budget = 1000000u; request.allow_empty_value = true;
    GpuPaintSparseHierarchyStoreOwner store;
    GpuPaintAuthorityReloadImportReport report;
    require(gpu_paint_import_authority_store_from_annotation(selector.serialize(), request, store, report) ==
        GpuPaintAuthorityReloadImportStatus::Imported, "Region pressure exact CPU selector import");
    return std::move(store.store);
}

struct RegionSpanFixture {
    TriangleMesh mesh = connected_fill_mesh();
    Fixture gl_fixture{3u};
    GLuint work = 0u, publish = 0u;
    GpuPaintPersistentHierarchyWorkingRuntimeOptions options;
    SurfacePaintSparseStructuralStore baseline_store;
    std::shared_ptr<GpuPaintPagedStoreResidency> source;
    std::shared_ptr<GpuPaintCanonicalStoreOwner> owner;
    SurfacePaintHierarchySnapshot original;
    GpuPaintRegionEdit connected_edit;
    SurfacePaintHierarchySnapshot connected_reference;
    size_t selected = 0u;
    unsigned depth = 0u;
    uint64_t stroke = 701u;
    const std::vector<ColorRGBA> palette{{0.f,1.f,0.f,1.f}, {0.f,1.f,0.f,1.f},
        {1.f,1.f,0.f,1.f}, {1.f,0.f,0.f,1.f}, {0.f,0.f,1.f,1.f}};

    RegionSpanFixture(GLuint work_program, GLuint publish_program, unsigned level) :
        work(work_program), publish(publish_program), depth(level)
    {
        ConnectedFillProbe selector(mesh, palette);
        selector.deserialize(region_mask_annotation(level), true);
        selector.set_facet(2, EnforcerBlockerType(4)); // Disconnected untouched color must survive every transport.
        baseline_store = region_import_selector(selector);
        original = baseline_store.snapshot_receipt().snapshot();
        require(original.nodes.size() > (uint64_t(1u) << (level * 2u)),
            "Region pressure source must retain an actual full Mixed red tree");
        auto seed = BrushPageFillFixture::seed(false, 3u);
        seed.p0 = seed.p1 = Vec3f(2.f / 3.f, 2.f / 3.f, 0.f);
        const std::vector<GpuPaintStrokeBrushSample> seeds{seed};
        selector.simulate_failed_hover_attempt();
        const auto before = selector.serialize();
        require(selector.state_at(seed) == 2u && selector.build_gpu_region_edit(GpuPaintOperationKind::Fill,
            seed.p0, 0, 3u, -1.f, 0.f, connected_edit, &seeds) && selector.serialize() == before &&
            selector.has_no_hover_csr(), "pressure Fill must resolve the exact component without full-leaf hover CSR");
        ConnectedFillProbe oracle(mesh, palette);
        oracle.deserialize(before, true);
        selected = oracle.cpu_reference_fill(seeds, 3u); // Explicit original TriangleSelector bucket-fill.
        connected_reference = region_import_selector(oracle).snapshot_receipt().snapshot();
        require(connected_edit.cells.size() >= (level == 5u ? 128u : 512u) &&
            connected_edit.cells.size() <= selected, "pressure same-color component must contain hundreds/thousands of exact cells");
        options = gpu_paint_persistent_hierarchy_working_options_for_source(
            3u, true, kGpuPaintMemoryFallbackBudgetBytes, false, true);
        options.frontier_capacity = 8192u;
        options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = 8u;
        options.max_segment_cell_tests = options.continuation_max_segment_cell_tests = 512u;
        GpuPaintPagedStoreResidencyRequest request;
        request.receipt = baseline_store.snapshot_receipt(); request.revision = baseline_store.revision();
        request.identity = baseline_store.identity(); request.root_count = 3u;
        request.default_state = original.default_state;
        request.publish_program = publish; request.working_program = work;
        request.budget_bytes = options.total_residency_budget_bytes;
        source = std::make_shared<GpuPaintPagedStoreResidency>();
        require(source->stage(request), "Region pressure verified CPU Page source stage");
        wait_page_source(source); owner = source->canonical_store_owner();
        require(owner && owner->current_page_baseline().valid() && owner->history_size() == 0u,
            "Region pressure must start from a real immutable Page origin");
    }

    void sample(GpuPaintTest::CaseMetrics& metrics, const char* phase)
    {
        metrics.sample_host(phase, surface_paint_host_memory().stats().used_bytes);
        std::cout << "RegionSpanMemory phase=" << phase << " runtime_requested_gpu_bytes="
            << gpu_paint_persistent_hierarchy_working_owned_resident_bytes(gl_fixture.runtime)
            << " host_accounted_bytes=" << surface_paint_host_memory().stats().used_bytes << '\n';
    }

    SurfacePaintHierarchySnapshot reference(const GpuPaintRegionEdit& edit) const
    {
        SurfacePaintSparseHierarchy tree(original.default_state);
        require(surface_paint_hierarchy_from_canonical_snapshot(original, tree), "Region pressure independent CPU hierarchy");
        for (const auto& cell : edit.cells)
            require(tree.write_uniform(cell.key, SurfacePaintState(cell.target)), "Region pressure CPU exact per-cell assignment");
        return tree.snapshot();
    }

    void assert_history_arena(const GpuPaintPersistentHierarchyWorkingWire& wire) const
    {
        const auto& runtime = gl_fixture.runtime;
        require(runtime.history_node_segment.size() == runtime.uploaded_root_count &&
            runtime.history_node_root.size() == runtime.uploaded_root_count &&
            runtime.history_node_next.size() == runtime.uploaded_root_count,
            "span history arena must retain the dense uploaded-root bijection");
        std::set<uint32_t> heads;
        for (uint32_t segment = 0u; segment < runtime.uploaded_segment_count; ++segment) {
            require(segment < wire.segments.size(), "span history segment index must be local to the current wire epoch");
            const auto& descriptor = wire.segments[segment];
            heads.insert(descriptor.root_offset);
            require(runtime.history_node_segment.at(descriptor.root_offset) == segment,
                "Region span head must carry its actual descriptor index");
        }
        for (uint32_t root = 0u; root < runtime.uploaded_root_count; ++root) {
            require(runtime.history_node_root[root] == root, "span history member root index must survive append/checkpoint rebase");
            if (!heads.count(root))
                require(runtime.history_node_segment[root] == UINT32_MAX && runtime.history_node_next[root] == UINT32_MAX,
                    "span members must remain unlinked dummy arena nodes");
        }
        size_t linked = 0u;
        for (size_t facet = 0u; facet < runtime.history_facet_head.size(); ++facet) {
            uint32_t previous_segment = 0u; bool first = true;
            for (uint32_t node = runtime.history_facet_head[facet]; node != UINT32_MAX;
                 node = runtime.history_node_next.at(node)) {
                require(heads.count(node) != 0u && wire.roots.at(node).facet_id == facet &&
                    (first || previous_segment < runtime.history_node_segment[node]),
                    "facet history must link only ordered span heads for that source facet");
                first = false; previous_segment = runtime.history_node_segment[node];
                require(++linked <= heads.size(), "span history cannot contain a member or cycle");
            }
        }
        require(linked == heads.size(), "every Region span head must remain reachable exactly once");
    }

    RegionSpanWork apply(GpuPaintRegionEdit edit, bool singleton, bool compact, GpuPaintTest::CaseMetrics& metrics)
    {
        auto& runtime = gl_fixture.runtime;
        gpu_paint_persistent_hierarchy_working_release(runtime);
        const auto predecessor = owner->current_page_baseline();
        const auto old_cursor = owner->history_cursor();
        edit.base_revision = predecessor.revision;
        std::vector<GpuPaintPersistentHierarchyWorkingSegment> segments;
        require(gpu_paint_build_region_segments(edit, 3u, segments, 1u), "pressure Region production packet builder");
        if (!singleton) {
            std::set<uint32_t> facets;
            for (const auto& cell : edit.cells) facets.insert(cell.key.facet_id);
            require(segments.size() <= (edit.cells.size() + region_performance_packet_cells - 1u) /
                region_performance_packet_cells + facets.size(), "Region descriptor work must scale as ceil(K/4096)+R");
        } else {
            std::vector<GpuPaintPersistentHierarchyWorkingSegment> legacy;
            for (const auto& packet : segments)
                for (auto root : packet.roots) {
                    auto segment = packet; segment.roots.clear(); root.cx = 0;
                    segment.roots.push_back(root); legacy.push_back(std::move(segment));
                }
            segments = std::move(legacy);
            require(segments.size() == edit.cells.size(), "A/B reference must replay one exact legacy singleton descriptor per key");
        }
        GpuPaintPersistentHierarchyWorkingWire wire;
        GpuPaintPersistentHierarchyWorkingWireAppendState append;
        GpuPaintPersistentHierarchyWorkingReport wire_report;
        const uint32_t target = edit.cells.front().target;
        for (const auto& segment : segments)
            require(gpu_paint_append_persistent_hierarchy_working_wire(segment, target, 3u, wire, append, wire_report) ==
                GpuPaintPersistentHierarchyWorkingStatus::Success, "pressure actual Region wire admission");
        const size_t original_descriptors = wire.segments.size(), original_cells = wire.roots.size();
        GpuPaintPersistentHierarchyWorkingRuntimeReport report;
        begin_page_runtime(runtime, source, stroke++, options, work, report);
        RegionSpanWork result;
        const auto started = std::chrono::steady_clock::now();
        const auto deadline = started + std::chrono::seconds(90);
        const auto observe_admission = [&]() {
            if (result.first_slice_segments == 0u && report.slice_segment_count != 0u)
                result.first_slice_segments = report.slice_segment_count;
            result.peak_scratch = std::max(result.peak_scratch, report.scratch_bytes);
            result.peak_residency = std::max(result.peak_residency, report.total_residency_bytes);
        };
        const auto observe_poll = [&]() {
            const uint64_t completion = runtime.candidate.dispatch_pending ? runtime.candidate.completion_receipt_serial : 0u;
            const auto status = gpu_paint_persistent_hierarchy_working_poll(runtime, report);
            check_status(status, "Region span pressure poll");
            if (completion != 0u && completion != result.last_completion &&
                (status == Status::Success || status == Status::Paused) && !runtime.candidate.dispatch_pending) {
                result.last_completion = completion; ++result.gpu_batches;
                result.visited += report.visited_cell_count; result.cell_tests += report.segment_cell_test_count;
            }
            observe_admission();
        };
        const auto drain = [&](size_t accepted_prefix, bool archived) {
            for (;;) {
                require(std::chrono::steady_clock::now() < deadline, "Region span pressure finite driver drain");
                observe_poll();
                const auto view = gpu_paint_persistent_hierarchy_working_last_ready_view(runtime);
                const bool prefix = runtime.ready.publication_verified && !runtime.candidate.dispatch_pending &&
                    runtime.ready.applied_segment_count == accepted_prefix && runtime.ready.update_serial == 1u;
                if (prefix && (!archived || (!runtime.cow_checkpoint_required && view.cow_parent_page_cache &&
                        view.cow_root_override_count == 0u && view.cow_override_page_count == 0u))) break;
                check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, work, 1u, options, report),
                    "Region span pressure dispatch");
                // Admission bytes live in the dispatch report; polling may
                // replace it with completion evidence that has no allocation plan.
                observe_admission();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        };
        if (compact) {
            require(wire.segments.size() >= 3u, "rebase fixture needs at least three actual same-facet spans");
            options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = 1u;
            drain(2u, false); assert_history_arena(wire);
            runtime.cow_checkpoint_required = true;
            runtime.cow_checkpoint_page_capacity_hint = 0u;
            drain(2u, true); assert_history_arena(wire);
            GpuPaintPersistentHierarchyWorkingWire suffix;
            GpuPaintPersistentHierarchyWorkingWireAppendState suffix_append;
            const auto removed_roots = wire.segments[1u].root_offset;
            require(gpu_paint_compact_persistent_hierarchy_working_wire_prefix(wire, append, 1u, 3u,
                suffix, suffix_append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success &&
                gpu_paint_persistent_hierarchy_working_rebase_compacted_wire(runtime, wire, suffix, 1u,
                    removed_roots, 1u, report) == Status::Success,
                "Region span checkpoint must rebase the actual retained arena/wire suffix");
            wire = std::move(suffix); append = std::move(suffix_append);
            assert_history_arena(wire);
        }
        drain(wire.segments.size(), false); assert_history_arena(wire);
        sample(metrics, singleton ? "legacy_singleton_work_complete" : "packed_span_work_complete");
        runtime.cow_checkpoint_required = true; runtime.cow_checkpoint_page_capacity_hint = 0u;
        drain(wire.segments.size(), true); assert_history_arena(wire);
        result.checkpoints = runtime.cow_checkpoint_count;
        auto revision = predecessor.revision; ++revision.commit_revision; revision.stroke_id = runtime.stroke_id;
        require(gpu_paint_persistent_hierarchy_working_begin_page_receipt_candidate(runtime, revision, 3u,
            predecessor.default_state, 1u, GpuPaintCanonicalPageAuthorityOperation::RegionCells, owner),
            "pressure native Page receipt begin");
        GpuPaintCanonicalPageReceiptShadowReport candidate;
        auto candidate_status = gpu_paint_persistent_hierarchy_working_page_receipt_shadow_status(runtime, candidate);
        while (candidate_status == GpuPaintCanonicalPageReceiptShadowStatus::Pending) {
            require(std::chrono::steady_clock::now() < deadline, "Region span native receipt finite completion");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            candidate_status = gpu_paint_persistent_hierarchy_working_page_receipt_shadow_status(runtime, candidate);
        }
        const auto receipt = candidate.target_page_receipt;
        require(candidate_status == GpuPaintCanonicalPageReceiptShadowStatus::Match && receipt &&
            receipt->authority_eligible() && !receipt->compatibility_identity_available() &&
            owner->current_page_baseline().receipt == predecessor.receipt && owner->history_cursor() == old_cursor,
            "Region pressure receipt must prove native Page authority before publication without a CPU compatibility barrier");
        publish_page_result(owner, receipt);
        require(owner->history_cursor() == old_cursor + 1u && owner->history_size() == old_cursor + 1u,
            "all selected Region cells must publish exactly one Page/history transaction");
        source = stage_current_page(owner, work, publish, options);
        result.elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        const uint64_t linear_work = original.nodes.size() + uint64_t(original_cells) * (depth + 3u);
        if (!singleton) {
            require(result.gpu_batches > 0u && result.visited <= 8u * linear_work && result.cell_tests <= 16u * linear_work,
                "Region GPU visited/test work must remain linear in source nodes plus K times key depth");
            require(result.gpu_batches <= (16u * linear_work + 511u) / 512u + 8u * original_descriptors + 16u &&
                result.checkpoints <= (compact ? 2u : 1u), "Region GPU batches/checkpoints must not scale per selected key");
            require(result.peak_scratch > 0u && result.peak_residency > 0u &&
                result.peak_scratch <= options.scratch_budget_bytes &&
                result.peak_residency <= options.total_residency_budget_bytes,
                "span optimization must stay inside the unchanged production scratch/residency budgets");
        }
        std::cout << "RegionSpanWork mode=" << (singleton ? "legacy_singleton" : "packed_span") << " depth=" << depth
            << " source_nodes=" << original.nodes.size() << " selected_component_leaves=" << selected
            << " wire_cells=" << original_cells << " descriptors=" << original_descriptors << " gpu_batches=" << result.gpu_batches
            << " visited=" << result.visited << " cell_tests=" << result.cell_tests << " linear_work_basis=" << linear_work
            << " checkpoints=" << result.checkpoints << " peak_requested_scratch=" << result.peak_scratch
            << " scratch_budget=" << options.scratch_budget_bytes << " peak_requested_residency=" << result.peak_residency
            << " residency_budget=" << options.total_residency_budget_bytes << " elapsed_ms=" << result.elapsed_ms << '\n';
        sample(metrics, "span_native_page_history_published");
        return result;
    }

    void navigate(GpuPaintCanonicalStoreHistoryDirection direction, const SurfacePaintHierarchySnapshot& expected)
    {
        GpuPaintCanonicalStoreHistoryPreflight preflight;
        GpuPaintCanonicalPageBaseline target; GpuPaintCanonicalStoreShadowReport report;
        require(owner->prepare_page_history_transition(direction, preflight, target, report) ==
                GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
            owner->commit_history_transition(preflight, report) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched,
            "Region span real Page Undo/Redo transition");
        source = stage_current_page(owner, work, publish, options);
        require(page_snapshot(owner->current_page_baseline().receipt) == expected,
            "Region span Undo/Redo must restore the complete immutable canonical value");
    }
};

void region_span_pressure(GLuint work, GLuint publish, unsigned depth, bool rebase, GpuPaintTest::CaseMetrics& metrics)
{
    RegionSpanFixture fixture(work, publish, depth);
    fixture.sample(metrics, "mixed_redtree_page_and_original_cpu_bucket_oracle");
    auto edit = fixture.connected_edit;
    if (rebase) {
        // Equivalent subdivision increases transport K without changing the
        // selected connected component or its independently computed CPU fill.
        std::vector<GpuPaintRegionCell> fine;
        for (const auto& cell : edit.cells)
            for (uint32_t child = 0u; child < 4u; ++child) {
                SurfacePaintCellKey key;
                require(surface_paint_child_cell_key(cell.key, SurfacePaintChild(child), key), "span pressure equivalent descendant keys");
                fine.push_back({key, cell.target});
            }
        edit.cells = std::move(fine);
    }
    fixture.apply(edit, false, rebase, metrics);
    const auto filled = page_snapshot(fixture.owner->current_page_baseline().receipt);
    require(filled == fixture.connected_reference,
        "Region packed GPU Page must exactly match the original CPU connected-color bucket fill");
    fixture.navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, fixture.original);
    fixture.navigate(GpuPaintCanonicalStoreHistoryDirection::Redo, filled);
    fixture.navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, fixture.original);
    for (auto& cell : edit.cells) cell.target = 0u;
    const auto erased_reference = fixture.reference(edit);
    fixture.apply(edit, false, false, metrics);
    require(page_snapshot(fixture.owner->current_page_baseline().receipt) == erased_reference && fixture.owner->history_size() == 1u,
        "new span erase after Undo must replace the redo branch with one exact Page");
    fixture.navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, fixture.original);
    fixture.navigate(GpuPaintCanonicalStoreHistoryDirection::Redo, erased_reference);
    fixture.sample(metrics, "span_undo_redo_branch_and_erase_verified");
}

void region_span_mixed_quantum_ab(GLuint work, GLuint publish, GpuPaintTest::CaseMetrics& metrics)
{
    RegionSpanFixture grouped(work, publish, 5u), tiny(work, publish, 5u);
    auto edit = grouped.connected_edit;
    edit.cells.resize(8u);
    for (const auto& cell : edit.cells)
        require(cell.key.facet_id == 0u, "mixed Region scheduling fixture starts with one multi-leaf facet");
    edit.cells.push_back({SurfacePaintCellKey{1u, 0u, 0u}, 4u});
    edit.cells.push_back({SurfacePaintCellKey{2u, 0u, 0u}, 2u});
    const auto expected = grouped.reference(edit);
    // The same exact spans use either a one-descriptor reference or the real
    // production leaf-record quantum. Neither path changes shader work caps.
    grouped.options.page_native_height_fast_path = false;
    tiny.options.page_native_height_fast_path = false;
    grouped.options.max_segments_per_continuation_slice = grouped.options.max_segments_per_catch_up_slice = 1u;
    tiny.options.max_segments_per_continuation_slice = tiny.options.max_segments_per_catch_up_slice = 1u;
    grouped.options.max_single_root_segments_per_slice = 4096u;
    grouped.options.max_single_root_segments_per_catch_up_slice = 8192u;
    tiny.options.max_single_root_segments_per_slice = tiny.options.max_single_root_segments_per_catch_up_slice = 0u;
    const auto batched = grouped.apply(edit, false, false, metrics);
    const auto reference = tiny.apply(edit, false, false, metrics);
    require(batched.first_slice_segments == 3u && reference.first_slice_segments == 1u,
        "actual GPU mixed Region batch must admit all ten leaf records across three complete facet descriptors");
    require(page_snapshot(grouped.owner->current_page_baseline().receipt) == expected &&
        page_snapshot(tiny.owner->current_page_baseline().receipt) == expected,
        "mixed record-budget and tiny-descriptor GPU batches must produce the same complete Page");
    grouped.navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, grouped.original);
    grouped.navigate(GpuPaintCanonicalStoreHistoryDirection::Redo, expected);
    tiny.navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, tiny.original);
    tiny.navigate(GpuPaintCanonicalStoreHistoryDirection::Redo, expected);
    std::cout << "RegionMixedQuantum records=10 descriptors=3 first_grouped=" << batched.first_slice_segments
        << " first_reference=" << reference.first_slice_segments << " grouped_batches=" << batched.gpu_batches
        << " reference_batches=" << reference.gpu_batches << '\n';
}

void region_span_legacy_ab(GLuint work, GLuint publish, GpuPaintTest::CaseMetrics& metrics)
{
    RegionSpanFixture packed(work, publish, 5u), legacy(work, publish, 5u);
    auto edit = packed.connected_edit; edit.cells.resize(128u);
    const auto expected = packed.reference(edit);
    const auto batched = packed.apply(edit, false, false, metrics);
    const auto singleton = legacy.apply(edit, true, false, metrics);
    require(page_snapshot(packed.owner->current_page_baseline().receipt) == expected &&
        page_snapshot(legacy.owner->current_page_baseline().receipt) == expected,
        "packed/singleton A/B must produce the identical complete CPU reference Page");
    require(batched.gpu_batches * 2u <= singleton.gpu_batches && batched.cell_tests * 2u <= singleton.cell_tests,
        "packing must at least halve actual completed GPU submissions and cell tests on the same 128-cell exact input");
    std::cout << "RegionSpanRelativeWork selected_cells=128 packed_batches=" << batched.gpu_batches
        << " singleton_batches=" << singleton.gpu_batches << " packed_cell_tests=" << batched.cell_tests
        << " singleton_cell_tests=" << singleton.cell_tests << '\n';
    region_span_mixed_quantum_ab(work, publish, metrics);
}
} // namespace

void test_region_span_performance_runtime(GLuint work, GLuint publish, const char* output)
{
    GpuPaintTest::RegressionMetrics metrics("region_span_performance_gl",
        "real hidden OpenGL exact Page/history; structural work assertions enforced; process and requested GPU budgets, no physical VRAM measurement");
    metrics.run("depth5_connected_mask_exact_page_history", [&](auto& sample) { region_span_pressure(work, publish, 5u, false, sample); });
    metrics.run("depth6_multispan_checkpoint_rebase_exact_page_history", [&](auto& sample) { region_span_pressure(work, publish, 6u, true, sample); });
    metrics.run("128_exact_cells_packed_vs_legacy_gpu_work", [&](auto& sample) { region_span_legacy_ab(work, publish, sample); });
    if (output && *output) metrics.write(output);
    require(metrics.passed(), "Region span real-GL performance regression failed");
}
#endif
