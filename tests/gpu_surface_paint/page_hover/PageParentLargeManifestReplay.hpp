#pragma once
// Included beside PageParentManifestReplay after the real WORK Page fixture.
// The archive and authority receipt below are produced by the ordinary GPU
// HeightRange/seal/publish path; no facet count or receipt evidence is forged.
namespace page_parent_large_manifest_regression {
constexpr uint32_t facet_count=65537u;
constexpr uint64_t proof_scratch_limit_bytes=uint64_t(128u)<<20u;
struct FixtureControlCharge {
    // Conservative reservation for this fixed test's ordinary std::vector mesh,
    // height-builder, segment/wire payloads and transient reallocations. The
    // production archive/topology allocators additionally charge real capacity.
    static constexpr uint64_t bytes=uint64_t(64u)<<20u;
    FixtureControlCharge(){surface_paint_host_memory().acquire(bytes,SurfacePaintHostMemoryKind::Scratch);}
    ~FixtureControlCharge(){surface_paint_host_memory().release(bytes,SurfacePaintHostMemoryKind::Scratch);}
};

inline TriangleMesh mesh()
{
    indexed_triangle_set triangles;
    triangles.vertices.reserve(size_t(facet_count)*3u);
    triangles.indices.reserve(facet_count);
    for(uint32_t facet=0u;facet<facet_count;++facet) {
        const int first=int(triangles.vertices.size());
        const float x=float(facet*2u);
        triangles.vertices.emplace_back(x,0.f,0.f);
        triangles.vertices.emplace_back(x+1.f,0.f,0.f);
        triangles.vertices.emplace_back(x,1.f,0.f);
        triangles.indices.emplace_back(first,first+1,first+2);
    }
    return TriangleMesh(triangles);
}

inline void paint_all_roots(BrushPageFillFixture& fixture)
{
    // Use the real HeightRange builder: this flat mesh is wholly inside the
    // [-1,1] band. Production partitioning then needs only 65 descriptors,
    // instead of one RegionCells descriptor per facet. This large publication
    // also needs a COW override for every real root: the tiny fixture's artificial
    // 8192 frontier caps that table and provably overflowed on this input.
    // Use only the source-sized subset of the ordinary production frontier.
    // Production dynamic Host/residency policy and the 30-second WORK deadline
    // remain intact. Only the later metadata proof has a private 128 MiB quota.
    const auto production=gpu_paint_persistent_hierarchy_working_options_for_source(
        facet_count,true,kGpuPaintMemoryFallbackBudgetBytes,false,true);
    require(facet_count<=production.frontier_capacity&&
        fixture.options.total_residency_budget_bytes==production.total_residency_budget_bytes,
        "large parent source frontier must fit the unchanged production policy and residency budget");
    fixture.options.frontier_capacity=facet_count;
    MeshChunkTree tree;
    tree.build_from_mesh(fixture.mesh,PaintChunkBuildParams{});
    GpuPaintStrokeBrushSample sample;
    sample.cursor_type=TriangleSelector::HEIGHT_RANGE;
    sample.p0=sample.p1=Vec3f(0.f,0.f,-1.f);
    sample.radius=2.f;
    sample.state_value=2u;
    GpuPaintPersistentHierarchyWorkingSegment segment;
    GpuPaintPersistentHierarchySegmentBuildReport build;
    require(gpu_paint_build_height_range_segment(fixture.mesh,tree,
        make_surface_paint_transform_metric(Transform3d::Identity()),sample,
        surface_paint_default_precision_contract(),segment,build)==
            GpuPaintPersistentHierarchySegmentBuildStatus::Success&&
        segment.height_roots.size()==facet_count&&segment.roots.empty(),
        "large parent production HeightRange builder must select every real source root");
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> batches;
    GpuPaintHeightRangeBatchReport partition;
    require(gpu_paint_partition_height_range_segment(std::move(segment),batches,
        1024u,kGpuPaintHeightRangeWorkPerBatch,&partition)&&batches.size()==65u,
        "large parent production HeightRange partition");
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingWireAppendState append;
    GpuPaintPersistentHierarchyWorkingReport report;
    for(const auto& batch:batches)
        require(gpu_paint_append_persistent_hierarchy_working_wire(batch,2u,facet_count,
            wire,append,report)==GpuPaintPersistentHierarchyWorkingStatus::Success,
            "large parent production HeightRange wire");
    require(wire.roots.size()==facet_count&&wire.initial_height_facets.size()==facet_count&&
        wire.segments.size()==65u,
        "large parent wire must really cover every distinct source facet");
    fixture.options.max_segment_cell_tests=65536u;
    fixture.options.continuation_max_segment_cell_tests=65536u;
    fixture.commit_wire(wire,GpuPaintCanonicalPageAuthorityOperation::HeightRange);
}

template<class Container> struct RestoreMoved {
    Container& live;
    Container saved;
    explicit RestoreMoved(Container& value):live(value),saved(std::move(value)){}
    ~RestoreMoved(){live=std::move(saved);}
    RestoreMoved(const RestoreMoved&)=delete;
    RestoreMoved& operator=(const RestoreMoved&)=delete;
};

inline nlohmann::json run(GLuint work,GLuint publish)
{
    using Slic3r::GUI::page_parent_manifest_covers_baseline;
    const auto before=surface_paint_host_memory().stats();
    nlohmann::json result;
    {
        {
            FixtureControlCharge controls;
            BrushPageFillFixture fixture(work,publish,mesh());
            require(fixture.mesh.facets_count()==facet_count&&fixture.topology.facet_count()==facet_count,
                "large parent fixture real mesh and neighbor topology");
            paint_all_roots(fixture);
            const auto baseline=fixture.owner->current_page_baseline();
            require(baseline.valid()&&baseline.page_authority&&baseline.receipt&&baseline.archive&&
                baseline.receipt->archive()==baseline.archive&&baseline.root_count==facet_count,
                "large parent needs real published Page authority");
            require(!baseline.archive->canonical_source->has_compatibility_receipt()&&
                baseline.archive->canonical_replaced_roots.size()==facet_count,
                "large parent must exceed the old cap with a native Page-only origin");
            const auto history_size=fixture.owner->history_size();
            const auto history_cursor=fixture.owner->history_cursor();
            const auto painting=fixture.snapshot();
            require(painting.nodes.size()==facet_count,
                "large parent published snapshot must contain every painted root");
            for(const auto& node:painting.nodes)
                require(node.kind==SurfacePaintHierarchyNodeKind::Uniform&&uint32_t(node.state)==2u,
                    "large parent GPU HeightRange must paint every source root");
            std::cout<<"PageParentLargeManifest source_facets="<<facet_count
                <<" published_manifest="<<baseline.archive->canonical_replaced_roots.size()
                <<" configured_frontier_capacity="<<fixture.options.frontier_capacity
                <<" total_residency_budget_bytes="<<fixture.options.total_residency_budget_bytes
                <<" proof_scratch_limit_bytes="<<proof_scratch_limit_bytes
                <<" production_host_dynamic_limit_bytes="<<surface_paint_host_memory().stats().limit_bytes
                <<" work_deadline_seconds=30"
                <<" real_gpu_publication=1 same_immutable_archive=1\n"<<std::flush;
            size_t rejected=0u;
            uint64_t proof_peak_bytes=0u;
            {
            // WORK/seal and compatibility snapshotting deliberately live outside
            // this same-thread quota. Production may transfer their ownership
            // across workers and refresh its RAM-based global limit.
            SurfacePaintHostMemoryScope proof_scope(proof_scratch_limit_bytes);
            {
            require(page_parent_manifest_covers_baseline(baseline,*baseline.archive),
                "LARGE_PARENT_MANIFEST_RED: real published same Page with 65537 changes must reuse its exact immutable parent");
            const auto reject_baseline=[&](auto mutate){
                auto changed=baseline;mutate(changed);
                require(!page_parent_manifest_covers_baseline(changed,*baseline.archive),
                    "large parent invalid authority binding admitted");++rejected;
            };
            reject_baseline([](auto& value){value.receipt.reset();});
            reject_baseline([](auto& value){value.archive.reset();});
            reject_baseline([](auto& value){value.page_authority=false;});
            reject_baseline([](auto& value){++value.root_count;});
            reject_baseline([](auto& value){value.semantic_identity.visible_hash^=1u;});
            auto copied=std::make_shared<GpuPaintWorkingPageArchive>(*baseline.archive);
            require(!page_parent_manifest_covers_baseline(baseline,*copied),
                "equal copied metadata must not earn same-Page identity or bypass the bounded cross-archive proof");
            ++rejected;
            copied->canonical_origin_token=std::make_shared<const uint8_t>(0u);
            require(!page_parent_manifest_covers_baseline(baseline,*copied),
                "large sibling/foreign origin must remain unavailable for reuse");
            ++rejected;copied.reset();

            // Published values are immutable by contract. Temporarily removing
            // whole metadata owners exercises O(1) binding/shape guards; RAII
            // restores them before any further producer or publication work.
            auto& archive=const_cast<GpuPaintWorkingPageArchive&>(*baseline.archive);
            bool refused=false;
            {
                RestoreMoved<decltype(archive.canonical_replaced_roots)> restore(archive.canonical_replaced_roots);
                refused=!page_parent_manifest_covers_baseline(baseline,archive);
            }
            require(refused,"large parent missing same-owner manifest admitted");++rejected;
            {
                RestoreMoved<decltype(archive.root_directory)> restore(archive.root_directory);
                refused=!page_parent_manifest_covers_baseline(baseline,archive);
            }
            require(refused,"large parent missing same-owner root directory admitted");++rejected;
            {
                using Directory=GpuPaintArchiveRootTable::BlockDirectory;
                auto& directory=const_cast<Directory&>(archive.roots.block_owners());
                RestoreMoved<Directory> restore(directory);
                refused=!page_parent_manifest_covers_baseline(baseline,archive);
            }
            require(refused,"large parent missing same-owner root block directory admitted");++rejected;
            require(page_parent_manifest_covers_baseline(baseline,*baseline.archive),
                "large parent proof failed to restore published metadata");
            }
            require(proof_scope.valid&&proof_scope.used_bytes==0u,
                "large parent same-thread metadata proof storage did not retire");
            proof_peak_bytes=proof_scope.peak_bytes;
            }
            require(fixture.owner->current_page_baseline().receipt==baseline.receipt&&
                fixture.owner->history_size()==history_size&&fixture.owner->history_cursor()==history_cursor&&
                fixture.snapshot()==painting&&page_parent_manifest_covers_baseline(baseline,*baseline.archive),
                "large parent probes changed retained painting/history or failed to restore metadata");
            result={{"passed",true},{"source_facets",facet_count},{"manifest_entries",facet_count},
                {"real_gpu_publication",true},{"same_immutable_archive",true},{"rejections",rejected},
                {"configured_frontier_capacity",fixture.options.frontier_capacity},
                {"production_frontier_capacity",gpu_paint_persistent_hierarchy_working_options_for_source(
                    facet_count,true,kGpuPaintMemoryFallbackBudgetBytes,false,true).frontier_capacity},
                {"total_residency_budget_bytes",fixture.options.total_residency_budget_bytes},
                {"work_deadline_seconds",30u},
                {"proof_scratch_scope","same_thread_metadata_only"},
                {"proof_scratch_limit_bytes",proof_scratch_limit_bytes},{"proof_scratch_peak_bytes",proof_peak_bytes},
                {"production_host_budget_dynamic",true},{"host_control_reservation_bytes",FixtureControlCharge::bytes},
                {"host_global_limit_before_bytes",before.limit_bytes},
                {"host_used_before_bytes",before.used_bytes},{"host_global_peak_before_bytes",before.peak_bytes}};
        }
        const auto retired=surface_paint_host_memory().stats();
        require(retired.used_bytes==before.used_bytes,
            "large parent fixture did not retire cross-thread Host ownership");
        // These are process high-water marks, not a fabricated fixture peak.
        result["host_used_after_bytes"]=retired.used_bytes;
        result["host_global_peak_after_bytes"]=retired.peak_bytes;
        result["host_global_limit_after_bytes"]=retired.limit_bytes;
    }
    require(surface_paint_host_memory().stats().used_bytes==before.used_bytes,
        "large parent fixture changed retained Host ownership");
    return result;
}
}
