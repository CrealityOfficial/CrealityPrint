// Small conditional-proof regression; actual GPU WORK soundness is separate.
#include "height_uniform_root_bound.hpp"

static SurfacePaintSparseStructuralSnapshotReceipt bound_baseline(SurfacePaintState state)
{
    SurfacePaintHierarchySnapshot snapshot;
    snapshot.default_state = state; // genuine Uniform implicit root, not source reference
    SurfacePaintSparseStructuralSnapshotReceipt receipt;
    require(SurfacePaintSparseStructuralSnapshotReceipt::validate(snapshot, receipt), "validated tiny baseline");
    return receipt;
}

static void check_height_uniform_root_bound()
{
    using Status = GpuPaintHeightBoundStatus;
    const auto single = GpuPaintHeightBoundHistory::SingleRetainedHeightFromThisBaseline;
    GpuPaintSparseFixedPointContract fp;
    fp.quantum_world = .125; fp.relation_dimensions = 3u; fp.inside_proof_enabled = 1u;
    fp.max_lod = 3u; fp.coordinate_error_q = 5u;
    fp.inside_radius_q = 2u; fp.outside_radius_q = 4u; fp.precision_edge_limit_q = 1u;
    GpuPaintSparseCoverageContract coverage; coverage.coverage_radius_q = 3u;
    GpuPaintPersistentHierarchyWorkingSegment::HeightRoot root;
    root.facet_id = 0u; root.az = -20; root.bz = 6; root.cz = 0;
    const auto baseline = bound_baseline(SurfacePaintState::Material1);
    const GpuPaintHeightBoundLimits limits{10000u, nullptr, nullptr};
    const auto evaluate = [&](const auto& old, const auto& cell, const auto& contract,
                              const auto& samples, uint32_t target = 2u) {
        return gpu_paint_height_uniform_root_mixed_lower_bound(old, 1u, cell, contract, samples, target, single, limits);
    };
    const auto result = evaluate(baseline, root, fp, coverage);
    // Independent concrete witnesses: source child0 is (-20,-7,-10), hence
    // Outside. Path2/1/0 is (1,0,-2), hence Inside; its proper nonroot ancestors
    // are (3,0,-10) and (1,0,-5), both forced by the two A2 exclusions.
    // Their shared root must stay Mixed after folding.
    require(result.status == Status::Complete && result.mixed_lower_bound >= 1u &&
        result.peak_stack_frames <= 4u && !result.accepted_input_verified &&
        !result.production_work_soundness_verified, "two actual integer witnesses preserve their common prefix");
    GpuPaintSparseFixedPointRootGpuRecord expanded;
    expanded.facet_id = 0u; expanded.az = -20; expanded.bz = 6; expanded.cz = 0;
    auto odd_key = surface_paint_root_cell_key(0u); SurfacePaintCellKey odd_child;
    require(surface_paint_child_cell_key(odd_key, static_cast<SurfacePaintChild>(1), odd_child) &&
        surface_paint_child_cell_key(odd_child, static_cast<SurfacePaintChild>(0), odd_key), "root-first odd key");
    GpuPaintSparseFixedPointTriangle odd_triangle;
    require(gpu_paint_sparse_fixed_point_cell_triangle(expanded, odd_key, odd_triangle) &&
        odd_triangle.vertices[0][2] == -7 && odd_triangle.vertices[1][2] == 0 && odd_triangle.vertices[2][2] == -2,
        "shared actual kernel truncates negative odd sum -1/2 toward0");
    auto crossing = root; crossing.az = -8; crossing.bz = crossing.cz = 8;
    auto value = evaluate(baseline, crossing, fp, coverage);
    require(value.status == Status::Complete && value.mixed_lower_bound == 0u,
        "symmetric crossing loses every Inside witness behind A2 and proves no Mixed");
    auto terminal = root;
    terminal.az = -4; terminal.bz = 4; terminal.cz = 4; // A2 painted equality
    value = evaluate(baseline, terminal, fp, coverage);
    require(value.status == Status::Complete && value.mixed_lower_bound == 0u && value.visited_cells == 1u &&
        value.unresolved_terminals == 1u, "A2 painted crossing cannot be counted Mixed");
    terminal.az = -7; terminal.bz = -2; terminal.cz = -2; // A2 unpainted equality
    value = evaluate(baseline, terminal, fp, coverage);
    require(value.status == Status::Complete && value.mixed_lower_bound == 0u && value.visited_cells == 1u &&
        value.unresolved_terminals == 1u, "A2 unpainted crossing cannot be counted Mixed");
    auto no_lod = fp; no_lod.max_lod = 0u; no_lod.coordinate_error_q = 2u;
    value = evaluate(baseline, root, no_lod, coverage);
    require(value.status == Status::Complete && value.mixed_lower_bound == 0u && value.unresolved_terminals == 1u,
        "unresolved max_lod is unknown, not old B");
    value = evaluate(baseline, root, fp, coverage, 1u);
    require(value.status == Status::Complete && value.mixed_lower_bound == 0u, "B equals T is legal and adds no new boundary");
    for (uint32_t bad : {128u, 254u, 255u, UINT32_MAX})
        require(evaluate(baseline, root, fp, coverage, bad).status == Status::InvalidInput, "invalid business target");
    require(evaluate(bound_baseline(SurfacePaintState::Unpainted), root, fp, coverage, 127u).status == Status::Complete,
        "material endpoints 0 and 127 stay legal");
    require(evaluate(bound_baseline(SurfacePaintState::Inherited), root, fp, coverage).status == Status::UnknownBaseline,
        "Inherited is not an already resolved business color");
    SurfacePaintSparseStructuralSnapshotReceipt invalid;
    require(evaluate(invalid, root, fp, coverage).status == Status::InvalidInput, "invalid receipt cannot supply B");
    SurfacePaintSparseHierarchy mixed(SurfacePaintState::Material1);
    auto key = surface_paint_root_cell_key(0u); SurfacePaintCellKey child;
    require(mixed.refine(key) && surface_paint_child_cell_key(key, static_cast<SurfacePaintChild>(0), child) &&
        mixed.write_uniform(child, SurfacePaintState::Material2), "real tiny Mixed initial hierarchy");
    SurfacePaintSparseStructuralSnapshotReceipt mixed_receipt;
    require(SurfacePaintSparseStructuralSnapshotReceipt::validate(mixed.snapshot(), mixed_receipt), "real Mixed receipt");
    require(evaluate(mixed_receipt, root, fp, coverage).status == Status::UnknownBaseline, "old Mixed never defaults Uniform");
    require(gpu_paint_height_uniform_root_mixed_lower_bound(baseline, 1u, root, fp, coverage, 2u,
        GpuPaintHeightBoundHistory::Unestablished, limits).status == Status::UnknownQualification,
        "missing complete retained history is unknown");
    auto foreign = root; foreign.facet_id = 1u;
    require(evaluate(baseline, foreign, fp, coverage).status == Status::InvalidInput, "source facet range bound");
    auto bad_fp = fp; bad_fp.max_lod = 17u; bad_fp.coordinate_error_q = 19u;
    require(evaluate(baseline, root, bad_fp, coverage).status == Status::InvalidInput, "Height never borrows reader L30");
    bad_fp = fp; bad_fp.quantum_world = .3;
    require(evaluate(baseline, root, bad_fp, coverage).status == Status::InvalidInput, "production power-of-two quantum");
    auto bad_coverage = coverage; bad_coverage.coverage_radius_q = UINT32_MAX;
    require(evaluate(baseline, root, fp, bad_coverage).status == Status::InvalidInput, "WORK signed radius cannot overflow");
    const GpuPaintHeightBoundLimits one_cell{1u, nullptr, nullptr};
    value = gpu_paint_height_uniform_root_mixed_lower_bound(baseline, 1u, root, fp, coverage, 2u, single, one_cell);
    require(value.status == Status::Stopped && value.visited_cells == 1u && value.mixed_lower_bound == 0u,
        "stopped unfinished root is never committed");
    const auto stop_now = [](void*) noexcept { return true; };
    const GpuPaintHeightBoundLimits cancelled{10000u, stop_now, nullptr};
    value = gpu_paint_height_uniform_root_mixed_lower_bound(baseline, 1u, root, fp, coverage, 2u, single, cancelled);
    require(value.status == Status::Stopped && value.visited_cells == 0u && value.mixed_lower_bound == 0u,
        "cancel before baseline query and DFS");
    auto deepest = fp; deepest.max_lod = 16u; deepest.coordinate_error_q = 18u;
    auto tall = root; tall.az = -kGpuPaintSparseFixedPointCoordinateLimit;
    tall.bz = kGpuPaintSparseFixedPointCoordinateLimit; tall.cz = 0;
    const GpuPaintHeightBoundLimits finite_deep{1000u, nullptr, nullptr};
    value = gpu_paint_height_uniform_root_mixed_lower_bound(baseline, 1u, tall, deepest, coverage, 2u, single, finite_deep);
    require(value.status == Status::Stopped && value.mixed_lower_bound == 0u && value.peak_stack_frames == 17u,
        "L0 through absolute L16 needs exactly17 fixed frames and stops without partial root credit");

    // Meaningful integration tier: actual mesh -> BVH -> metric -> Height
    // builder -> admitted wire, exactly as the existing test production path.
    indexed_triangle_set its;
    its.vertices = {Vec3f(0,0,-1), Vec3f(1,0,1), Vec3f(0,1,1)};
    its.indices.emplace_back(0,1,2);
    TriangleMesh mesh(its); MeshChunkTree tree; PaintChunkBuildParams params;
    params.target_facets_per_chunk = 1u; tree.build_from_mesh(mesh, params);
    const auto metric = make_surface_paint_transform_metric(Transform3d::Identity());
    GpuPaintStrokeBrushSample sample; sample.cursor_type = TriangleSelector::HEIGHT_RANGE;
    sample.p0 = Vec3f(0,0,-.28f); sample.radius = .56f; sample.state_value = 2u;
    auto precision = surface_paint_default_precision_contract(); precision.max_lod = 8u;
    GpuPaintPersistentHierarchyWorkingSegment segment;
    GpuPaintPersistentHierarchySegmentBuildReport build;
    require(gpu_paint_build_height_range_segment(mesh, tree, metric, sample, precision, segment, build) ==
        GpuPaintPersistentHierarchySegmentBuildStatus::Success && segment.height_roots.size() == 1u,
        "real builder chain creates the compact source root");
    GpuPaintPersistentHierarchyWorkingWire wire; GpuPaintPersistentHierarchyWorkingReport wire_report;
    require(gpu_paint_build_persistent_hierarchy_working_wire({segment}, sample.state_value, wire, wire_report) ==
        GpuPaintPersistentHierarchyWorkingStatus::Success, "real descriptor admission binds explicit target");
    value = gpu_paint_height_uniform_root_mixed_lower_bound(baseline, 1u, segment.height_roots[0],
        segment.fixed_point, segment.coverage, wire.target_state, single, limits);
    require(value.status == Status::Complete && value.mixed_lower_bound > 0u && value.peak_stack_frames <= 9u,
        "actual builder predicate supplies a positive conditional small-root proof");
}
