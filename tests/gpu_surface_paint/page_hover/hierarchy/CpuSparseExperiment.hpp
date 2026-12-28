#pragma once
// Included in Native.hpp's private namespace, after GL helpers and source export.
struct CpuSourceIdentity {
    std::array<uint64_t,15> values{};
    uint64_t borrowed=0;
    static std::array<uint64_t,15> value(const GpuPaintMeshResources& r) {
        return {r.mesh_revision,r.source_facet_count,r.compact_mixed_publication_serial,r.compact_mixed_working_revision,
            r.compact_mixed_logical_hash,r.source_position_buffer,r.source_facet_index_buffer,r.root_display_buffer,
            r.compact_mixed_root_buffer,r.compact_mixed_group_buffer,r.compact_mixed_group_tail_buffer,
            r.root_display_uploaded_bytes,r.compact_mixed_roots_uploaded_bytes,r.compact_mixed_uploaded_bytes,r.compact_mixed_group_split_bytes};
    }
    explicit CpuSourceIdentity(const GpuPaintMeshResources& r):values(value(r)),borrowed(retained_gpu_bytes(r)){check(r);}
    void check(const GpuPaintMeshResources& r)const {
        if(!exact_compact_current(r)||values!=value(r)||borrowed!=retained_gpu_bytes(r))
            throw std::runtime_error("CPU sparse source changed; rearm required");
    }
};
#include "CpuContourUpload.hpp"

struct CpuControlCharge {
    static constexpr uint64_t bytes=128u*1024u;
    bool acquired=false;
    void acquire(){surface_paint_host_memory().acquire(bytes,SurfacePaintHostMemoryKind::Scratch);acquired=true;}
    ~CpuControlCharge(){if(acquired)surface_paint_host_memory().release(bytes,SurfacePaintHostMemoryKind::Scratch);}
};

cpu_sparse::Link cpu_topology_link(const SurfacePaintFacetTopology& topology,uint32_t root,uint32_t edge) {
    const auto* link=topology.edge(root,uint8_t(edge));
    if(!link||edge>=3)throw std::runtime_error("CPU sparse topology missing");
    if(link->manifold_flags==1 && link->neighbor_facet==UINT32_MAX)return {};
    if((link->manifold_flags!=2&&link->manifold_flags!=34)||link->neighbor_facet>=topology.facet_count()||link->neighbor_edge>=3)
        throw std::runtime_error("CPU sparse unsupported topology");
    const auto* back=topology.edge(link->neighbor_facet,link->neighbor_edge);
    if(!back||back->neighbor_facet!=root||back->neighbor_edge!=edge||back->orientation_flip!=link->orientation_flip||
       back->manifold_flags!=link->manifold_flags)throw std::runtime_error("CPU sparse nonreciprocal topology");
    return {link->neighbor_facet,link->neighbor_edge,link->orientation_flip};
}

template<class Rows> void cpu_export_rows(const Rows& rows,const std::filesystem::path& path) {
    if(std::filesystem::exists(path))throw std::runtime_error("CPU sparse export freshness");
    std::ofstream stream(path,std::ios::binary);
    stream.write(reinterpret_cast<const char*>(rows.data()),std::streamsize(rows.size()*sizeof(typename Rows::value_type)));
    stream.close();if(!stream)throw std::runtime_error("CPU sparse export write");
}

template<class T,size_t N> void cpu_export_rows(const cpu_sparse::PagedVector<T,N>& rows,const std::filesystem::path& path) {
    if(std::filesystem::exists(path))throw std::runtime_error("CPU sparse export freshness");
    std::ofstream stream(path,std::ios::binary);
    rows.for_each_block([&](const T* block,size_t count){
        stream.write(reinterpret_cast<const char*>(block),std::streamsize(count*sizeof(T)));
    });
    stream.close();if(!stream)throw std::runtime_error("CPU sparse export write");
}

