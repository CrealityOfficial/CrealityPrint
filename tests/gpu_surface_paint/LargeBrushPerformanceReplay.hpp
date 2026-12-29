// Included after the common production GL fixtures. The large test has a
// genuine 8,461,756-root Page domain and a real local grid, not a full 8M mesh.
#ifndef GPU_PAINT_TEST_LARGE_BRUSH_PERFORMANCE_REPLAY_HPP
#define GPU_PAINT_TEST_LARGE_BRUSH_PERFORMANCE_REPLAY_HPP
#include "RegressionMetrics.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Working/PersistentHierarchySegmentBuilder.hpp"
#include <cstring>
#include <set>

namespace {
TriangleMesh large_brush_local_grid(uint32_t facets)
{
    constexpr uint32_t width = 128u;
    const uint32_t cells = (facets + 1u) / 2u, rows = (cells + width - 1u) / width;
    indexed_triangle_set source;
    for (uint32_t y = 0u; y <= rows; ++y)
        for (uint32_t x = 0u; x <= width; ++x) source.vertices.emplace_back(float(x), float(y), 0.f);
    for (uint32_t i = 0u; i < cells; ++i) {
        const int a = int((i / width) * (width + 1u) + i % width), b = a + 1, c = a + int(width) + 1;
        source.indices.emplace_back(a, b, c);
        if (source.indices.size() < facets) source.indices.emplace_back(b, c + 1, c);
    }
    return TriangleMesh(source);
}

struct LargeBrushWork {
    uint64_t submissions = 0u, visited = 0u, cell_tests = 0u, last_completion = 0u;
    uint64_t wire_upload_bytes = 0u, history_patch_bytes = 0u;
    uint64_t wire_full_uploads = 0u, history_full_uploads = 0u, node_append_uploads = 0u;
    uint64_t peak_scratch = 0u, peak_residency = 0u;
    uint32_t maximum_seeded_delta = 0u, seeded_publications = 0u;
    double elapsed_ms = 0.;
};

struct LargeBrushFixture {
    uint32_t roots = 0u, local_facets = 0u;
    TriangleMesh mesh;
    Fixture fixture;
    GLuint work = 0u, publish = 0u;
    GpuPaintPersistentHierarchyWorkingRuntimeOptions options;
    SurfacePaintSparseStructuralStore initial_store;
    std::shared_ptr<GpuPaintPagedStoreResidency> source;
    std::shared_ptr<GpuPaintCanonicalStoreOwner> owner;
    SurfacePaintFacetTopology topology;
    GpuPaintPersistentHierarchySegmentGeometry geometry;
    PaintFacetReachabilityScratch reachability;
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingWireAppendState append;
    uint64_t stroke = 901u;
    std::chrono::steady_clock::time_point receipt_ready_at;
    double terminal_receipt_ms = 0., publication_rearm_ms = 0., oracle_projection_ms = 0.;

    LargeBrushFixture(GLuint work_program, GLuint publish_program, uint32_t domain_roots, uint32_t local) :
        roots(domain_roots), local_facets(local), mesh(large_brush_local_grid(local)), fixture(domain_roots),
        work(work_program), publish(publish_program)
    {
        require(roots > local_facets && mesh.its.indices.size() == local_facets, "large Brush logical/local fixture shape");
        PaintTopologyBuildReport topology_report;
        GpuPaintPersistentHierarchySegmentBuildReport geometry_report;
        require(surface_paint_build_facet_topology(mesh.its, topology, topology_report) == PaintTopologyBuildResult::Success &&
            gpu_paint_prepare_persistent_hierarchy_segment_geometry(mesh, topology,
                make_surface_paint_transform_metric(Transform3d::Identity()), geometry, geometry_report) ==
                GpuPaintPersistentHierarchySegmentBuildStatus::Success, "large Brush real local topology/geometry preparation");
        SurfacePaintSparseHierarchy initial;
        require(initial.write_uniform(surface_paint_root_cell_key(roots - 1u), SurfacePaintState(4u)) &&
            SurfacePaintSparseStructuralStore::build({1u,1u,1u,0u}, 1000000u, initial, initial_store) ==
                SurfacePaintSparseStructuralStoreStatus::Applied, "large Brush untouched far-root paint origin");
        options = gpu_paint_persistent_hierarchy_working_options_for_source(
            roots, false, kGpuPaintMemoryFallbackBudgetBytes, true, true);
        options.frontier_capacity = 65'536u;
        // More than one cold/READY-seeded slice is required for the RED. The
        // old unconditional ordered32 cap did not affect the first cold slice.
        options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = 256u;
        options.max_single_root_segments_per_slice = options.max_single_root_segments_per_catch_up_slice = 256u;
        GpuPaintPagedStoreResidencyRequest request;
        request.receipt = initial_store.snapshot_receipt(); request.revision = initial_store.revision();
        request.identity = initial_store.identity(); request.root_count = roots; request.default_state = SurfacePaintState::Unpainted;
        request.publish_program = publish; request.working_program = work;
        request.budget_bytes = options.total_residency_budget_bytes;
        // No fictitious external bytes: only local input geometry exists here.
        source = std::make_shared<GpuPaintPagedStoreResidency>();
        require(source->stage(request), "large Brush real large-domain Page stage");
        wait_page_source(source); owner = source->canonical_store_owner();
        require(owner && owner->current_page_baseline().root_count == roots && owner->history_size() == 0u,
            "large Brush must own a genuine full root-domain Page baseline");
    }

    void sample(GpuPaintTest::CaseMetrics& metrics, const char* phase)
    {
        metrics.sample_host(phase, surface_paint_host_memory().stats().used_bytes);
        std::cout << "LargeBrushMemory phase=" << phase << " logical_roots=" << roots << " local_mesh_facets=" << local_facets
            << " runtime_requested_gpu_bytes=" << gpu_paint_persistent_hierarchy_working_owned_resident_bytes(fixture.runtime)
            << " host_accounted_bytes=" << surface_paint_host_memory().stats().used_bytes << '\n';
    }

    std::vector<GpuPaintPersistentHierarchyWorkingSegment> segments(uint32_t target)
    {
        GpuPaintStrokeBrushSample sample;
        sample.mode = GpuPaintStrokeBrushMode::Sphere; sample.cursor_type = TriangleSelector::SPHERE;
        sample.radius = 256.f; sample.state_value = target;
        sample.p0 = sample.p1 = Vec3f(1.f / 3.f, 1.f / 3.f, 0.f);
        sample.dir = Vec3f(0.f,0.f,-1.f); sample.facet_hint = sample.seed_cell_id = 0;
        require(gpu_paint_compute_facet_barycentric(mesh, 0u, sample.p0, sample.hit_barycentric),
            "large Brush production barycentric input");
        GpuPaintPersistentHierarchyWorkingSegment segment;
        GpuPaintPersistentHierarchySegmentBuildReport report;
        require(gpu_paint_build_persistent_hierarchy_working_segment(mesh, topology, geometry, sample,
            surface_paint_default_precision_contract(), segment, report, &reachability) ==
                GpuPaintPersistentHierarchySegmentBuildStatus::Success && segment.roots.size() == local_facets &&
            report.reached_facet_count == local_facets, "large Brush must reach every real local-grid facet through the production builder");
        std::vector<GpuPaintPersistentHierarchyWorkingSegment> result;
        GpuPaintPagedBrushBatchReport partition;
        const auto baseline = source->page_baseline();
        require(gpu_paint_partition_paged_brush_segment(std::move(segment), baseline.archive.get(), result, &partition) &&
            partition.max_batch_roots <= kGpuPaintPagedBrushRootsPerBatch,
            "large Brush must use the actual archive-aware frozen input partition");
        std::cout << "LargeBrushInput logical_roots=" << roots << " local_grid_facets=" << local_facets
            << " reached_facets=" << report.reached_facet_count << " examined_edges=" << report.examined_edge_count
            << " descriptors=" << result.size() << " max_roots_per_descriptor=" << partition.max_batch_roots << '\n';
        return result;
    }

