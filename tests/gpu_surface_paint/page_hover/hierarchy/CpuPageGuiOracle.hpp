#pragma once
// Included in Native.hpp's private namespace after CpuPageGui. Small-scene,
// post-endpoint production oracle; never a data source for the candidate.
struct CpuPageSelectorOracle final:TriangleSelector {
    explicit CpuPageSelectorOracle(const TriangleMesh& mesh):TriangleSelector(mesh){}
    std::vector<cpu_sparse::Key> selected_keys() const {
        FillRegionGraph graph;graph.revision=fill_region_revision();graph.topology_revision=fill_region_topology_revision();
        for(size_t i=0;i<m_triangles.size();++i) {
            const auto& triangle=m_triangles[i];
            if(triangle.valid()&&!triangle.is_split()&&triangle.is_selected_by_seed_fill())graph.facets.push_back(int(i));
        }
        std::vector<SurfacePaintCellKey> values;
        if(!fill_region_cell_keys(graph,8ull<<20,values))throw std::runtime_error("GUI oracle incompatible non-red leaf partition");
        std::vector<cpu_sparse::Key> keys;keys.reserve(values.size());
        for(const auto& key:values)keys.push_back({key.facet_id,uint32_t(key.child_path),uint32_t(key.child_path>>32u),key.level});
        return keys;
    }
    size_t leaf_count() const {
        return size_t(std::count_if(m_triangles.begin(),m_triangles.end(),[](const auto& t){return t.valid()&&!t.is_split();}));
    }
    nlohmann::json edge(const Vec2i32& indices) const {
        const auto& a=m_vertices.at(indices[0]).v;const auto& b=m_vertices.at(indices[1]).v;
        return nlohmann::json::array({nlohmann::json::array({a.x(),a.y(),a.z()}),nlohmann::json::array({b.x(),b.y(),b.z()})});
    }
};

inline nlohmann::json cpu_page_predicate_oracle(CpuPageGui& gui,const nlohmann::json& command,
                                               const GpuPaintMeshResources* resource) {
    if(!gui.predicates||!gui.ready||!gui.work||gui.future.valid()||!gui.work->complete||!resource||
       !gui.current(*resource)||command.at("request").get<uint64_t>()!=gui.request)
        throw std::runtime_error("GUI predicate oracle requires the exact current complete query");
    const auto& job=*gui.work;
    if(!job.geometry||job.geometry->its.indices.size()>2048u||job.geometry->its.vertices.size()>6144u)
        throw std::runtime_error("GUI predicate oracle is bounded to small fixtures");
    const auto deadline=Clock::now()+std::chrono::seconds(30);
    const auto check=[&]{
        if(!gui.current(*resource)||Clock::now()>=deadline)throw std::runtime_error("GUI predicate oracle stale/deadline");
        const auto stats=surface_paint_host_memory().stats();
        const auto budget=surface_paint_select_host_memory_budget(surface_paint_query_host_memory(),stats.used_bytes);
        if(budget.headroom_bytes<(32ull<<20))throw std::runtime_error("GUI predicate oracle low Host memory");
    };
    check();SurfacePaintHostMemoryScope scope(64ull<<20);
    struct Controls {
        Controls(){surface_paint_host_memory().acquire(32ull<<20,SurfacePaintHostMemoryKind::Scratch);}
        ~Controls(){surface_paint_host_memory().release(32ull<<20,SurfacePaintHostMemoryKind::Scratch);}
    } controls;
    SurfacePaintCompatibilityBudget budget;
    budget.max_materialized_facets=2048u;budget.max_nodes=120000u;budget.max_leaves=30000u;
    budget.max_leaf_edges=90000u;budget.max_stitch_pairs=90000u;budget.max_selector_nibbles=1000000u;
    budget.max_accounted_bytes=16ull<<20;
    std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> encoded;
    SurfacePaintSparseStructuralIdentity identity;GpuPaintPageCompatibilityArtifactReport receipt_report;
    if(!job.baseline.receipt->materialize_compatibility_data(budget,encoded,identity,receipt_report)||!encoded||!encoded->valid())
        throw std::runtime_error("GUI oracle production compatibility materialization failed");
    check();CpuPageSelectorOracle oracle(*job.geometry);oracle.deserialize(encoded->data(),true);
    if(oracle.leaf_count()>30000u)throw std::runtime_error("GUI oracle compatible leaf cap");
    const Vec3f hit(job.hit_point[0],job.hit_point[1],job.hit_point[2]);
    const auto clp=job.clip_active?TriangleSelector::ClippingPlane({job.clip_plane[0],job.clip_plane[1],job.clip_plane[2],-job.clip_plane[3]}):
                                  TriangleSelector::ClippingPlane{};
    oracle.bucket_fill_select_triangles(hit,int(job.seed[0]),clp,job.angle_degrees,true,true);
    const auto keys=oracle.selected_keys();const auto edges=oracle.get_seed_fill_contour();
    if(keys.empty()||keys.size()>30000u||edges.size()>90000u)throw std::runtime_error("GUI oracle result capacity");
    check();const auto output=std::filesystem::u8path(command.at("directory").get<std::string>());
    if(!output.is_absolute()||std::filesystem::exists(output)||!std::filesystem::create_directory(output))
        throw std::runtime_error("GUI oracle needs a fresh absolute directory");
    std::ofstream members(output/"members.jsonl",std::ios::binary),boundary(output/"boundary-local.jsonl",std::ios::binary);
    for(const auto& key:keys)members<<nlohmann::json(key).dump()<<'\n';
    for(const auto& edge:edges)boundary<<oracle.edge(edge).dump()<<'\n';
    members.flush();boundary.flush();check();
    if(!members||!boundary||!scope.valid)throw std::runtime_error("GUI oracle export/ownership failed");
    auto result=gui.predicate_identity();
    result.update({{"complete",true},{"production_selector_oracle",true},{"request",gui.request},
        {"members_path",(output/"members.jsonl").u8string()},{"boundary_path",(output/"boundary-local.jsonl").u8string()},
        {"member_count",keys.size()},{"boundary_count",edges.size()},{"seed_key",job.seed},{"material",job.material},
        {"compatible_leaf_count",oracle.leaf_count()},{"candidate_members_consumed",false},{"live_selector_materialized",false}});
    return result;
}
