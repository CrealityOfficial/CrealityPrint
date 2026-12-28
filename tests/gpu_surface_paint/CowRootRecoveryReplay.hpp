// Included by the hidden-context production runtime regression translation unit.
static SurfacePaintHierarchySnapshot cow_root_recovery_replay(GLuint program, GLuint publish_program,
    uint32_t initial_capacity, uint32_t maximum_capacity, bool sealed, bool erase,
    bool uniform_only, bool deny_growth = false, bool expect_hard_fault = false,
    uint32_t facets = 32u, bool small_page_window = false)
{
    Fixture fixture(facets);
    auto& runtime = fixture.runtime;
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(
        facets, false, kGpuPaintMemoryFallbackBudgetBytes, false, true);
    options.frontier_capacity = 1024u;
    options.cow_root_override_initial_capacity = initial_capacity;
    options.cow_root_override_max_capacity = maximum_capacity;
    options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = 1u;
    options.max_single_root_segments_per_slice = options.max_single_root_segments_per_catch_up_slice = 1u;
    options.archive_page_checkpoints = true;
    options.archive_checkpoint_pages = UINT32_MAX;
    if (small_page_window) {
        options.cow_override_page_initial_capacity = options.cow_override_page_minimum_capacity = 16u;
        options.cow_override_page_max_capacity = 64u;
    }
    GLint max_groups = 0;
    glGetIntegeri_v(GL_MAX_COMPUTE_WORK_GROUP_COUNT, 0u, &max_groups);
    const auto effective_maximum = static_cast<uint32_t>(std::min<uint64_t>({facets,
        maximum_capacity, uint64_t(max_groups) * kGpuPaintPersistentHierarchyWorkingWorkgroupSize}));
    auto source = default_page_source(program, publish_program, facets, erase ? 2u : 0u, options);
    auto owner = source->canonical_store_owner();
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    begin_page_runtime(runtime, source, 805u, options, program, report);
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingWireAppendState append;
    GpuPaintPersistentHierarchyWorkingReport wire_report;
    for (uint32_t i = 0u; i < facets; ++i) {
        GpuPaintPersistentHierarchyWorkingSegment segment;
        segment.operation = GpuPaintWorkingOperation::Brush;
        auto& fp = segment.fixed_point;
        fp.quantum_world = 1. / 1024.; fp.relation_dimensions = 2;
        fp.max_lod = 6; fp.coordinate_error_q = 8; fp.inside_proof_enabled = 1;
        fp.inside_radius_q = 392; fp.outside_radius_q = 408; fp.precision_edge_limit_q = 128;
        segment.coverage.coverage_radius_q = 400;
        GpuPaintSparseFixedPointRootGpuRecord root{};
        root.facet_id = i;
        // Eight uniform roots fill the table without consuming child pages.
        // The next partial triangle needs a root override before its child CAS.
        root.ax = !uniform_only && i == 8u ? -900 : -10; root.bx = -root.ax; root.cy = -root.ax;
        segment.roots.push_back(root);
        require(gpu_paint_append_persistent_hierarchy_working_wire(segment, erase ? 0u : 2u, facets,
            wire, append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success,
            "COW root recovery wire");
    }
    const auto initial_baseline = owner->current_page_baseline();
    check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire,
        program, 1u, options, report), "COW root initial dispatch");
    require(runtime.candidate.cow_root_override_capacity == initial_capacity,
        "root maximum must not be allocated at startup");
    GLint64 actual_bytes = 0;
    glBindBuffer(GL_COPY_READ_BUFFER, runtime.candidate.cow_override_ssbo);
    glGetBufferParameteri64v(GL_COPY_READ_BUFFER, GL_BUFFER_SIZE, &actual_bytes);
    glBindBuffer(GL_COPY_READ_BUFFER, 0u);
    require(actual_bytes == uint64_t(facets) * 4u + uint64_t(initial_capacity) * 20u +
        uint64_t(runtime.candidate.cow_override_page_capacity) * 80u,
        "actual GPU allocation must use selected initial root capacity, not maximum");
    std::shared_ptr<const GpuPaintPersistentHierarchyWorkingWire> frozen;
    if (sealed)
        require(gpu_paint_persistent_hierarchy_working_freeze_brush_input(runtime, wire, frozen) && frozen,
            "COW root sealed input ownership");
    const auto& accepted = frozen ? *frozen : wire;
    uint32_t observed_max_capacity = initial_capacity;
    uint32_t overflow_recoveries = 0u;
    bool budget_rejected = false, budget_retry_admitted = false;
    const auto original_budget = options.total_residency_budget_bytes;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    do {
        require(std::chrono::steady_clock::now() < deadline, "COW root recovery timeout");
        if (deny_growth && !budget_rejected && runtime.cow_checkpoint_count != 0u &&
            runtime.ready.cow_root_override_count == 0u && !runtime.candidate.dispatch_pending &&
            runtime.cow_root_override_capacity_hint > initial_capacity) {
            const auto ready_header = runtime.ready.hierarchy.header_ssbo;
            const auto ready_prefix = runtime.ready.applied_segment_count;
            const auto parent = gpu_paint_persistent_hierarchy_working_last_ready_view(runtime).cow_parent_page_cache;
            options.total_residency_budget_bytes = 1u;
            const auto status = gpu_paint_persistent_hierarchy_working_dispatch(runtime, accepted,
                program, 1u, options, report);
            require(status == Status::Paused && report.total_residency_exact_bytes > 1u &&
                !runtime.candidate.dispatch_pending && runtime.cow_root_override_capacity_hint == initial_capacity &&
                runtime.cow_root_override_growth_ceiling == initial_capacity &&
                runtime.ready.hierarchy.header_ssbo == ready_header && glIsBuffer(ready_header) &&
                runtime.ready.applied_segment_count == ready_prefix &&
                gpu_paint_persistent_hierarchy_working_last_ready_view(runtime).cow_parent_page_cache == parent,
                "refused root growth must preserve READY and parent without GPU allocation");
            // Just below the larger layout's required peak; the smaller window fits.
            options.total_residency_budget_bytes = report.total_residency_exact_bytes - 1u;
            budget_rejected = true;
        }
        const auto dispatched = gpu_paint_persistent_hierarchy_working_dispatch(runtime, accepted,
            program, 1u, options, report);
        check_status(dispatched, "COW root recovery dispatch");
        if (budget_rejected && !budget_retry_admitted && runtime.candidate.dispatch_pending) {
            require(report.total_residency_bytes != 0u && report.total_residency_bytes <= options.total_residency_budget_bytes &&
                runtime.candidate.cow_root_override_capacity == initial_capacity,
                "smaller root window must pass real byte admission after refused growth");
            budget_retry_admitted = true;
            options.total_residency_budget_bytes = original_budget;
        }
        if (runtime.candidate.dispatch_pending)
            observed_max_capacity = std::max(observed_max_capacity, runtime.candidate.cow_root_override_capacity);
        // Archive/Busy polls may leave diagnostic fields untouched. Only fresh
        // completion evidence belongs to this poll, not the preceding overflow.
        report = {};
        const auto status = gpu_paint_persistent_hierarchy_working_poll(runtime, report);
        if (report.overflow_flags || report.error_flags)
            std::cout << "CowRootRecovery roots=" << report.cow_root_override_count
                << " capacity=" << report.cow_root_override_capacity << " errors=" << report.error_flags
                << " overflow=" << report.overflow_flags << std::endl;
        if (report.cow_root_override_count > report.cow_root_override_capacity && report.overflow_flags != 0u) {
            if (expect_hard_fault) {
                require(status == Status::PublicationRejected && (report.error_flags & (1u << 25u)) != 0u &&
                    runtime.ready.publication_verified && !runtime.cow_checkpoint_required &&
                    owner->current_page_baseline().revision == initial_baseline.revision,
                    "genuine hard error plus capacity pressure must still fail closed with READY preserved");
                std::cout << "CowRootRecovery genuine_error_preserved=1" << std::endl;
                return {};
            }
            require(report.error_flags == 0u && status == Status::Paused,
                "root allocation pressure must not masquerade as a child CAS fault");
            ++overflow_recoveries;
        }
        check_status(status, "COW root recovery poll");
        require(owner->current_page_baseline().revision == initial_baseline.revision,
            "working recovery cannot commit partially painted authority");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (!runtime.ready.publication_verified || runtime.ready.continuation_pending ||
        runtime.ready.applied_segment_count != accepted.segments.size() || runtime.candidate.dispatch_pending);
    require(!expect_hard_fault, "hard error fixture did not reach root overflow");
    require(runtime.frontier_capacity_hint <= options.frontier_capacity,
        "root growth must not increase the execution frontier");
    require(observed_max_capacity <= maximum_capacity, "mutable roots exceeded their hard ceiling");
    if (initial_capacity < facets) {
        require(runtime.cow_checkpoint_count >= (facets > initial_capacity + effective_maximum ? 2u : 1u), "root pressure must checkpoint and continue beyond the maximum window");
        if (sealed) require(overflow_recoveries == 0u, "sealed root maintenance must protect the private prefix before overflow");
        else require(overflow_recoveries != 0u, "live stroke must exercise real root overflow recovery");
        require(deny_growth ? (budget_rejected && budget_retry_admitted && observed_max_capacity == initial_capacity) :
            observed_max_capacity == effective_maximum, "root growth/fallback was not exercised");
    }
    const auto result = page_snapshot(seal_page_result(runtime, accepted, program, options, owner,
        GpuPaintCanonicalPageAuthorityOperation::Brush));
    std::cout << "CowRootRecovery sealed=" << sealed << " erase=" << erase << " uniform=" << uniform_only
        << " max_capacity=" << observed_max_capacity << " checkpoints=" << runtime.cow_checkpoint_count
        << " overflow_recoveries=" << overflow_recoveries << " budget_retry=" << budget_retry_admitted << std::endl;
    return result;
}