    void reset_wire()
    {
        wire = {}; append.reset(); // Match the persistent production session's epoch reuse between strokes.
    }
    void append_segments(const std::vector<GpuPaintPersistentHierarchyWorkingSegment>& input,
        size_t first, size_t last, uint32_t target)
    {
        GpuPaintPersistentHierarchyWorkingReport report;
        for (size_t i = first; i < last; ++i)
            require(gpu_paint_append_persistent_hierarchy_working_wire(input[i], target, roots, wire, append, report) ==
                GpuPaintPersistentHierarchyWorkingStatus::Success, "large Brush actual immutable wire append");
    }

    SurfacePaintHierarchySnapshot expected(uint32_t target) const
    {
        std::vector<SurfacePaintHierarchyNodeSnapshot> nodes;
        for (uint32_t facet = 0u; facet < local_facets; ++facet)
            nodes.push_back({surface_paint_root_cell_key(facet), SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState(target)});
        nodes.push_back({surface_paint_root_cell_key(roots - 1u), SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState(4u)});
        SurfacePaintHierarchySnapshot result; result.nodes.assign(nodes.begin(), nodes.end());
        require(surface_paint_hierarchy_snapshot_is_valid(result), "large Brush independent fully-covered root oracle grammar");
        return result;
    }

    void drain(uint64_t serial, LargeBrushWork& result, bool require_large_seeded, bool red_only = false)
    {
        auto& runtime = fixture.runtime;
        GpuPaintPersistentHierarchyWorkingRuntimeReport report;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(90);
        uint32_t previous_ready = runtime.ready.publication_verified && runtime.ready.update_serial == serial ?
            runtime.ready.applied_segment_count : 0u;
        bool checked_seeded = false;
        for (;;) {
            require(std::chrono::steady_clock::now() < deadline, "large Brush finite GPU drain");
            const uint64_t completion = runtime.candidate.dispatch_pending ? runtime.candidate.completion_receipt_serial : 0u;
            const bool seeded = runtime.candidate.seeded_from_ready;
            const auto polled = gpu_paint_persistent_hierarchy_working_poll(runtime, report);
            check_status(polled, "large Brush poll");
            if (completion && completion != result.last_completion && !runtime.candidate.dispatch_pending &&
                (polled == Status::Success || polled == Status::Paused)) {
                result.last_completion = completion; result.visited += report.visited_cell_count;
                result.cell_tests += report.segment_cell_test_count;
            }
            if (runtime.ready.publication_verified && runtime.ready.update_serial == serial &&
                runtime.ready.applied_segment_count > previous_ready) {
                const auto delta = runtime.ready.applied_segment_count - previous_ready;
                if (previous_ready != 0u && (seeded || runtime.ready.seeded_from_ready || report.seeded_from_ready)) {
                    ++result.seeded_publications; result.maximum_seeded_delta = std::max(result.maximum_seeded_delta, delta);
                    if (require_large_seeded && !checked_seeded) {
                        std::cout << "LargeBrushSeededGate previous_prefix=" << previous_ready << " next_prefix="
                            << runtime.ready.applied_segment_count << " delta=" << delta << " required_greater_than=32\n";
                        require(delta > 32u,
                            "LEGACY_DISTINCT_BRUSH_32_CAP_RED: READY-seeded disjoint packet must retain its full independent quantum");
                        checked_seeded = true;
                        if (red_only) return;
                    }
                }
                previous_ready = runtime.ready.applied_segment_count;
            }
            if (runtime.ready.publication_verified && !runtime.ready.continuation_pending && !runtime.candidate.dispatch_pending &&
                runtime.ready.applied_segment_count == wire.segments.size() && runtime.ready.update_serial == serial) break;
            if (!runtime.candidate.dispatch_pending) {
                const auto status = gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, work, serial, options, report);
                check_status(status, "large Brush dispatch");
                if (runtime.candidate.dispatch_pending) ++result.submissions;
                result.wire_upload_bytes += report.wire_upload_bytes;
                result.history_patch_bytes += report.history_patch_upload_bytes;
                result.wire_full_uploads += report.wire_full_upload_call_count;
                result.history_full_uploads += report.history_full_upload_call_count;
                result.node_append_uploads += report.history_node_append_upload_call_count;
                if (runtime.candidate.dispatch_pending) {
                    result.peak_scratch = std::max(result.peak_scratch, report.scratch_bytes);
                    result.peak_residency = std::max(result.peak_residency, report.total_residency_bytes);
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        require(!require_large_seeded || checked_seeded,
            "large Brush performance proof must exercise a genuine READY-seeded suffix, not only a cold dispatch");
    }

    SurfacePaintHierarchySnapshot publish_result(uint64_t serial, GpuPaintTest::CaseMetrics* metrics = nullptr)
    {
        const auto before = owner->current_page_baseline(); const auto cursor = owner->history_cursor();
        const auto seal_started = std::chrono::steady_clock::now();
        const auto receipt = seal_page_result(fixture.runtime, wire, work, options, owner,
            GpuPaintCanonicalPageAuthorityOperation::Brush, serial);
        receipt_ready_at = std::chrono::steady_clock::now();
        terminal_receipt_ms = std::chrono::duration<double, std::milli>(receipt_ready_at - seal_started).count();
        require(!receipt->compatibility_identity_available() && owner->history_cursor() == cursor &&
            owner->current_page_baseline().receipt == before.receipt, "large Brush native receipt must remain private until publication");
        if (metrics) sample(*metrics, "terminal_native_receipt_ready_before_oracle_projection");
        const auto publication_started = std::chrono::steady_clock::now();
        publish_page_result(owner, receipt);
        require(owner->history_cursor() == cursor + 1u && owner->history_size() == cursor + 1u,
            "one large-domain stroke must create one immutable Page/history entry");
        source = stage_current_page(owner, work, publish, options);
        publication_rearm_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - publication_started).count();
        if (metrics) sample(*metrics, "native_page_published_and_next_source_rearmed");
        const auto projection_started = std::chrono::steady_clock::now();
        const auto result = page_snapshot(receipt);
        oracle_projection_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - projection_started).count();
        if (metrics) sample(*metrics, "test_oracle_exact_store_projection_complete");
        return result;
    }