nlohmann::json execute_cpu_sparse(const nlohmann::json& config,const GpuPaintMeshResources& r,
                                const SurfacePaintFacetTopology& topology) {
    const auto began=Clock::now();
    SurfacePaintHostMemoryScope scope(128ull<<20);
    CpuControlCharge control;
    cpu_sparse::Selection selected;
    CpuContourUpload contour;
    std::unique_ptr<cpu_sparse::GlSource> data;
    cpu_sparse::ReadCosts costs;
    double prepare=0,traversal=0,upload=0,wall=0;
    int stage=0;auto stage_start=began;
    bool complete=false,verified=false;std::string stop;
    CpuSourceIdentity identity(r);
    const double deadline_ms=config.at("deadline_ms").get<double>();
    auto last_memory=Clock::time_point{};
    const auto progress=[&] {
        const auto now=Clock::now();
        if(identity.values!=CpuSourceIdentity::value(r))throw std::runtime_error("CPU sparse source generation changed");
        if(std::chrono::duration<double,std::milli>(now-began).count()>=deadline_ms)
            throw std::runtime_error("CPU sparse deadline");
        if(now-last_memory>=std::chrono::milliseconds(10)) {
            last_memory=now;
            const auto head=surface_paint_select_host_memory_budget(surface_paint_query_host_memory(),0);
            if(head.headroom_bytes<65536)throw std::runtime_error("CPU sparse low memory");
            scope.limit_bytes=std::min(scope.limit_bytes,scope.used_bytes+head.headroom_bytes);
        }
    };
    try {
        progress();control.acquire();
        if(!GLAD_GL_VERSION_4_3||topology.facet_count()!=r.source_facet_count)
            throw std::runtime_error("CPU sparse production capability/topology");
        cpu_sparse::Buffers buffers{r.root_display_buffer,r.compact_mixed_root_buffer,r.compact_mixed_group_buffer,r.compact_mixed_group_tail_buffer,
            r.root_display_uploaded_bytes,r.compact_mixed_roots_uploaded_bytes,r.compact_mixed_uploaded_bytes,r.compact_mixed_group_split_bytes,uint32_t(r.source_facet_count)};
        data=std::make_unique<cpu_sparse::GlSource>(buffers,[&]{identity.check(r);},progress,
            [&](uint32_t root,uint32_t edge){return cpu_topology_link(topology,root,edge);},&costs);
        prepare=std::chrono::duration<double,std::milli>(Clock::now()-stage_start).count();stage=1;stage_start=Clock::now();
        selected=cpu_sparse::select(*data,config.at("seed").get<cpu_sparse::Key>(),4);
        traversal=std::chrono::duration<double,std::milli>(Clock::now()-stage_start).count();stage=2;stage_start=Clock::now();
        contour.upload(selected,config.at("shader_directory").get_ref<const std::string&>(),r.source_position_buffer,r.source_facet_index_buffer,progress,[&](uint64_t bytes){
            uint64_t peak=0;
            if(!r.paged_store_residency||!gpu_paint_persistent_hierarchy_admit_peak_residency(identity.borrowed,bytes,r.paged_store_residency->staged_budget_bytes(),peak))
                throw std::runtime_error("CPU sparse production residency budget");
        });
        identity.check(r);progress();
        upload=std::chrono::duration<double,std::milli>(Clock::now()-stage_start).count();stage=3;
        wall=std::chrono::duration<double,std::milli>(Clock::now()-began).count();
        contour.audit(selected);verified=true;complete=true;
    }catch(const std::exception& e) {
        stop=e.what();
        if(stage<3) {
            const auto elapsed=std::chrono::duration<double,std::milli>(Clock::now()-stage_start).count();
            if(stage==0)prepare=elapsed;else if(stage==1)traversal=elapsed;else upload=elapsed;
            wall=std::chrono::duration<double,std::milli>(Clock::now()-began).count();
        }
    }
    const auto host_live=scope.used_bytes,host_peak=scope.peak_bytes;const bool valid=scope.valid;
    scope.close(); // Result/export lifetimes no longer belong to the private producer scope.
    nlohmann::json result={{"engine","cpu_sparse"},{"complete",complete},{"errors",complete?0:1},{"stop_reason",stop},
        {"cpu_selector_prepared",false},{"cpu_full_leaf_graph_prepared",false},{"cpu_sparse_traversal",true},{"gui_outline_tested",false},
        {"seed",config.at("seed")},{"material",4},{"mode","same_color"},{"clip","inactive"},
        {"query_wall_ms",wall},{"cold_ready_ms",wall},{"draw_ready",complete},{"contour_payload_verified",verified},
        {"contour_count",selected.contours.size()},{"members",selected.members.size()},{"boundaries",selected.boundaries.size()},
        {"budget_bytes",32ull<<20},{"owned_live_bytes",contour.buffer?contour.bytes:0},{"owned_peak_bytes",contour.buffer?contour.bytes:0},
        {"host_limit_bytes",128ull<<20},{"host_live_bytes",host_live},{"host_peak_bytes",host_peak},{"host_scope_valid",valid},
        {"effective_host_limit_bytes",scope.limit_bytes},
        {"host_accounting","tracked_payload_plus_bounded_control_reserve"},{"host_control_reserve_bytes",control.acquired?CpuControlCharge::bytes:0},
        {"source_cache_capacity_bytes",data?data->cached_source_capacity_bytes():0},{"source_cache_limit_bytes",16ull<<20},
        {"cost_profile",{{"schema","gpu_fill_cpu_sparse_cost_v1"},{"stage_wall_ms",{{"source_prepare",prepare},{"traversal",traversal},{"contour_upload",upload}}},
            {"unattributed_wall_ms",std::max(0.,wall-prepare-traversal-upload)},
            {"api",{{"read_calls",costs.calls},{"read_bytes",costs.bytes},{"read_wall_ms",costs.wall_ms}}},
            {"root_cache_hits",costs.root_hits},{"group_cache_hits",costs.group_hits},{"cache_misses",costs.misses},{"cache_evictions",costs.evictions},
            {"summary_count",selected.summary_count},{"contact_count",selected.contact_count},{"operation_count",selected.operation_count}}}};
    if(complete) {
        const auto output=std::filesystem::u8path(config.at("output").get<std::string>()).parent_path();
        cpu_export_rows(selected.members,output/"candidate-members.bin");cpu_export_rows(selected.boundaries,output/"candidate-boundary.bin");
        result["members_path"]=(output/"candidate-members.bin").u8string();result["boundary_path"]=(output/"candidate-boundary.bin").u8string();
    }
    return result;
}
