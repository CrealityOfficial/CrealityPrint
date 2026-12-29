// Included after BrushPageFillFixture inside its anonymous namespace.
// Opt-in diagnostic only: production Height8 -> separate same-color Capsule
// drag, using unchanged production precision and runtime budgets on three faces.
void export_hover_height_then_drag(GLuint work, GLuint publish)
{
    const char* output = std::getenv("GPU_PAINT_PAGE_HOVER_HEIGHT_EXPORT");
    if (!output || !*output) return;
    auto mesh = connected_fill_mesh();
    for (auto& v : mesh.its.vertices) {
        v.x() *= 16.f;
        v.y() *= 16.f;
        v.z() = v.y();
    }
    BrushPageFillFixture fixture(work,publish,std::move(mesh));
    const auto precision = surface_paint_default_precision_contract();
    GpuPaintStrokeBrushSample height;
    height.cursor_type = TriangleSelector::HEIGHT_RANGE;
    height.p0 = height.p1 = Vec3f(0.f,0.f,12.f);
    height.radius = 8.f; height.state_value = 2u;
    MeshChunkTree tree;
    tree.build_from_mesh(fixture.mesh,PaintChunkBuildParams{});
    GpuPaintPersistentHierarchyWorkingSegment segment;
    GpuPaintPersistentHierarchySegmentBuildReport build;
    require(gpu_paint_build_height_range_segment(fixture.mesh,tree,
        make_surface_paint_transform_metric(Transform3d::Identity()),height,precision,segment,build) ==
        GpuPaintPersistentHierarchySegmentBuildStatus::Success,"hover Height8 production builder");
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> batches;
    require(gpu_paint_partition_height_range_segment(std::move(segment),batches),"hover Height8 partition");
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingWireAppendState append;
    GpuPaintPersistentHierarchyWorkingReport report;
    for (const auto& batch : batches)
        require(gpu_paint_append_persistent_hierarchy_working_wire(batch,2u,3u,wire,append,report) ==
            GpuPaintPersistentHierarchyWorkingStatus::Success,"hover Height8 typed wire");
    fixture.commit_wire(wire,GpuPaintCanonicalPageAuthorityOperation::HeightRange);

    GpuPaintStrokeBrushSample drag;
    drag.cursor_type = TriangleSelector::SPHERE;
    drag.mode = GpuPaintStrokeBrushMode::Capsule;
    drag.p0 = Vec3f(10.f,4.f,4.f); drag.p1 = Vec3f(16.f,4.f,4.f);
    drag.dir = Vec3f(0.f,1.f,-1.f); drag.radius = 3.f; drag.state_value = 2u;
    drag.facet_hint = drag.seed_cell_id = 0;
    require(gpu_paint_compute_facet_barycentric(fixture.mesh,0u,drag.p0,drag.hit_barycentric),
        "hover Capsule source barycentric");
    require(gpu_paint_build_persistent_hierarchy_working_segment(fixture.mesh,fixture.topology,
        fixture.geometry,drag,precision,segment,build) == GpuPaintPersistentHierarchySegmentBuildStatus::Success,
        "hover Capsule production builder");
    wire = {}; append = {};
    require(gpu_paint_append_persistent_hierarchy_working_wire(segment,2u,3u,wire,append,report) ==
        GpuPaintPersistentHierarchyWorkingStatus::Success,"hover Capsule typed wire");
    fixture.commit_wire(wire,GpuPaintCanonicalPageAuthorityOperation::Brush);
    require(fixture.owner->history_size() == 2u,"hover Height then Capsule two Page transactions");
    GpuPaintHoverTest::export_fixture(fixture.mesh,fixture.topology,
        fixture.owner->current_page_baseline().receipt,"GPU_PAINT_PAGE_HOVER_HEIGHT_EXPORT");
}