    void navigate(GpuPaintCanonicalStoreHistoryDirection direction, const SurfacePaintHierarchySnapshot& expected_value)
    {
        GpuPaintCanonicalStoreHistoryPreflight preflight; GpuPaintCanonicalPageBaseline target;
        GpuPaintCanonicalStoreShadowReport report;
        require(owner->prepare_page_history_transition(direction, preflight, target, report) ==
                GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
            owner->commit_history_transition(preflight, report) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched,
            "large Brush actual Page history transition");
        source = stage_current_page(owner, work, publish, options);
        require(page_snapshot(owner->current_page_baseline().receipt) == expected_value,
            "large Brush Undo/Redo must restore all exact local and untouched far paint");
    }
};

void large_brush_domain_replay(GLuint work, GLuint publish, uint32_t local_facets, bool red_only,
    GpuPaintTest::CaseMetrics& metrics)
{
    LargeBrushFixture fixture(work, publish, 8'461'756u, local_facets);
    fixture.sample(metrics, "large_page_domain_and_real_local_grid_ready");
    std::vector<SurfacePaintHierarchySnapshot> results;
    const void* epoch_storage = nullptr;
    for (uint32_t target : {2u, 3u}) {
        const auto started = std::chrono::steady_clock::now();
        const auto input = fixture.segments(target);
        require(input.size() > 512u, "large Brush must have multiple real packets beyond cold and ordered32 prefixes");
        fixture.reset_wire(); fixture.append_segments(input, 0u, input.size(), target);
        if (epoch_storage) require(fixture.append.frontier_visit_epochs.data() == epoch_storage,
            "warm consecutive strokes must reuse the real model-sized append epoch allocation");
        epoch_storage = fixture.append.frontier_visit_epochs.data();
        const auto input_prepare_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - started).count();
        fixture.sample(metrics, "production_brush_input_prepared_and_frozen");
        GpuPaintPersistentHierarchyWorkingRuntimeReport report;
        const auto frozen_started = std::chrono::steady_clock::now();
        begin_page_runtime(fixture.fixture.runtime, fixture.source, fixture.stroke++, fixture.options, work, report);
        const auto begin_ready = std::chrono::steady_clock::now();
        const auto runtime_begin_ms = std::chrono::duration<double, std::milli>(begin_ready - frozen_started).count();
        LargeBrushWork counters;
        fixture.drain(1u, counters, true, red_only);
        const auto work_drain_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - begin_ready).count();
        if (red_only) return;
        results.push_back(fixture.publish_result(1u, &metrics));
        const auto frozen_input_to_receipt_ms = std::chrono::duration<double, std::milli>(
            fixture.receipt_ready_at - frozen_started).count();
        counters.elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        require(results.back() == fixture.expected(target),
            "large Brush Page must exactly match fully-covered production geometry and retain the far-root original paint");
        const uint64_t packet_bound = (input.size() + 255u) / 256u;
        require(counters.maximum_seeded_delta > 32u && counters.seeded_publications > 0u &&
            counters.submissions <= packet_bound * 2u + 2u && counters.visited <= uint64_t(local_facets) * 4u &&
            counters.cell_tests <= uint64_t(local_facets) * 8u,
            "large-domain local Brush GPU submissions/visited/tests must scale with independent local work, not the ordered32 cap or source domain");
        require(counters.peak_scratch > 0u && counters.peak_residency > 0u &&
            counters.peak_scratch <= fixture.options.scratch_budget_bytes &&
            counters.peak_residency <= fixture.options.total_residency_budget_bytes,
            "large-domain Brush must stay inside unchanged production scratch/residency budgets");
        std::cout << "LargeBrushWork logical_roots=" << fixture.roots << " local_mesh_facets=" << local_facets
            << " target=" << target << " descriptors=" << input.size() << " gpu_submissions=" << counters.submissions
            << " seeded_publications=" << counters.seeded_publications << " max_seeded_delta=" << counters.maximum_seeded_delta
            << " visited=" << counters.visited << " cell_tests=" << counters.cell_tests << " wire_upload_bytes=" << counters.wire_upload_bytes
            << " history_patch_bytes=" << counters.history_patch_bytes << " scratch_requested_peak=" << counters.peak_scratch
            << " scratch_budget=" << fixture.options.scratch_budget_bytes << " residency_requested_peak=" << counters.peak_residency
            << " residency_budget=" << fixture.options.total_residency_budget_bytes << " checkpoint_count="
            << fixture.fixture.runtime.cow_checkpoint_count << " input_prepare_ms=" << input_prepare_ms
            << " runtime_begin_ms=" << runtime_begin_ms << " work_drain_ms=" << work_drain_ms
            << " terminal_receipt_ms=" << fixture.terminal_receipt_ms
            << " frozen_input_to_receipt_ms=" << frozen_input_to_receipt_ms
            << " publication_rearm_ms=" << fixture.publication_rearm_ms
            << " test_oracle_projection_ms=" << fixture.oracle_projection_ms
            << " input_to_verified_snapshot_ms=" << counters.elapsed_ms << '\n';
        fixture.sample(metrics, target == 2u ? "first_distinct_brush_native_page" : "warm_second_distinct_brush_native_page");
    }
    fixture.navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, results.front());
    fixture.navigate(GpuPaintCanonicalStoreHistoryDirection::Redo, results.back());
    fixture.sample(metrics, "large_domain_exact_undo_redo_and_far_paint_verified");
}

// Query actual GL allocation sizes, deduplicating aliases within this boundary.
// Private shared-parent handles remain internal; owned_resident_bytes below
// adds their actual retained metadata rather than a recomputed planned shape.
uint64_t large_brush_unique_buffer_bytes(std::initializer_list<GLuint> buffers)
{
    GLint previous = 0;
    glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous);
    std::set<GLuint> seen;
    uint64_t total = 0u;
    for (const auto buffer : buffers) {
        if (!buffer || !seen.insert(buffer).second) continue;
        require(glIsBuffer(buffer), "retained READY inventory must contain live GL allocations");
        glBindBuffer(GL_COPY_READ_BUFFER, buffer);
        GLint64 bytes = 0;
        glGetBufferParameteri64v(GL_COPY_READ_BUFFER, GL_BUFFER_SIZE, &bytes);
        require(bytes > 0, "retained READY actual GL allocation size query");
        total += uint64_t(bytes);
    }
    glBindBuffer(GL_COPY_READ_BUFFER, GLuint(previous));
    require(glGetError() == GL_NO_ERROR && total > 0u, "retained READY deduplicated allocation inventory");
    return total;
}

