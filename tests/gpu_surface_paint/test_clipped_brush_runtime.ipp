// Bug 18739: real builder -> WORK -> Page receipt/history. The independent
// observer checks material state on both sides of the mesh-local clip plane.
void test_clipped_brush_runtime(GLuint program, GLuint publish)
{
    std::map<std::array<unsigned, 4>, SurfacePaintHierarchySnapshot> references;
    for (bool indexed : {false, true}) for (bool coplanar : {false, true})
    for (bool capsule : {false, true}) for (bool sphere : {false, true}) {
        if (coplanar && (capsule || sphere)) continue;
        indexed_triangle_set its;
        its.vertices = {Vec3f(-2.f, -.02f, 0.f), Vec3f(2.f, -.02f, 0.f), Vec3f(2.f, .02f, 0.f)};
        if (coplanar) its.vertices = {Vec3f(-50, -50, 0), Vec3f(50, -50, 0), Vec3f(0, 50, 0)};
        its.indices.emplace_back(0, 1, 2);
        TriangleMesh mesh(its);
        SurfacePaintFacetTopology topology;
        PaintTopologyBuildReport topology_report;
        require(surface_paint_build_facet_topology(its, topology, topology_report) ==
            PaintTopologyBuildResult::Success, "clipped brush topology");
        Transform3d transform = Transform3d::Identity();
        transform.linear().diagonal() = Vec3d(-2., 1.5, .5); // mirrored/nonuniform, frozen mesh-local plane
        const auto metric = make_surface_paint_transform_metric(transform);
        const auto precision = surface_paint_default_precision_contract();
        auto options = gpu_paint_persistent_hierarchy_working_options_for_source(
            1u, false, kGpuPaintMemoryFallbackBudgetBytes, false, true);
        options.use_history_index = true;
        options.use_incremental_history_index = indexed;
        options.archive_page_checkpoints = true;
        options.archive_checkpoint_pages = UINT32_MAX; // Seal the indexed pen-up path; checkpoint at publication.
        options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = 8u;
        options.max_segment_cell_tests = options.continuation_max_segment_cell_tests = 8u;
        auto source = default_page_source(program, publish, 1u, 1u, options);
        auto owner = source->canonical_store_owner();
        for (uint32_t target_state : {2u, 0u}) {
            GpuPaintStrokeBrushSample sample;
            sample.mode = capsule ? GpuPaintStrokeBrushMode::Capsule : GpuPaintStrokeBrushMode::Sphere;
            sample.cursor_type = sphere ? TriangleSelector::SPHERE : TriangleSelector::CIRCLE;
            sample.p0 = capsule ? Vec3f(-2.f, 0.f, 0.f) : Vec3f::Zero();
            sample.p1 = Vec3f(2.f, 0.f, 0.f);
            sample.dir = Vec3f(0, 0, -1);
            sample.radius = capsule ? .25f : 10.f;
            if (coplanar) sample.radius = 200.f;
            sample.facet_hint = 0; sample.state_value = target_state;
            sample.clipping = TriangleSelector::ClippingPlane({1.f, 0.f, 0.f, .13f});
            if (coplanar) sample.clipping = TriangleSelector::ClippingPlane({0.f, 0.f, 1.f, 0.f});
            GpuPaintPersistentHierarchyWorkingSegment segment;
            GpuPaintPersistentHierarchySegmentBuildReport input;
            require(gpu_paint_build_persistent_hierarchy_working_segment(mesh, topology, metric,
                sample, precision, segment, input) == GpuPaintPersistentHierarchySegmentBuildStatus::Success,
                "clipped brush production builder");
            require(segment.roots.size() == 1u && segment.roots.front().clip_enabled == 1u,
                "clip must be part of frozen root, not only a GUI admission flag");
            const auto& r = segment.roots.front();
            const double q = segment.fixed_point.quantum_world;
            require(coplanar || (std::abs(r.clip_a * q - 2. * (-2. - .13)) < 1e-5 &&
                std::abs(r.clip_b * q - 2. * (2. - .13)) < 1e-5),
                "plane distance must stay in world units under nonuniform reflection");
            GpuPaintPersistentHierarchyWorkingWire wire;
            GpuPaintPersistentHierarchyWorkingReport wire_report;
            std::vector<GpuPaintPersistentHierarchyWorkingSegment> predicates;
            for (float offset : {.09f, .11f, .13f}) {
                if (!coplanar) sample.clipping.offset = offset;
                require(gpu_paint_build_persistent_hierarchy_working_segment(mesh, topology, metric,
                    sample, precision, segment, input) == GpuPaintPersistentHierarchySegmentBuildStatus::Success,
                    "distinct frozen clip predicates");
                predicates.push_back(segment);
            }
            // A cold prefix followed by two overlapping predicates reaches
            // ordered execution; ordinary execution is an independent control.
            require(gpu_paint_build_persistent_hierarchy_working_wire(predicates, target_state,
                wire, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success,
                "clipped brush frozen wire");
            uint64_t original_hash = 0, changed_hash = 0;
            require(gpu_paint_persistent_hierarchy_working_wire_prefix_hash(wire, 3u, original_hash), "clip hash");
            auto changed = wire; ++changed.roots.front().clip_a;
            require(gpu_paint_persistent_hierarchy_working_wire_prefix_hash(changed, 3u, changed_hash) &&
                original_hash != changed_hash, "clip must bind immutable history hash");
            Fixture fixture(1u, 1u);
            GpuPaintPersistentHierarchyWorkingRuntimeReport report;
            const auto before = owner->current_page_baseline();
            begin_page_runtime(fixture.runtime, source, 18739u + target_state, options, program, report);
            check_status(gpu_paint_persistent_hierarchy_working_dispatch(fixture.runtime, wire,
                program, 1u, options, report), "clipped brush dispatch");
            // Only the incremental Page path offers the private pen-up seal.
            if (indexed) require(gpu_paint_persistent_hierarchy_working_freeze_brush_input(fixture.runtime, wire), "clip freeze");
            bool ordered_observed = false;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
            auto& runtime = fixture.runtime;
            for (;;) {
                require(std::chrono::steady_clock::now() < deadline, "clipped brush deadline");
                check_status(gpu_paint_persistent_hierarchy_working_poll(runtime, report), "clip poll");
                if (runtime.candidate.work_continuation_pending && !runtime.candidate.dispatch_pending &&
                    runtime.candidate.continuation_frontier_count) {
                    const auto count = runtime.candidate.continuation_frontier_count;
                    std::vector<GpuPaintPersistentHierarchyWorkingFrontierGpuRecord> cells(count);
                    GLint previous = 0; glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &previous);
                    glBindBuffer(GL_SHADER_STORAGE_BUFFER, runtime.candidate.continuation_frontier_is_a ?
                        runtime.frontier_a_ssbo : runtime.frontier_b_ssbo);
                    glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, GLsizeiptr(count * sizeof(cells.front())), cells.data());
                    glBindBuffer(GL_SHADER_STORAGE_BUFFER, GLuint(previous));
                    require(glGetError() == GL_NO_ERROR, "actual ordered clip frontier readback");
                    for (const auto& cell : cells)
                        ordered_observed |= (cell.reserved & kGpuPaintPersistentHierarchyWorkingFrontierOrderedBrush) != 0u;
                }
                if (runtime.ready.publication_verified && !runtime.ready.continuation_pending &&
                    runtime.ready.applied_segment_count == wire.segments.size() && !runtime.candidate.dispatch_pending) break;
                check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire,
                    program, 1u, options, report), "clip continuation");
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            require(!indexed || coplanar || ordered_observed, "clipped brush must execute real ordered predicates");
            require(indexed || !ordered_observed, "ordinary control unexpectedly entered ordered mode");
            const auto receipt = seal_page_result(fixture.runtime, wire, program, options, owner,
                GpuPaintCanonicalPageAuthorityOperation::Brush);
            publish_page_result(owner, receipt);
            const auto snapshot = page_snapshot(receipt);
            const std::array<unsigned, 4> case_key{{unsigned(coplanar), unsigned(capsule), unsigned(sphere), target_state}};
            if (!indexed) references[case_key] = snapshot;
            else require(snapshot == references.at(case_key), "ordered and ordinary clipped results must match exactly");
            if (coplanar) require(snapshot.nodes.size() == 1u, "coplanar visible interior must stay uniform without subdivision");
            SurfacePaintSparseHierarchy observed;
            require(surface_paint_hierarchy_from_snapshot(snapshot, observed), "clipped brush actual Page observer");
            size_t visible = 0, hidden = 0;
            const double epsilon = surface_paint_target_cell_size(sample.radius, precision);
            for (uint64_t a = 1; a < 63; ++a) for (uint64_t b = 1; a + b < 64; ++b) {
                const uint64_t c = 64 - a - b;
                const double x = (-2. * a + 2. * b + 2. * c) / 64.;
                if (!coplanar && std::abs(2. * (x - .13)) <= epsilon) continue; // declared boundary precision only
                SurfacePaintCellKey key;
                SurfacePaintState state;
                require(observed.query(0u, {{{a, b, c}}, 64u}, key, state), "clipped brush exact barycentric query");
                require(uint32_t(state) == (coplanar || x <= .13 ? target_state : 1u),
                    "visible half must change; hidden half must preserve prior seam mark");
                (coplanar || x <= .13 ? visible : hidden)++;
            }
            require(visible > 100 && (coplanar || hidden > 100), "clipped brush must check both sides");
            const auto after = owner->current_page_baseline();
            GpuPaintCanonicalStoreHistoryPreflight preflight;
            GpuPaintCanonicalPageBaseline history_target;
            GpuPaintCanonicalStoreShadowReport history;
            require(owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Undo,
                preflight, history_target, history) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
                history_target.semantic_identity == before.semantic_identity &&
                owner->commit_history_transition(preflight, history) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched,
                "clipped brush Page undo");
            require(owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Redo,
                preflight, history_target, history) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
                history_target.semantic_identity == after.semantic_identity &&
                owner->commit_history_transition(preflight, history) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched,
                "clipped brush Page redo");
            require(page_snapshot(owner->current_page_baseline().receipt) == snapshot, "clip redo exact state");
            source = stage_current_page(owner, program, publish, options);
            std::cout << "ClippedBrushRuntime indexed=" << indexed << " ordered_observed=" << ordered_observed
                << " coplanar=" << coplanar << " sphere=" << sphere << " capsule=" << capsule << " target=" << target_state
                << " visible_checks=" << visible << " hidden_checks=" << hidden << " nodes=" << snapshot.nodes.size()
                << " result=passed\n";
        }
    }
}
