#pragma once
#include <filesystem>
#include <chrono>
#include "slic3r/GUI/GpuSurfacePaint/Fill/CpuPageFillRegion.hpp"

static void check_batched_fill_consumption()
{
    using namespace Slic3r::GUI::PageFill::cpu_sparse;
    const auto before=surface_paint_host_memory().stats().used_bytes;
    {
        SurfacePaintHostMemoryScope scope(128ull<<20);
        Selection selection;
        for(uint32_t i=10001u;i>0u;--i)
            selection.members.push_back({0u,gpu_paint_region_morton_lo((i-1u)<<18u),0u,7u});
        selection.members.push_back({1u,0u,0u,0u});
        SurfacePaintRevision revision;revision.mesh_revision=7u;revision.commit_revision=11u;
        auto compact=make_fill_region(selection,4u,3u,2u,revision,scope.used_bytes,[]{});
        auto legacy=std::make_shared<GpuPaintRegionEdit>();legacy->base_revision=revision;
        for(size_t i=0;i<compact->cell_count();++i)legacy->cells.push_back(compact->cell_at(i));
        GpuPaintStrokeBrushSample first,second;first.region=compact;second.region=legacy;
        require(gpu_paint_stroke_input_hash({first})==gpu_paint_stroke_input_hash({second}),
            "compact membership changed frozen stroke identity");
        std::vector<GpuPaintPersistentHierarchyWorkingSegment> reference;
        require(gpu_paint_build_region_segments(*legacy,2u,reference),"reference region conversion");
        GpuPaintPersistentHierarchyWorkingWire expected,actual;
        GpuPaintPersistentHierarchyWorkingWireAppendState e_state,a_state;
        GpuPaintPersistentHierarchyWorkingReport report;
        for(const auto& span:reference)
            require(gpu_paint_append_persistent_hierarchy_working_wire(span,3u,2u,expected,e_state,report)==
                GpuPaintPersistentHierarchyWorkingStatus::Success,"reference wire append");
        size_t spans=0,peak=0;
        require(gpu_paint_visit_region_segments(*compact,2u,[&](auto&& span) {
            ++spans;peak=std::max(peak,span.roots.capacity()*sizeof(span.roots[0]));
            return gpu_paint_append_persistent_hierarchy_working_wire(span,3u,2u,actual,a_state,report)==
                GpuPaintPersistentHierarchyWorkingStatus::Success;
        }),"compact production wire append");
        require(spans==4u&&peak<=4096u*sizeof(GpuPaintSparseFixedPointRootGpuRecord)&&actual.roots.size()==expected.roots.size()&&
            actual.prefix_payload_hashes==expected.prefix_payload_hashes&&
            std::memcmp(actual.roots.data(),expected.roots.data(),actual.roots.size()*sizeof(actual.roots[0]))==0,
            "bounded production wire differs from materialized input");
        // Dump verification follows the production contract-only path, with
        // roots streamed directly from the retained wire and unchanged file ABI.
        auto contracts=reference;
        for(auto& contract:contracts)std::vector<GpuPaintSparseFixedPointRootGpuRecord>().swap(contract.roots);
        const auto file=std::filesystem::temp_directory_path()/(
            "fill-batched-wire-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())+".bin");
        struct Cleanup {std::filesystem::path path;~Cleanup(){std::error_code error;std::filesystem::remove(path,error);}} cleanup{file};
        std::string error;
        require(!gpu_paint_persistent_hierarchy_working_dump_wire(contracts,3u,1u,7u,1u,11u,1u,file.string(),error),
            "contract-only dump accepted missing authoritative roots");
        require(gpu_paint_persistent_hierarchy_working_dump_wire(contracts,3u,1u,7u,1u,11u,1u,file.string(),error,&actual),
            "bounded dump could not stream retained wire");
        std::vector<GpuPaintPersistentHierarchyWorkingSegment> loaded;
        uint32_t target;uint64_t stroke,mesh,domain,base,serial;
        require(gpu_paint_persistent_hierarchy_working_load_wire(file.string(),loaded,target,stroke,mesh,domain,base,serial,error)&&
            loaded.size()==reference.size()&&target==3u&&stroke==1u&&mesh==7u&&base==11u,"bounded dump metadata");
        for(size_t i=0;i<loaded.size();++i)require(loaded[i].roots.size()==reference[i].roots.size()&&
            std::memcmp(loaded[i].roots.data(),reference[i].roots.data(),loaded[i].roots.size()*sizeof(loaded[i].roots[0]))==0,
            "bounded dump changed exact roots");
        auto ambiguous=*compact;ambiguous.cells.push_back(legacy->cells.front());
        size_t exposed=0;
        require(!gpu_paint_visit_region_segments(ambiguous,2u,[&](auto&&){++exposed;return true;})&&exposed==0u,
            "ambiguous dual input exposed a private prefix");
        require(scope.valid&&scope.peak_bytes<=scope.limit_bytes,"bounded conversion exceeded quota");
    }
    require(surface_paint_host_memory().stats().used_bytes==before,"bounded conversion leaked members or staging");
}