void large_brush_retained_ready_residency_replay(GLuint work, GLuint publish, GpuPaintTest::CaseMetrics& metrics)
{
    LargeBrushFixture fixture(work, publish, 256u, 128u);
    auto& runtime = fixture.fixture.runtime;
    const auto input = fixture.segments(2u);
    const auto original_scratch = fixture.options.scratch_budget_bytes;
    const auto original_residency = fixture.options.total_residency_budget_bytes;
    // Queue capacity and COW root capacity are independent. Exercise the
    // original two real publication sizes explicitly, including the smaller
    // inactive candidate reused under the strict residency budget below.
    fixture.options.cow_root_override_initial_capacity = 64u;
    fixture.options.frontier_capacity = 64u;
    fixture.options.max_segments_per_continuation_slice = fixture.options.max_segments_per_catch_up_slice = 1u;
    fixture.options.max_single_root_segments_per_slice = fixture.options.max_single_root_segments_per_catch_up_slice = 1u;
    fixture.reset_wire(); fixture.append_segments(input, 0u, 1u, 2u);
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    begin_page_runtime(runtime, fixture.source, fixture.stroke++, fixture.options, work, report);
    LargeBrushWork first;
    fixture.drain(1u, first, false);
    require(runtime.ready.publication_verified && runtime.ready.applied_segment_count == 1u &&
        runtime.ready.cow_root_override_capacity == 64u, "residency pressure must start from a real 64-root-capacity READY publication");
    fixture.append_segments(input, 1u, 2u, 2u);
    runtime.cow_root_override_capacity_hint = 128u;
    fixture.options.frontier_capacity = runtime.frontier_capacity_hint = 128u;
    fixture.options.max_segments_per_continuation_slice = fixture.options.max_segments_per_catch_up_slice = 2u;
    fixture.options.max_single_root_segments_per_slice = fixture.options.max_single_root_segments_per_catch_up_slice = 2u;
    runtime.continuation_segment_batch_limit = 2u;
    LargeBrushWork second;
    fixture.drain(2u, second, false);
    require(runtime.ready.publication_verified && runtime.ready.applied_segment_count == 2u &&
        runtime.ready.cow_root_override_capacity == 128u && runtime.candidate.publication_verified &&
        runtime.candidate.applied_segment_count == 1u && runtime.candidate.cow_root_override_capacity == 64u &&
        !runtime.candidate.dispatch_pending && !runtime.candidate.work_continuation_pending,
        "retained READY regression needs two differently sized genuine ping-pong publications");
    const auto ready_header = runtime.ready.hierarchy.header_ssbo;
    const auto candidate_header = runtime.candidate.hierarchy.header_ssbo;
    const auto segment_buffer = runtime.segment_ssbo, root_buffer = runtime.fixed_root_ssbo;
    const auto head_buffer = runtime.history_facet_head_ssbo, node_buffer = runtime.history_node_ssbo;
    const uint64_t actual_ready_bytes = large_brush_unique_buffer_bytes({
        runtime.ready.hierarchy.header_ssbo, runtime.ready.cow_override_ssbo, runtime.ready.dispatch_evidence_ssbo});
    const uint64_t actual_candidate_bytes = large_brush_unique_buffer_bytes({
        runtime.candidate.hierarchy.header_ssbo, runtime.candidate.cow_override_ssbo, runtime.candidate.dispatch_evidence_ssbo});
    require(actual_ready_bytes > actual_candidate_bytes, "real READY allocation must exceed the older compatible candidate");
    const uint64_t retained_ready_delta = actual_ready_bytes - actual_candidate_bytes;
    const uint64_t fixed_scratch_bytes = large_brush_unique_buffer_bytes({runtime.segment_ssbo, runtime.fixed_root_ssbo,
        runtime.history_facet_head_ssbo, runtime.history_node_ssbo, runtime.control_ssbo, runtime.completion_receipt_ssbo});
    constexpr uint64_t desired_frontier_bytes = 2u * 64u * sizeof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord);
    constexpr uint64_t new_patch_bytes = 8u * sizeof(GpuPaintPersistentHierarchyHistoryPatchGpuRecord);
    fixture.append_segments(input, 2u, 3u, 2u);
    runtime.cow_root_override_capacity_hint = 64u;
    fixture.options.scratch_budget_bytes = fixed_scratch_bytes + desired_frontier_bytes + new_patch_bytes;
    const auto pressure = gpu_paint_persistent_hierarchy_working_dispatch(runtime, fixture.wire, work, 3u,
        fixture.options, report);
    require(pressure == Status::Paused && report.admission_reason == GpuPaintPersistentHierarchyWorkingAdmissionReason::ScratchBudget &&
        report.cpu_gl_command_submit_us == 0u && !runtime.candidate.dispatch_pending && !runtime.cow_checkpoint_required &&
        runtime.frontier_capacity_hint == 64u && runtime.ready.hierarchy.header_ssbo == ready_header &&
        runtime.candidate.hierarchy.header_ssbo == candidate_header && runtime.candidate.publication_verified &&
        runtime.candidate.applied_segment_count == 1u && runtime.ready.applied_segment_count == 2u &&
        runtime.segment_ssbo == segment_buffer && runtime.fixed_root_ssbo == root_buffer &&
        runtime.history_facet_head_ssbo == head_buffer && runtime.history_node_ssbo == node_buffer &&
        runtime.uploaded_root_count == 16u && runtime.history_node_root.size() == 16u,
        "queue shrink must preserve READY128 and the exact older candidate64 without rebuilding accepted prefixes");
    const auto owned_without_transients = gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime);
    require(owned_without_transients != UINT64_MAX && runtime.frontier_capacity == 0u && runtime.history_patch_ssbo == 0u,
        "residency inventory requires an idle ownership boundary after transient-only retirement");
    const uint64_t expected_peak = runtime.source.owner_resident_bytes + owned_without_transients +
        desired_frontier_bytes + new_patch_bytes;
    require(expected_peak <= original_residency, "strict retained READY test may only lower the original residency quota");
    fixture.options.total_residency_budget_bytes = expected_peak;
    const auto admitted = gpu_paint_persistent_hierarchy_working_dispatch(runtime, fixture.wire, work, 3u,
        fixture.options, report);
    check_status(admitted, "retained larger READY exact-residency dispatch");
    require(runtime.candidate.dispatch_pending && report.resumed_inactive_ready &&
        runtime.ready.hierarchy.header_ssbo == ready_header && runtime.candidate.hierarchy.header_ssbo == candidate_header &&
        runtime.ready.cow_root_override_capacity == 128u && runtime.candidate.cow_root_override_capacity == 64u &&
        report.slice_base_segment_count == 1u && report.applied_segment_count == 3u && report.scratch_append_migration_bytes == 0u,
        "exact admission must resume candidate64 while retaining larger READY128 and its physical layout");
    const auto view = gpu_paint_persistent_hierarchy_working_last_ready_view(runtime);
    const uint64_t unique_actual_bytes = large_brush_unique_buffer_bytes({
        runtime.source.header_ssbo, runtime.source.root_ssbo, runtime.source.child_block_ssbo, runtime.source.pool_slot_ssbo,
        runtime.source.cow_override_ssbo, runtime.source.cow_parent_override_ssbo, view.cow_parent_override_ssbo,
        runtime.ready.hierarchy.header_ssbo, runtime.ready.cow_override_ssbo, runtime.ready.dispatch_evidence_ssbo,
        runtime.candidate.hierarchy.header_ssbo, runtime.candidate.cow_override_ssbo, runtime.candidate.dispatch_evidence_ssbo,
        runtime.segment_ssbo, runtime.fixed_root_ssbo, runtime.frontier_a_ssbo, runtime.frontier_b_ssbo,
        runtime.history_facet_head_ssbo, runtime.history_node_ssbo, runtime.history_patch_ssbo,
        runtime.control_ssbo, runtime.completion_receipt_ssbo});
    const uint64_t actual_owned = gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime);
    require(actual_owned != UINT64_MAX && report.total_residency_bytes == expected_peak &&
        runtime.source.owner_resident_bytes + actual_owned == expected_peak &&
        report.total_residency_bytes >= unique_actual_bytes && report.total_residency_bytes >= retained_ready_delta &&
        report.total_residency_bytes - retained_ready_delta < expected_peak &&
        report.total_residency_bytes <= fixture.options.total_residency_budget_bytes,
        "READY_RESIDENCY_UNDERCOUNT_RED: admitted peak must include the real larger READY allocation and evidence excess");
    std::cout << "LargeBrushRetainedReadyResidency expected_peak=" << expected_peak
        << " reported_peak=" << report.total_residency_bytes << " unique_actual_bytes=" << unique_actual_bytes
        << " actual_owned_plus_source=" << runtime.source.owner_resident_bytes + actual_owned
        << " retained_ready_delta=" << retained_ready_delta << " rootcap_ready=128 rootcap_candidate=64"
        << " budget=" << fixture.options.total_residency_budget_bytes << " admitted=1 private_parent_in_owned_inventory=1\n";
    LargeBrushWork suffix;
    fixture.drain(3u, suffix, false);
    require(runtime.ready.applied_segment_count == 3u && runtime.uploaded_root_count == 24u &&
        runtime.history_node_root.size() == 24u && fixture.owner->history_size() == 0u,
        "retained larger READY test must complete the exact new suffix while its Page owner remains immutable");
    fixture.options.scratch_budget_bytes = original_scratch;
    fixture.options.total_residency_budget_bytes = original_residency;
    std::set<uint32_t> selected;
    for (size_t i = 0u; i < 3u; ++i) for (const auto& root : input[i].roots) selected.insert(root.facet_id);
    SurfacePaintHierarchySnapshot expected;
    for (const auto facet : selected)
        expected.nodes.push_back({surface_paint_root_cell_key(facet), SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState(2u)});
    expected.nodes.push_back({surface_paint_root_cell_key(fixture.roots - 1u), SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState(4u)});
    require(surface_paint_hierarchy_snapshot_is_valid(expected) && fixture.publish_result(3u, &metrics) == expected,
        "retained larger READY admission must publish precisely the real selected roots and preserve the untouched far-root paint");
    fixture.sample(metrics, "larger_ready_residency_counted_after_frontier_shrink");
}

