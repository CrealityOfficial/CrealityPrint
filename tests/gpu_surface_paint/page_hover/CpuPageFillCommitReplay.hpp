#pragma once

// Included after the independent sparse Page oracle and production GPU fixture.
// This executes RegionCells against real WORK Pages, including disconnected
// equally colored islands. Comparing every output cell catches wrong-key writes.
namespace {
nlohmann::json cpu_page_fill_commit_replay(GLuint work, GLuint publish)
{
    BrushPageFillFixture fixture(work,publish);
    fixture.brush(false);
    fixture.brush(true);
    auto rows=nlohmann::json::array();
    FillMetrics metrics;
    for(const auto colors : {std::array<uint32_t,2>{2u,4u}, {4u,0u}, {0u,0u}}) {
        const auto before=fixture.owner->current_page_baseline();
        const auto cursor=fixture.owner->history_cursor();
        const auto original=fixture.snapshot();
        sparse_page::Selection selected;
        sparse_page::Key seed{};
        std::shared_ptr<GpuPaintRegionEdit> region;
        uint64_t peak=0;
        {
            SurfacePaintHostMemoryScope scope(sparse_page::PageSource::host_limit_bytes);
            {
                sparse_page::PageSource source(*fixture.owner,fixture.topology,nullptr,nullptr,nullptr,32u,256u,true,1u);
                seed=sparse_first_seed(source,colors[0],0u);
                selected=sparse_page::select(source,seed,colors[0]);
                source.check();
            }
            const uint64_t retained=uint64_t(selected.members.capacity())*sizeof(sparse_page::Key)+
                uint64_t(selected.boundaries.capacity())*sizeof(sparse_page::Boundary)+
                uint64_t(selected.contours.capacity())*sizeof(sparse_page::DrawEdge)+128u*1024u;
            region=sparse_page::make_fill_region(selected,colors[0],colors[1],uint32_t(fixture.mesh.its.indices.size()),
                before.revision,retained,[&]{require(fixture.owner->current_page_baseline().receipt==before.receipt,
                    "Page fill changed during logical transfer");});
            peak=scope.peak_bytes;
            require(scope.valid&&peak<=sparse_page::PageSource::host_limit_bytes,"Page fill combined Host quota");
            scope.close();
        }
        // Candidate selection and transfer have completed before building the
        // independent legacy oracle, so its materialization cannot serve them.
        const auto data=fixture.exact_selector_data();
        SparsePageOracle oracle(fixture.mesh,fixture.palette);
        oracle.deserialize(data,true);
        oracle.compare(selected,seed);
        auto hit=BrushPageFillFixture::seed(false,colors[1]);
        const auto triangle=sparse_page::detail::triangle(seed);
        hit.p0=hit.p1=((sparse_world(fixture.mesh,seed[0],triangle[0])+
            sparse_world(fixture.mesh,seed[0],triangle[1])+sparse_world(fixture.mesh,seed[0],triangle[2]))/3.).cast<float>();
        hit.facet_hint=int(seed[0]);
        size_t oracle_count=0;
        const auto expected=fixture.cpu_reference(data,{hit},colors[1],oracle_count);
        if(region->empty()) {
            require(colors[0]==colors[1]&&expected==original&&fixture.snapshot()==original&&
                fixture.owner->history_cursor()==cursor,"Page same-color no-op changed paint/history");
        } else {
            GpuPaintPersistentHierarchyWorkingWire wire;
            GpuPaintPersistentHierarchyWorkingWireAppendState append;
            GpuPaintPersistentHierarchyWorkingReport report;
            require(gpu_paint_visit_region_segments(*region,uint32_t(fixture.mesh.its.indices.size()),
                [&](GpuPaintPersistentHierarchyWorkingSegment&& segment) {
                    return gpu_paint_append_persistent_hierarchy_working_wire(segment,colors[1],uint32_t(fixture.mesh.its.indices.size()),
                        wire,append,report)==GpuPaintPersistentHierarchyWorkingStatus::Success;
                }),"Page logical fill production batched wire");
            fixture.commit_wire(wire,GpuPaintCanonicalPageAuthorityOperation::RegionCells);
            require(fixture.snapshot()==expected&&fixture.owner->history_cursor()==cursor+1u,
                "Page fill full GPU output differs from independent CPU bucket oracle");
            fixture.navigate(GpuPaintCanonicalStoreHistoryDirection::Undo,original,metrics);
            fixture.navigate(GpuPaintCanonicalStoreHistoryDirection::Redo,expected,metrics);
        }
        rows.push_back({{"source",colors[0]},{"target",colors[1]},{"selected",selected.members.size()},
            {"oracle_selected",oracle_count},{"region_cells",region->cell_count()},{"host_peak_bytes",peak},
            {"complete_members_boundary_equal",true},{"complete_gpu_paint_equal",true},{"passed",true}});
    }
    return rows;
}
}