namespace {
PFNGLGETINTEGERI_VPROC cow_root_actual_get_integer = nullptr;
void APIENTRY cow_root_one_validation_group(GLenum name, GLuint index, GLint* value)
{
    cow_root_actual_get_integer(name, index, value);
    if (name == GL_MAX_COMPUTE_WORK_GROUP_COUNT && index == 0u) *value = 1;
}
struct CowRootValidationGroupLimit {
    CowRootValidationGroupLimit() {
        cow_root_actual_get_integer = glad_glGetIntegeri_v;
        glad_glGetIntegeri_v = cow_root_one_validation_group;
    }
    ~CowRootValidationGroupLimit() { glad_glGetIntegeri_v = cow_root_actual_get_integer; }
};
}

void test_cow_root_recovery(GLuint program, GLuint publish_program, GLuint fault_program, GLuint pressure_program)
{
    SurfacePaintHierarchySnapshot mixed_reference;
    for (const bool erase : {false, true}) {
        for (const bool uniform : {false, true}) {
            const auto reference = cow_root_recovery_replay(program, publish_program, 32u, 32u, false, erase, uniform);
            if (!erase && !uniform) mixed_reference = reference;
            for (const bool sealed : {false, true})
                require(cow_root_recovery_replay(program, publish_program, 8u, 16u, sealed, erase, uniform) == reference,
                    "grown/checkpointed output differs from exact larger-window reference");
            if (!erase && !uniform)
                require(cow_root_recovery_replay(program, publish_program, 8u, 16u, true, false, false, true) == reference,
                    "budget fallback changed painted geometry");
        }
    }
    (void)cow_root_recovery_replay(fault_program, publish_program, 8u, 16u, false, false, false, false, true);
    require(cow_root_recovery_replay(pressure_program, publish_program, 8u, 16u, false, false, false) == mixed_reference,
        "root plus WORK/FRONTIER pressure must preserve exact output");
    const auto device_reference = cow_root_recovery_replay(program, publish_program,
        96u, 96u, false, false, true, false, false, 96u, true);
    {
        // One validation group can cover 64 roots. A requested growth to 65
        // must clamp before allocation, exactly as 4,194,304 vs 65,535 groups.
        CowRootValidationGroupLimit limit;
        require(cow_root_recovery_replay(program, publish_program,
            40u, 65u, false, false, true, false, false, 96u, true) == device_reference,
            "device validation ceiling must preserve output while clamping root growth");
    }
    std::cout << "COW root recovery real-GL regression passed\n";
}