void large_brush_frozen_future_scratch_replay(GLuint work, GLuint publish, GpuPaintTest::CaseMetrics& metrics)
{
    LargeBrushFixture fixture(work, publish, 1024u, 512u);
    auto& runtime = fixture.fixture.runtime;
    const auto input = fixture.segments(2u);
    require(input.size() == 64u, "future scratch fixture needs sixty-four real eight-root Brush batches");
    const auto original_scratch = fixture.options.scratch_budget_bytes;
    fixture.options.scratch_budget_bytes = 128u << 10u;
    fixture.options.cow_root_override_initial_capacity = 512u;
    fixture.options.frontier_capacity = 512u;
    fixture.options.max_segments_per_continuation_slice = fixture.options.max_segments_per_catch_up_slice = 1u;
    fixture.options.max_single_root_segments_per_slice = fixture.options.max_single_root_segments_per_catch_up_slice = 1u;
    fixture.reset_wire(); fixture.append_segments(input, 0u, 1u, 2u);
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    begin_page_runtime(runtime, fixture.source, fixture.stroke++, fixture.options, work, report);
    LargeBrushWork cold;
    fixture.drain(1u, cold, false);
    fixture.append_segments(input, 1u, 2u, 2u);
    fixture.options.max_segments_per_catch_up_slice = fixture.options.max_single_root_segments_per_catch_up_slice = 2u;
    runtime.continuation_segment_batch_limit = 2u;
    LargeBrushWork warm;
    fixture.drain(2u, warm, false);
    require(runtime.ready.cow_root_override_capacity == 512u && runtime.candidate.cow_root_override_capacity == 512u &&
        runtime.ready.publication_verified && runtime.candidate.publication_verified && cold.submissions + warm.submissions >= 2u,
        "future scratch isolation requires two actual publications with a sufficient retained COW root floor");
    require(runtime.uploaded_root_count == 16u && runtime.ready.applied_segment_count == 2u &&
        runtime.scratch_exact_fit_count > 0u && runtime.fixed_root_capacity_bytes < 512u * sizeof(GpuPaintSparseFixedPointRootGpuRecord) &&
        runtime.history_node_capacity_bytes < 512u * 4u * sizeof(uint32_t),
        "future-pressure regression must use actual tiny exact-fit arenas, not preallocated megabyte chunks");
    fixture.append_segments(input, 2u, input.size(), 2u);
    uint64_t frozen_hash = 0u;
    require(gpu_paint_persistent_hierarchy_working_wire_prefix_hash(fixture.wire, 64u, frozen_hash),
        "future-pressure accepted input must be completely frozen before recovery");
    const GLuint initial_segment = runtime.segment_ssbo, initial_root = runtime.fixed_root_ssbo;
    const GLuint initial_head = runtime.history_facet_head_ssbo, initial_node = runtime.history_node_ssbo;
    const auto initial_segments = runtime.history_node_segment, initial_roots = runtime.history_node_root;
    const auto initial_next = runtime.history_node_next;
    const auto initial_ready = runtime.ready.hierarchy.header_ssbo;
    const uint64_t future_fixed =
        std::max<uint64_t>(runtime.segment_capacity_bytes, 64u * sizeof(GpuPaintPersistentHierarchyWorkingSegmentGpuRecord)) +
        std::max<uint64_t>(runtime.fixed_root_capacity_bytes, 512u * sizeof(GpuPaintSparseFixedPointRootGpuRecord)) +
        std::max<uint64_t>(runtime.history_node_capacity_bytes, 512u * 4u * sizeof(uint32_t)) +
        std::max<uint64_t>(runtime.history_facet_head_capacity_bytes, uint64_t(fixture.roots) * sizeof(uint32_t)) +
        (512u - 16u) * sizeof(GpuPaintPersistentHierarchyHistoryPatchGpuRecord) +
        sizeof(GpuPaintPersistentHierarchyWorkingControlGpuRecord) + sizeof(GpuPaintPersistentHierarchyGpuHeader) +
        sizeof(GpuPaintPersistentHierarchyWorkingControlGpuRecord) +
        std::max({uint64_t(runtime.segment_capacity_bytes), uint64_t(runtime.fixed_root_capacity_bytes),
            uint64_t(runtime.history_node_capacity_bytes)});
    // A later append migrates a much larger old prefix than the first
    // recovery's 16 roots. The former 80 KiB could not even admit root 504
    // with the minimum eight-entry frontier and a preserved old root buffer.
    const uint64_t current_append = std::max({uint64_t(runtime.segment_capacity_bytes),
        uint64_t(runtime.fixed_root_capacity_bytes), uint64_t(runtime.history_node_capacity_bytes)});
    const uint64_t future_append = std::max({
        std::max<uint64_t>(runtime.segment_capacity_bytes, 64u * sizeof(GpuPaintPersistentHierarchyWorkingSegmentGpuRecord)),
        std::max<uint64_t>(runtime.fixed_root_capacity_bytes, 512u * sizeof(GpuPaintSparseFixedPointRootGpuRecord)),
        std::max<uint64_t>(runtime.history_node_capacity_bytes, 512u * 4u * sizeof(uint32_t))});
    const uint64_t future_with_late_migration = future_fixed - current_append + future_append;
    fixture.options.scratch_budget_bytes = 96u << 10u;
    constexpr uint64_t frontier_entry_bytes = 2u * sizeof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord);
    require(future_with_late_migration + 8u * frontier_entry_bytes <= fixture.options.scratch_budget_bytes,
        "complete accepted wire and its later prefix-copy peak must fit the independently priced fixture");
    const uint32_t first_future_bound = uint32_t((fixture.options.scratch_budget_bytes - future_fixed) / frontier_entry_bytes);
    fixture.options.frontier_capacity = runtime.frontier_capacity_hint = 512u;
    fixture.options.max_segments_per_continuation_slice = fixture.options.max_single_root_segments_per_slice = 1u;
    fixture.options.max_segments_per_catch_up_slice = fixture.options.max_single_root_segments_per_catch_up_slice = 2u;
    runtime.continuation_segment_batch_limit = 2u;
    const auto pressure = gpu_paint_persistent_hierarchy_working_dispatch(runtime, fixture.wire, work, 3u,
        fixture.options, report);
    require(pressure == Status::Paused && report.admission_reason == GpuPaintPersistentHierarchyWorkingAdmissionReason::ScratchBudget &&
        !runtime.candidate.dispatch_pending && report.cpu_gl_command_submit_us == 0u &&
        !runtime.cow_checkpoint_required && !report.cow_checkpoint_requested &&
        runtime.frontier_capacity_hint >= 8u && runtime.frontier_capacity_hint <= first_future_bound && first_future_bound < 256u,
        "FROZEN_FUTURE_SCRATCH_RESERVE_RED: first recovery must reserve the full accepted wire instead of fitting only the next tiny batch");
    require(runtime.segment_ssbo == initial_segment && runtime.fixed_root_ssbo == initial_root &&
        runtime.history_facet_head_ssbo == initial_head && runtime.history_node_ssbo == initial_node &&
        runtime.uploaded_root_count == 16u && runtime.history_node_segment == initial_segments &&
        runtime.history_node_root == initial_roots && runtime.history_node_next == initial_next &&
        runtime.ready.hierarchy.header_ssbo == initial_ready && runtime.ready.applied_segment_count == 2u,
        "first frozen-wire recovery must preserve its accepted CPU/GPU prefix and genuine READY");
    const auto first_selected_frontier = runtime.frontier_capacity_hint;
    fixture.sample(metrics, "complete_frozen_wire_fixed_inputs_reserved_before_suffix");
    // At this 96 KiB budget, retaining a growing old-prefix copy needs up
    // to four further frontier reductions across the 62 appended descriptors.
    // Each must advance the accepted prefix and strictly lower capacity;
    // repeated retries at one prefix are not successful recovery.
    constexpr uint32_t max_late_migration_recoveries = 4u;
    uint32_t last_recovery_segments = runtime.uploaded_segment_count;
    uint32_t last_recovery_frontier = first_selected_frontier;
    uint32_t later_pauses = 0u, gpu_submissions = 0u, frontier_changes = 0u, last_frontier = 0u;
    uint64_t full_wire_uploads = 0u, full_history_uploads = 0u, wire_upload_bytes = 0u;
    uint64_t node_append_calls = 0u, peak_scratch = 0u, peak_residency = 0u;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    for (;;) {
        require(std::chrono::steady_clock::now() < deadline, "frozen future scratch must drain finitely");
        check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "frozen future scratch poll");
        if (runtime.ready.publication_verified && runtime.ready.update_serial == 3u &&
            runtime.ready.applied_segment_count == 64u && !runtime.ready.continuation_pending && !runtime.candidate.dispatch_pending) break;
        if (!runtime.candidate.dispatch_pending) {
            const auto before_segments = runtime.history_node_segment, before_roots = runtime.history_node_root;
            const auto before_next = runtime.history_node_next;
            const auto old_segments = runtime.uploaded_segment_count, old_roots = runtime.uploaded_root_count;
            const GLuint old_segment = runtime.segment_ssbo, old_root = runtime.fixed_root_ssbo;
            const GLuint old_head = runtime.history_facet_head_ssbo, old_node = runtime.history_node_ssbo;
            const auto old_ready = runtime.ready.hierarchy.header_ssbo;
            const auto status = gpu_paint_persistent_hierarchy_working_dispatch(runtime, fixture.wire, work, 3u,
                fixture.options, report);
            check_status(status, "frozen future scratch dispatch");
            require(!runtime.cow_checkpoint_required && !report.cow_checkpoint_requested && fixture.owner->history_size() == 0u &&
                fixture.owner->current_page_baseline().receipt == fixture.source->page_baseline().receipt,
                "frozen future recovery may not create an empty archive or mutate Page authority");
            if (status == Status::Paused) {
                require(++later_pauses <= max_late_migration_recoveries &&
                    runtime.uploaded_segment_count > last_recovery_segments &&
                    runtime.frontier_capacity_hint >= 8u &&
                    runtime.frontier_capacity_hint < last_recovery_frontier,
                    "late prefix migration must reduce capacity and make progress within the fixture recovery bound");
                last_recovery_segments = runtime.uploaded_segment_count;
                last_recovery_frontier = runtime.frontier_capacity_hint;
                require(report.admission_reason == GpuPaintPersistentHierarchyWorkingAdmissionReason::ScratchBudget &&
                    !runtime.candidate.dispatch_pending && report.cpu_gl_command_submit_us == 0u &&
                    runtime.segment_ssbo == old_segment && runtime.fixed_root_ssbo == old_root &&
                    runtime.history_facet_head_ssbo == old_head && runtime.history_node_ssbo == old_node &&
                    runtime.uploaded_segment_count == old_segments && runtime.uploaded_root_count == old_roots &&
                    runtime.history_node_segment == before_segments && runtime.history_node_root == before_roots &&
                    runtime.history_node_next == before_next && runtime.ready.hierarchy.header_ssbo == old_ready,
                    "frozen accepted wire must avoid per-batch recovery churn while preserving every current prefix");
            }
            full_wire_uploads += report.wire_full_upload_call_count;
            full_history_uploads += report.history_full_upload_call_count;
            wire_upload_bytes += report.wire_upload_bytes;
            node_append_calls += report.history_node_append_upload_call_count;
            if (runtime.candidate.dispatch_pending) {
                require(++gpu_submissions <= 128u && report.scratch_bytes > 0u &&
                    report.scratch_bytes <= fixture.options.scratch_budget_bytes && report.total_residency_bytes > 0u &&
                    report.total_residency_bytes <= fixture.options.total_residency_budget_bytes,
                    "frozen-wire suffix work must remain finite and inside actual positive scratch/residency budgets");
                peak_scratch = std::max(peak_scratch, report.scratch_bytes);
                peak_residency = std::max(peak_residency, report.total_residency_bytes);
                if (runtime.frontier_capacity != last_frontier) { ++frontier_changes; last_frontier = runtime.frontier_capacity; }
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    uint64_t current_hash = 0u;
    require(full_wire_uploads == 0u && full_history_uploads == 0u && node_append_calls > 0u && node_append_calls <= 62u &&
        wire_upload_bytes == 62u * (sizeof(GpuPaintPersistentHierarchyWorkingSegmentGpuRecord) +
            8u * sizeof(GpuPaintSparseFixedPointRootGpuRecord)) &&
        frontier_changes <= max_late_migration_recoveries + 1u &&
        runtime.uploaded_root_count == 512u && runtime.history_node_root.size() == 512u &&
        gpu_paint_persistent_hierarchy_working_wire_prefix_hash(fixture.wire, 64u, current_hash) && current_hash == frozen_hash,
        "complete frozen wire must upload only its new suffix and preserve immutable input while limiting frontier reallocations");
    for (uint32_t i = 0u; i < 512u; ++i)
        require(runtime.history_node_root[i] == i && runtime.history_node_segment[i] == i / 8u,
            "future scratch reservation must retain the complete exact history/root bijection");
    std::cout << "LargeBrushFrozenFutureScratch descriptors=64 roots=512 prefix_roots=16 future_plan_used=1"
        << " first_selected_frontier=" << first_selected_frontier << " first_future_cap_bound=" << first_future_bound
        << " future_fixed_bytes=" << future_fixed << " scratch_budget=" << fixture.options.scratch_budget_bytes
        << " later_recovery_pauses=" << later_pauses << " frontier_capacity_changes=" << frontier_changes
        << " gpu_submissions=" << gpu_submissions << " wire_full_uploads=" << full_wire_uploads
        << " history_full_uploads=" << full_history_uploads << " suffix_wire_upload_bytes=" << wire_upload_bytes
        << " node_append_calls=" << node_append_calls << " scratch_peak=" << peak_scratch
        << " residency_peak=" << peak_residency << '\n';
    fixture.options.scratch_budget_bytes = original_scratch;
    const auto expected = fixture.expected(2u);
    require(fixture.publish_result(3u, &metrics) == expected && fixture.owner->history_size() == 1u,
        "frozen-wire scratch lookahead must publish the complete exact Page in one history entry");
    fixture.navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, fixture.initial_store.snapshot_receipt().snapshot());
    fixture.navigate(GpuPaintCanonicalStoreHistoryDirection::Redo, expected);
    fixture.sample(metrics, "frozen_future_complete_exact_page_history_undo_redo");
}

