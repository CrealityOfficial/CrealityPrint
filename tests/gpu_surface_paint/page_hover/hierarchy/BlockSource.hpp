#pragma once
// Included in the private test namespace. No mesh, Page or selector ownership.
struct BlockSource {
    std::vector<uint64_t> identity;
    uint64_t borrowed_bytes=0, topology_upload_bytes=0, scalar_predicates=0;
    double cpu_prepare_ms=0,cpu_identity_ms=0;

    bool capture(const GpuPaintMeshResources& r) {
        const auto start=Clock::now();
        if(!exact_compact_current(r))throw std::runtime_error("block source certificate unavailable");
        const std::vector<uint64_t> next={r.mesh_revision,r.source_facet_count,r.compact_mixed_publication_serial,
            r.compact_mixed_working_revision,r.compact_mixed_logical_hash,r.source_position_buffer,r.source_facet_index_buffer,
            r.root_display_buffer,r.compact_mixed_root_buffer,r.compact_mixed_group_buffer,r.compact_mixed_group_tail_buffer,
            r.root_display_uploaded_bytes,r.compact_mixed_roots_uploaded_bytes,r.compact_mixed_uploaded_bytes};
        if(!identity.empty()&&identity!=next)throw std::runtime_error("block source changed; rearm required");
        const uint64_t retained=retained_gpu_bytes(r);
        if(identity.empty()){identity=next;borrowed_bytes=retained;}
        // Until allocation-level growth tracking is attached, fail closed on any
        // production change instead of hiding new storage in the borrowed total.
        if(retained!=borrowed_bytes)throw std::runtime_error("block borrowed allocation inventory changed");
        cpu_identity_ms+=std::chrono::duration<double,std::milli>(Clock::now()-start).count();
        return true;
    }
    template<class Neighbors>
    bool bind(const GpuPaintMeshResources& r,const TriangleMesh& mesh,const Neighbors& neighbors) {
        if(mesh.its.indices.size()!=r.source_facet_count||neighbors.size()!=r.source_facet_count)
            throw std::runtime_error("block source geometry unavailable");
        return capture(r);
    }
    template<class Neighbors>
    SurfacePaintHostVector<std::array<uint32_t,8>> topology(const TriangleMesh& mesh,
        const Neighbors& neighbors,uint32_t begin,uint32_t count) {
        if(count>4096||uint64_t(begin)+count>mesh.its.indices.size())throw std::runtime_error("block topology range");
        const auto start=Clock::now();
        SurfacePaintHostVector<std::array<uint32_t,8>> records(count);
        for(uint32_t local=0;local<count;++local) {
            const auto f=begin+local;const auto& face=mesh.its.indices[f];
            const Vec3f normal=block_source_normal(mesh.its,f);
            auto& out=records[local];out={invalid,invalid,invalid,0,0,0,0,0};
            for(uint32_t edge=0;edge<3;++edge) {
                const int g=neighbors[f][edge];if(g<0)continue;
                if(uint64_t(g)>=mesh.its.indices.size()||uint32_t(g)>=(1u<<29))throw std::runtime_error("block source neighbor range");
                const auto& other=mesh.its.indices[g];int match=-1;bool reversed=false;
                for(int e=0;e<3;++e) {
                    const int a=other[e],b=other[(e+1)%3];
                    if((a==face[edge]&&b==face[(edge+1)%3])||(b==face[edge]&&a==face[(edge+1)%3])) {
                        if(match>=0)throw std::runtime_error("block ambiguous source edge");
                        match=e;reversed=a==face[(edge+1)%3];
                    }
                }
                if(match<0||neighbors[g][match]!=int(f))throw std::runtime_error("block unsupported directed topology at root "+std::to_string(f));
                const Vec3f neighbor_normal=block_source_normal(mesh.its,uint32_t(g));
                const float weight=block_source_edge_weight(normal,neighbor_normal);
                out[edge]=(uint32_t(g)<<3)|uint32_t(match)|(reversed?4u:0u);
                std::memcpy(&out[4+edge],&weight,sizeof(weight));++scalar_predicates;
            }
        }
        topology_upload_bytes+=records.size()*sizeof(records[0]);
        cpu_prepare_ms+=std::chrono::duration<double,std::milli>(Clock::now()-start).count();
        return records;
    }
    nlohmann::json snapshot()const {
        return {{"identity",identity},{"borrowed_gpu_bytes",borrowed_bytes},
            {"source_topology_upload_bytes",topology_upload_bytes},{"cpu_scalar_predicates",scalar_predicates},
            {"cpu_source_prepare_ms",cpu_prepare_ms},{"cpu_identity_ms",cpu_identity_ms},{"cpu_selector_prepared",false},{"cpu_leaf_graph_prepared",false}};
    }
};
