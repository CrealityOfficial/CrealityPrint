// Real GL regression: a newer private Brush prefix must survive byte-pressure
// recovery instead of repeatedly checkpointing its unchanged archived READY.
void test_sealed_brush_residency(GLuint program, GLuint publish_program)
{
    enum class Pressure { None, Recoverable, Impossible };
    const auto replay = [&](Pressure pressure) {
        constexpr uint32_t facets = 4u;
        Fixture fixture(facets);
        auto& runtime = fixture.runtime;
        auto options = gpu_paint_persistent_hierarchy_working_options_for_source(
            facets, false, kGpuPaintMemoryFallbackBudgetBytes, false, true);
        options.frontier_capacity = 32'768u;
        options.cow_root_override_initial_capacity = options.cow_root_override_max_capacity = facets;
        options.cow_override_page_initial_capacity = 65'536u;
        options.archive_page_checkpoints = true;
        options.archive_checkpoint_pages = UINT32_MAX;
        options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = 1u;
        options.max_single_root_segments_per_slice = options.max_single_root_segments_per_catch_up_slice = 1u;
        auto source = default_page_source(program, publish_program, facets, 0u, options);
        auto owner = source->canonical_store_owner();
        const auto original = owner->current_page_baseline();
        const auto history_size = owner->history_size();
        GpuPaintPersistentHierarchyWorkingRuntimeReport report;
        begin_page_runtime(runtime, source, 801u + uint64_t(pressure), options, program, report);

        GpuPaintPersistentHierarchyWorkingWire wire;
        GpuPaintPersistentHierarchyWorkingWireAppendState append;
        GpuPaintPersistentHierarchyWorkingReport wire_report;
        for (uint32_t facet = 0u; facet < facets; ++facet) {
            GpuPaintPersistentHierarchyWorkingSegment segment;
            segment.operation = GpuPaintWorkingOperation::Brush;
            auto& fp = segment.fixed_point;
            fp.quantum_world = 1. / 1024.; fp.relation_dimensions = 2;
            fp.max_lod = 6; fp.coordinate_error_q = 8; fp.inside_proof_enabled = 1;
            fp.inside_radius_q = 392; fp.outside_radius_q = 408; fp.precision_edge_limit_q = 128;
            segment.coverage.coverage_radius_q = 400;
            GpuPaintSparseFixedPointRootGpuRecord root{};
            root.facet_id = facet; root.ax = -900; root.bx = 900; root.cy = 900;
            segment.roots.push_back(root);
            require(gpu_paint_append_persistent_hierarchy_working_wire(segment, 2u, facets,
                wire, append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success,
                "sealed residency fixture must accept the complete Brush input");
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        uint64_t last_dispatch_peak = 0u;
        const auto step = [&] {
            require(std::chrono::steady_clock::now() < deadline, "sealed residency replay timeout");
            if (!runtime.candidate.dispatch_pending) {
                check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, program,
                    1u, options, report), "sealed residency dispatch");
                if (runtime.candidate.dispatch_pending && report.total_residency_bytes != 0u)
                    last_dispatch_peak = report.total_residency_bytes;
            }
            check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "sealed residency poll");
            if (runtime.candidate.dispatch_pending) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        };
        while (runtime.ready.applied_segment_count != 1u) step();
        require(runtime.ready.publication_verified && runtime.ready.cow_override_page_count != 0u,
            "sealed residency setup must really split and paint its first facet");
        runtime.cow_checkpoint_required = true;
        runtime.cow_checkpoint_page_capacity_hint = 0u;
        do { step(); } while (!report.cow_checkpoint_published);
        require(runtime.ready.applied_segment_count == 1u && runtime.ready.cow_root_override_count == 0u &&
            runtime.ready.cow_override_page_count == 0u && runtime.cow_checkpoint_count == 1u,
            "sealed residency setup needs one exact archived READY prefix");
        require(gpu_paint_persistent_hierarchy_working_freeze_brush_input(runtime, wire),
            "sealed residency must freeze the accepted input");
        do { step(); } while (!runtime.candidate.publication_verified || runtime.candidate.dispatch_pending ||
            runtime.candidate.work_continuation_pending || runtime.candidate.applied_segment_count != 2u);
        require(runtime.ready.applied_segment_count == 1u && report.sealed_private_drain &&
            last_dispatch_peak > (256ull << 10u),
            "sealed residency setup needs a genuinely newer private prefix");
        const auto private_buffer = runtime.candidate.cow_override_ssbo;
        const auto private_header = runtime.candidate.hierarchy.header_ssbo;
        const auto ready_header = runtime.ready.hierarchy.header_ssbo;
        const auto wire_hash = wire.prefix_payload_hashes.back();
        const auto normal_budget = options.total_residency_budget_bytes;
        if (pressure != Pressure::None) {
            options.total_residency_budget_bytes = pressure == Pressure::Impossible ? 1u :
                last_dispatch_peak - (128ull << 10u);
            bool rejected = false;
            for (unsigned attempt = 0u; attempt < 4u; ++attempt) {
                const auto status = gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire,
                    program, 1u, options, report);
                std::cout << "SealedResidency pressure=" << unsigned(pressure) << " attempt=" << attempt
                    << " status=" << unsigned(status) << " budget=" << options.total_residency_budget_bytes
                    << " peak=" << report.total_residency_exact_bytes << " checkpoint=" << report.cow_checkpoint_requested
                    << " ready=" << runtime.ready.applied_segment_count
                    << " candidate=" << runtime.candidate.applied_segment_count << '\n';
                require(!report.cow_checkpoint_requested && !runtime.cow_checkpoint_required &&
                    runtime.cow_checkpoint_count == 1u,
                    "SEALED_RESIDENCY_NO_EMPTY_CHECKPOINT: pressure must not archive the unchanged READY prefix again");
                require(runtime.candidate.cow_override_ssbo == private_buffer &&
                    runtime.candidate.hierarchy.header_ssbo == private_header && glIsBuffer(private_buffer) &&
                    runtime.ready.hierarchy.header_ssbo == ready_header &&
                    runtime.ready.applied_segment_count == 1u && wire.prefix_payload_hashes.back() == wire_hash &&
                    owner->current_page_baseline().semantic_identity == original.semantic_identity &&
                    owner->history_size() == history_size,
                    "pressure recovery must retain private work, immutable READY, accepted input and committed history");
                if (status == Status::AdmissionRejected) { rejected = true; break; }
                check_status(status, "sealed residency recovery");
                if (runtime.candidate.dispatch_pending) break;
                require(runtime.candidate.publication_verified && runtime.candidate.applied_segment_count == 2u,
                    "a byte-admission retry must not lose the completed private prefix");
            }
            if (pressure == Pressure::Impossible) {
                require(rejected && report.admission_reason ==
                    GpuPaintPersistentHierarchyWorkingAdmissionReason::ResidencyBudget,
                    "an impossible residency budget must reject finitely for automatic rollback");
                require(gpu_paint_persistent_hierarchy_working_release(runtime) &&
                    owner->current_page_baseline().semantic_identity == original.semantic_identity &&
                    owner->history_size() == history_size && glIsBuffer(source->base_view().header_ssbo),
                    "canceling the rejected stroke must preserve the committed predecessor and Undo history");
                return SurfacePaintHierarchySnapshot{};
            }
            require(!rejected && runtime.candidate.dispatch_pending,
                "reclaimable idle traversal memory must let the same private prefix continue");
            require(report.total_residency_bytes <= options.total_residency_budget_bytes,
                "the recovered dispatch must respect the unchanged constrained budget");
        }
        while (runtime.candidate.dispatch_pending || runtime.ready.applied_segment_count != facets ||
            runtime.ready.continuation_pending) step();
        // The tested continuation completes under its constrained grant. Receipt
        // materialization uses the same roomy budget in both exact-result oracles.
        options.total_residency_budget_bytes = normal_budget;
        const auto receipt = seal_page_result(runtime, wire, program, options, owner,
            GpuPaintCanonicalPageAuthorityOperation::Brush);
        const auto result = page_snapshot(receipt);
        publish_page_result(owner, receipt);
        GpuPaintCanonicalStoreShadowReport undo_report;
        GpuPaintCanonicalStoreHistoryPreflight history;
        GpuPaintCanonicalPageBaseline target;
        require(owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Undo,
            history, target, undo_report) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
            owner->commit_history_transition(history, undo_report) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched &&
            owner->current_page_baseline().semantic_identity == original.semantic_identity,
            "recovered stroke Undo must restore the exact committed predecessor");
        require(owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Redo,
            history, target, undo_report) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
            owner->commit_history_transition(history, undo_report) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched &&
            page_snapshot(owner->current_page_baseline().receipt) == result,
            "recovered stroke Redo must restore the exact complete result");
        return result;
    };
    const auto reference = replay(Pressure::None);
    require(replay(Pressure::Recoverable) == reference,
        "residency recovery must produce the same complete painted tree as the roomy-budget reference");
    replay(Pressure::Impossible);
    std::cout << "SealedResidency exact_recovery=1 finite_rejection=1 undo_redo=1\n";
}