void large_brush_scratch_prefix_replay(GLuint work, GLuint publish, GpuPaintTest::CaseMetrics& metrics)
{
    large_brush_frozen_future_scratch_replay(work, publish, metrics);
    large_brush_retained_ready_residency_replay(work, publish, metrics);
    LargeBrushFixture fixture(work, publish, 256u, 128u);
    auto& runtime = fixture.fixture.runtime;
    const auto original_scratch_budget = fixture.options.scratch_budget_bytes;
    const auto input = fixture.segments(2u);
    require(input.size() == 16u, "scratch pressure input must contain sixteen real eight-root Brush descriptors");
    fixture.reset_wire(); fixture.append_segments(input, 0u, 12u, 2u);
    fixture.options.max_segments_per_continuation_slice = fixture.options.max_segments_per_catch_up_slice = 8u;
    fixture.options.max_single_root_segments_per_slice = fixture.options.max_single_root_segments_per_catch_up_slice = 8u;
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    begin_page_runtime(runtime, fixture.source, fixture.stroke++, fixture.options, work, report);
    LargeBrushWork prefix;
    fixture.drain(1u, prefix, false);
    require(runtime.ready.publication_verified && runtime.ready.applied_segment_count == 12u &&
        runtime.uploaded_root_count == 96u && runtime.history_node_root.size() == 96u &&
        runtime.frontier_capacity >= 65'536u && prefix.submissions >= 2u &&
        !runtime.candidate.dispatch_pending && !runtime.candidate.work_continuation_pending,
        "scratch regression must start from two real GPU publications, an inactive ping-pong prefix and oversized idle frontier");
    const GLuint segment = runtime.segment_ssbo, fixed = runtime.fixed_root_ssbo;
    const GLuint heads = runtime.history_facet_head_ssbo, nodes = runtime.history_node_ssbo;
    const auto old_segments = runtime.uploaded_segment_count, old_roots = runtime.uploaded_root_count;
    const auto old_history_segment = runtime.history_node_segment, old_history_root = runtime.history_node_root;
    const auto old_history_next = runtime.history_node_next;
    fixture.append_segments(input, 12u, input.size(), 2u);
    fixture.options.frontier_capacity = 8192u;
    fixture.options.scratch_budget_bytes = 2u << 20u;
    runtime.frontier_capacity_hint = 65'536u;
    bool recovered = false;
    uint32_t pressure_pauses = 0u;
    uint64_t retired_transient_bytes = 0u;
    const auto ready_header = runtime.ready.hierarchy.header_ssbo;
    for (; pressure_pauses < 3u && !recovered; ++pressure_pauses) {
        const auto pressured = gpu_paint_persistent_hierarchy_working_dispatch(runtime, fixture.wire, work, 2u,
            fixture.options, report);
        require(pressured == Status::Paused && !runtime.candidate.dispatch_pending &&
            report.admission_reason == GpuPaintPersistentHierarchyWorkingAdmissionReason::ScratchBudget &&
            report.cpu_gl_command_submit_us == 0u && !runtime.cow_checkpoint_required && !report.cow_checkpoint_requested,
            "scratch recovery may reselect an idle inactive seed, then must shrink its frontier without GPU work or an empty checkpoint");
        require(runtime.segment_ssbo == segment && runtime.fixed_root_ssbo == fixed &&
            runtime.history_facet_head_ssbo == heads && runtime.history_node_ssbo == nodes &&
            glIsBuffer(segment) && glIsBuffer(fixed) && glIsBuffer(heads) && glIsBuffer(nodes) &&
            runtime.uploaded_segment_count == old_segments && runtime.uploaded_root_count == old_roots &&
            runtime.history_node_segment == old_history_segment && runtime.history_node_root == old_history_root &&
            runtime.history_node_next == old_history_next && runtime.ready.hierarchy.header_ssbo == ready_header &&
            runtime.ready.publication_verified && runtime.ready.applied_segment_count == 12u &&
            fixture.owner->history_size() == 0u && fixture.owner->current_page_baseline().receipt == fixture.source->page_baseline().receipt,
            "SCRATCH_PREFIX_HISTORY_REBUILD_RED: every recovery pause must preserve accepted GPU/CPU prefixes, exact READY and immutable authority");
        retired_transient_bytes += report.checkpoint_retired_scratch_bytes;
        recovered = runtime.frontier_capacity_hint < 65'536u && retired_transient_bytes > 0u;
    }
    require(recovered, "inactive seed reselection and exact frontier recovery must terminate within three preserving pauses");
    fixture.sample(metrics, "scratch_pressure_reclaims_only_idle_frontier_and_patch");
    LargeBrushWork suffix;
    fixture.drain(2u, suffix, false);
    require(suffix.wire_full_uploads == 0u && suffix.history_full_uploads == 0u &&
        suffix.node_append_uploads == 1u && runtime.history_node_root.size() == 128u &&
        runtime.history_node_segment.size() == 128u && suffix.peak_scratch > 0u &&
        suffix.peak_scratch <= fixture.options.scratch_budget_bytes && suffix.peak_residency > 0u &&
        suffix.peak_residency <= fixture.options.total_residency_budget_bytes,
        "recovered suffix must append only its new history nodes without re-uploading the full accepted prefix");
    for (uint32_t i = 0u; i < 128u; ++i)
        require(runtime.history_node_root[i] == i && runtime.history_node_segment[i] == i / 8u,
            "retained and appended real GPU history/root arenas must remain bijective after recovery");
    const auto first_recovery_budget = fixture.options.scratch_budget_bytes;
    // Reproduce the final +16-byte edge at a one-descriptor slice. Repeating
    // the real first frozen Brush batch is a valid accepted input, even though
    // it does not change the already-painted target colors.
    const auto edge_segments = runtime.uploaded_segment_count, edge_roots = runtime.uploaded_root_count;
    const auto edge_history_segment = runtime.history_node_segment, edge_history_root = runtime.history_node_root;
    const auto edge_history_next = runtime.history_node_next;
    const GLuint edge_segment_buffer = runtime.segment_ssbo, edge_root_buffer = runtime.fixed_root_ssbo;
    const GLuint edge_head_buffer = runtime.history_facet_head_ssbo, edge_node_buffer = runtime.history_node_ssbo;
    const auto edge_ready_header = runtime.ready.hierarchy.header_ssbo;
    require(edge_segments == 16u && edge_roots == 128u && suffix.peak_scratch > 16u,
        "precise boundary requires the successfully uploaded 128-root prefix and an actual measured scratch peak");
    const uint64_t old_success_peak = suffix.peak_scratch;
    const uint64_t strict_budget = old_success_peak - 16u;
    fixture.append_segments(input, 0u, 1u, 2u);
    fixture.options.max_segments_per_continuation_slice = fixture.options.max_segments_per_catch_up_slice = 1u;
    fixture.options.max_single_root_segments_per_slice = fixture.options.max_single_root_segments_per_catch_up_slice = 1u;
    runtime.continuation_segment_batch_limit = 1u;
    fixture.options.scratch_budget_bytes = strict_budget;
    uint32_t edge_pauses = 0u;
    uint64_t edge_retired = 0u, first_requested_scratch = 0u;
    bool edge_accepted = false;
    LargeBrushWork edge;
    for (unsigned retry = 0u; retry < 4u && !edge_accepted; ++retry) {
        const auto status = gpu_paint_persistent_hierarchy_working_dispatch(runtime, fixture.wire, work, 3u,
            fixture.options, report);
        if (runtime.candidate.dispatch_pending) {
            check_status(status, "precise sixteen-byte boundary accepted dispatch");
            require(edge_pauses > 0u && report.scratch_bytes > 0u && report.scratch_bytes <= strict_budget &&
                report.total_residency_bytes > 0u && report.total_residency_bytes <= fixture.options.total_residency_budget_bytes,
                "one-descriptor dispatch must recover through bounded pauses and fit the strict old-peak-minus-16 grant");
            edge_accepted = true; edge.submissions = 1u;
            edge.wire_upload_bytes = report.wire_upload_bytes;
            edge.wire_full_uploads = report.wire_full_upload_call_count;
            edge.history_full_uploads = report.history_full_upload_call_count;
            edge.node_append_uploads = report.history_node_append_upload_call_count;
            edge.peak_scratch = report.scratch_bytes; edge.peak_residency = report.total_residency_bytes;
            break;
        }
        require(status == Status::Paused && report.admission_reason == GpuPaintPersistentHierarchyWorkingAdmissionReason::ScratchBudget &&
            report.cpu_gl_command_submit_us == 0u && !runtime.cow_checkpoint_required && !report.cow_checkpoint_requested,
            "precise +16-byte pressure must pause without GPU work or an empty archive, even at slice one");
        if (edge_pauses == 0u) {
            first_requested_scratch = report.scratch_bytes;
            require(first_requested_scratch == old_success_peak && first_requested_scratch - strict_budget == 16u,
                "precise regression must reproduce an actual sixteen-byte overage, not only a large frontier shortfall");
        }
        ++edge_pauses; edge_retired += report.checkpoint_retired_scratch_bytes;
        require(runtime.segment_ssbo == edge_segment_buffer && runtime.fixed_root_ssbo == edge_root_buffer &&
            runtime.history_facet_head_ssbo == edge_head_buffer && runtime.history_node_ssbo == edge_node_buffer &&
            glIsBuffer(edge_segment_buffer) && glIsBuffer(edge_root_buffer) && glIsBuffer(edge_head_buffer) && glIsBuffer(edge_node_buffer) &&
            runtime.uploaded_segment_count == edge_segments && runtime.uploaded_root_count == edge_roots &&
            runtime.history_node_segment == edge_history_segment && runtime.history_node_root == edge_history_root &&
            runtime.history_node_next == edge_history_next && runtime.ready.hierarchy.header_ssbo == edge_ready_header &&
            runtime.ready.publication_verified && runtime.ready.update_serial == 2u && runtime.ready.applied_segment_count == 16u &&
            fixture.owner->history_size() == 0u && fixture.owner->current_page_baseline().receipt == fixture.source->page_baseline().receipt,
            "precise sixteen-byte recovery must preserve every accepted CPU/GPU prefix, exact READY and original authority");
    }
    require(edge_accepted && edge_pauses <= 3u, "slice-one sixteen-byte pressure must recover finitely without a prefix rebuild");
    fixture.drain(3u, edge, false);
    require(edge.wire_full_uploads == 0u && edge.history_full_uploads == 0u && edge.node_append_uploads == 1u &&
        edge.wire_upload_bytes == sizeof(GpuPaintPersistentHierarchyWorkingSegmentGpuRecord) +
            8u * sizeof(GpuPaintSparseFixedPointRootGpuRecord) && edge.peak_scratch <= strict_budget &&
        runtime.uploaded_segment_count == 17u && runtime.uploaded_root_count == 136u && runtime.history_node_root.size() == 136u,
        "precise recovery must upload only the one new descriptor/eight roots and append its eight history nodes within budget");
    for (uint32_t i = 0u; i < 128u; ++i)
        require(runtime.history_node_root[i] == i && runtime.history_node_segment[i] == i / 8u,
            "precise recovery cannot rewrite the existing 128-root history bijection");
    for (uint32_t i = 0u; i < 8u; ++i)
        require(runtime.history_node_root[128u + i] == 128u + i && runtime.history_node_segment[128u + i] == 16u &&
            runtime.history_node_next[i] == 128u + i,
            "the new repeated-root predicate must append and patch its actual per-facet history tail");
    fixture.sample(metrics, "precise_16byte_slice_one_recovery_preserves_prefix");
    std::cout << "LargeBrushExactBoundary old_success_peak=" << old_success_peak << " strict_budget=" << strict_budget
        << " actual_requested_before=" << first_requested_scratch << " exact_overage_bytes=" << first_requested_scratch - strict_budget
        << " slice=1 pauses=" << edge_pauses << " retired_transient_bytes=" << edge_retired
        << " appended_roots=8 wire_upload_bytes=" << edge.wire_upload_bytes << " admitted_scratch_peak=" << edge.peak_scratch << '\n';
    // Terminal checkpointing has its own scratch phase. The accepted work
    // above must fit the strict boundary; sealing may use the original quota.
    fixture.options.scratch_budget_bytes = original_scratch_budget;
    const auto final_expected = fixture.expected(2u);
    require(fixture.publish_result(3u, &metrics) == final_expected && fixture.owner->history_size() == 1u,
        "both scratch recoveries and the redundant accepted sample must commit the same exact Page as one history entry");
    fixture.navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, fixture.initial_store.snapshot_receipt().snapshot());
    fixture.navigate(GpuPaintCanonicalStoreHistoryDirection::Redo, final_expected);
    std::cout << "LargeBrushScratchRecovery prefix_descriptors=" << old_segments << " prefix_roots=" << old_roots
        << " prefix_gpu_publications=" << prefix.submissions << " pressure_pauses=" << pressure_pauses
        << " retired_transient_bytes=" << retired_transient_bytes
        << " new_descriptors=4 new_roots=32 suffix_wire_full_upload_calls=" << suffix.wire_full_uploads
        << " suffix_history_full_upload_calls=" << suffix.history_full_uploads
        << " suffix_history_node_append_calls=" << suffix.node_append_uploads
        << " suffix_wire_upload_bytes=" << suffix.wire_upload_bytes << " first_recovery_scratch_budget=" << first_recovery_budget
        << " strict_boundary_budget=" << strict_budget << " terminal_seal_scratch_budget=" << fixture.options.scratch_budget_bytes
        << " terminal_receipt_ms=" << fixture.terminal_receipt_ms
        << " publication_rearm_ms=" << fixture.publication_rearm_ms
        << " test_oracle_projection_ms=" << fixture.oracle_projection_ms << '\n';
    fixture.sample(metrics, "scratch_suffix_exact_page_without_prefix_rebuild");
}
} // namespace

void test_large_brush_performance_runtime(GLuint work, GLuint publish, const char* output, bool red_only)
{
    GpuPaintTest::RegressionMetrics metrics("large_brush_performance_gl",
        "real hidden OpenGL 8461756-root Page domain with actual local grid/production Brush builder and archive partition; not a full 8M mesh import/render benchmark; no fictitious external residency; hard GPU work and prefix-retention gates; OS process/host ledger/requested GPU budgets are separate");
    metrics.run("8461756_domain_8192_local_facets_warm_brush_exact_page_history", [&](auto& sample) {
        large_brush_domain_replay(work, publish, 8192u, red_only, sample);
    });
    if (!red_only) {
        metrics.run("8461756_domain_32768_local_facets_warm_brush_exact_page_history", [&](auto& sample) {
            large_brush_domain_replay(work, publish, 32768u, false, sample);
        });
        metrics.run("scratch_budget_preserves_uploaded_prefix_and_appends_only_suffix", [&](auto& sample) {
            large_brush_scratch_prefix_replay(work, publish, sample);
        });
    }
    if (output && *output) metrics.write(output);
    require(metrics.passed(), "large Brush real-GL performance regression failed");
}
#endif
