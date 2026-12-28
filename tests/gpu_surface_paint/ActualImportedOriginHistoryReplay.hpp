// Optional full original STL replay. No simplified or root-domain substitute.
#ifndef GPU_PAINT_TEST_ACTUAL_IMPORTED_ORIGIN_HISTORY_REPLAY_HPP
#define GPU_PAINT_TEST_ACTUAL_IMPORTED_ORIGIN_HISTORY_REPLAY_HPP
namespace {
constexpr size_t actual_origin_reference_node_limit=16'000'000u;
constexpr size_t actual_origin_probe_limit=32u;
constexpr size_t actual_origin_region_limit=65'536u;
struct ActualOriginProbe:ClippedFillProbe {
    using ClippedFillProbe::ClippedFillProbe;
    std::vector<uint32_t> component(const GpuPaintStrokeBrushSample& seed,size_t& total){
        require(legacy_leaf(seed)>=0,"actual source barycentric centroid must be valid for independent original CPU bucket");
        TriangleSelector::bucket_fill_select_triangles(seed.p0,seed.facet_hint,{},30.f,true,true);
        std::vector<uint32_t> selected;total=0u;
        for(size_t i=0u;i<m_triangles.size();++i)if(m_triangles[i].valid()&&!m_triangles[i].is_split()&&m_triangles[i].is_selected_by_seed_fill()){
            ++total;if(selected.size()<actual_origin_region_limit)selected.push_back(uint32_t(i));}
        TriangleSelector::seed_fill_unselect_all_triangles();return selected;
    }
};
GpuPaintStrokeBrushSample actual_origin_source_seed(const TriangleMesh& mesh,uint32_t facet){
    const auto& triangle=mesh.its.indices.at(facet);const Vec3d a=mesh.its.vertices[triangle[0]].cast<double>();
    const Vec3d b=mesh.its.vertices[triangle[1]].cast<double>(),c=mesh.its.vertices[triangle[2]].cast<double>();
    GpuPaintStrokeBrushSample seed;seed.p0=seed.p1=((a+b+c)/3.).cast<float>();
    seed.facet_hint=seed.seed_cell_id=int(facet);seed.state_value=3u;seed.radius=4.f;
    seed.cursor_type=TriangleSelector::SPHERE;seed.mode=GpuPaintStrokeBrushMode::Sphere;
    seed.dir=(b-a).cross(c-a).normalized().cast<float>();
    const auto bary=fill_reference_source_barycentric(mesh,seed);
    require(bary.allFinite()&&bary.minCoeff()>.05&&bary.maxCoeff()<.9,
        "full STL deterministic source seed remains strictly inside its original source triangle after float rounding");
    seed.hit_barycentric=bary.cast<float>();return seed;
}
struct ActualOriginInput {
    TriangleMesh mesh;
    TriangleSelector::TriangleSplittingData painted;
    std::vector<GpuPaintStrokeBrushSample> seeds;
    std::vector<std::vector<uint32_t>> components;
    uint64_t mesh_hash=0u;
    size_t probes=0u;
    void load(const char* asset,FillMetrics& metrics){
        const auto started=std::chrono::steady_clock::now();
        require(std::filesystem::is_regular_file(std::filesystem::u8path(asset)),"actual original STL path is required");
        const uint64_t bytes=std::filesystem::file_size(std::filesystem::u8path(asset));
        require(mesh.ReadSTLFile(asset,true)&&mesh.facets_count()==8'461'756u,
            "production repair-enabled STL reader must retain the complete 8461756-facet model");
        require(gpu_paint_hierarchy_compatibility_mesh_hash(mesh,mesh_hash),"actual repaired STL complete geometry digest");
        metrics.sample_host("actual_original_stl_loaded_and_hashed",surface_paint_host_memory().stats().used_bytes);
        std::cout<<"ActualImportedOriginAsset path="<<asset<<" bytes="<<bytes<<" source_facets="<<mesh.facets_count()
            <<" source_vertices="<<mesh.its.vertices.size()<<" mesh_hash="<<mesh_hash
            <<" repair_enabled=1 simplification=0 declared_original_mouse_trajectory=0 fixture_reference_node_bound="
            <<actual_origin_reference_node_limit<<" elapsed_ms="
            <<std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count()<<'\n';
        ActualOriginProbe oracle(mesh,{{0.f,1.f,0.f,1.f},{0.f,1.f,0.f,1.f},{1.f,1.f,0.f,1.f},
            {1.f,0.f,0.f,1.f},{0.f,0.f,1.f,1.f}});
        for(size_t i=0u;i<actual_origin_probe_limit&&seeds.size()<3u;++i){
            ++probes;const uint32_t facet=uint32_t((uint64_t(i)*mesh.facets_count()+mesh.facets_count()/2u)/actual_origin_probe_limit);
            const auto& f=mesh.its.indices.at(facet);const Vec3d a=mesh.its.vertices[f[0]].cast<double>(),
                b=mesh.its.vertices[f[1]].cast<double>(),c=mesh.its.vertices[f[2]].cast<double>();
            const double gram_scale=(b-a).squaredNorm()*(c-a).squaredNorm();
            const double gram=gram_scale-std::pow((b-a).dot(c-a),2.);
            if(!std::isfinite(gram)||gram<=std::max(1.e-18,gram_scale*1.e-4)){std::cout<<"ActualImportedOriginProbe index="<<i<<" facet="<<facet<<" degenerate=1 accepted=0\n";continue;}
            GpuPaintStrokeBrushSample seed;
            try{seed=actual_origin_source_seed(mesh,facet);}catch(const std::runtime_error&){
                std::cout<<"ActualImportedOriginProbe index="<<i<<" facet="<<facet<<" barycentric_condition_rejected=1 accepted=0\n";continue;}
            const auto probe_started=std::chrono::steady_clock::now();size_t count=0u;auto region=oracle.component(seed,count);
            bool disjoint=count!=0u&&count<=actual_origin_region_limit;
            for(const auto& previous:components)if(disjoint){
                auto left=region.cbegin();auto right=previous.cbegin();while(left!=region.end()&&right!=previous.end()){
                    if(*left==*right){disjoint=false;break;}if(*left<*right)++left;else ++right;}}
            std::cout<<"ActualImportedOriginProbe index="<<i<<" facet="<<facet<<" actual_cpu_edge30_selected_roots="<<count
                <<" disjoint_from_previous="<<disjoint<<" fixture_selection_bound="<<actual_origin_region_limit
                <<" accepted="<<disjoint<<" elapsed_ms="
                <<std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-probe_started).count()<<'\n';
            if(disjoint){seeds.push_back(seed);components.push_back(std::move(region));}
        }
        require(seeds.size()==3u,"finite original-mesh candidate search must find three nonempty disjoint Edge30 components; no simplified fallback");
        oracle.cpu_apply({seeds.front()},{},30.f,2u);painted=oracle.serialize();
        require(!painted.triangles_to_split.empty(),"actual original CPU Edge30 predecessor must be painted before complete exact import");
        for(size_t i=0u;i<seeds.size();++i)std::cout<<"ActualImportedOriginSeed index="<<i<<" facet="<<seeds[i].facet_hint
            <<" x="<<seeds[i].p0.x()<<" y="<<seeds[i].p0.y()<<" z="<<seeds[i].p0.z()
            <<" bary_a="<<seeds[i].hit_barycentric.x()<<" bary_b="<<seeds[i].hit_barycentric.y()<<" bary_c="<<seeds[i].hit_barycentric.z()
            <<" original_cpu_component_roots="<<components[i].size()<<" source_geometry=original_repaired_stl\n";
        metrics.sample_host("actual_cpu_edge30_predecessor_and_source_seeds_frozen",surface_paint_host_memory().stats().used_bytes);
    }
};
void actual_imported_origin_history_case(GLuint work,GLuint publish,ActualOriginInput& input,FillMetrics& metrics){
    ImportedOriginGlFixture fixture(work,publish,metrics,std::move(input.mesh),&input.painted,actual_origin_reference_node_limit,true);
    require(fixture.request.key.mesh_hash==input.mesh_hash&&fixture.request.facet_count==8'461'756u&&
        fixture.gpu.options.scratch_budget_bytes==(256ull<<20u)&&fixture.source_geometry_bytes>0u&&fixture.full_budget>
            fixture.source_geometry_bytes,"full original mesh replay retains production precision, scratch quota and sampled residency budget");
    fixture.fill_sample(input.seeds.at(1u),3u,metrics);fixture.fill_sample(input.seeds.at(2u),4u,metrics);
    fixture.navigate(1u,metrics);fixture.navigate(0u,metrics);fixture.compare_render(0u,metrics);
    fixture.reenter(metrics);fixture.compare_render(0u,metrics);
    fixture.navigate(1u,metrics);fixture.navigate(2u,metrics);fixture.compare_render(2u,metrics);
    std::map<SurfacePaintCellKey,SurfacePaintHierarchyNodeSnapshot> final_nodes;
    for(const auto& node:fixture.values.back().nodes)final_nodes.emplace(node.key,node);
    size_t original_colored_nodes=0u;
    for(const auto& node:fixture.values.front().nodes)if(uint32_t(node.state)==2u){++original_colored_nodes;
        const auto it=final_nodes.find(node.key);require(it!=final_nodes.end()&&it->second==node,
            "remote original CPU painted predecessor must remain exactly intact through two disjoint native fills and UndoRedo");}
    require(original_colored_nodes>0u&&fixture.gpu.queue.pending.empty()&&!fixture.gpu.queue.failed&&
        fixture.gpu.owner->history_size()==2u&&fixture.gpu.owner->history_cursor()==2u&&fixture.warm_projection_original.expired(),
        "actual original STL history/reentry must retain all painting and native input after weak replacement recovery");
    std::cout<<"ActualImportedOriginResult mode=full_original_stl deterministic_cpu_painted_predecessor=1 original_mouse_trajectory_available=0"
        <<" actual_geometry_facets="<<fixture.request.facet_count<<" mesh_hash="<<input.mesh_hash<<" geometry_buffer_bytes="
        <<fixture.source_geometry_bytes<<" sampled_full_budget="<<fixture.full_budget<<" scratch_budget="<<fixture.gpu.options.scratch_budget_bytes
        <<" native_edge30_fills=2 exact_complete_cpu_oracle=1 original_remote_colored_nodes="<<original_colored_nodes
        <<" real_pipeline_prepared=1 typed_origin_baseline=1 weak_page_value_replacement=1 origin_close_reentry=1 undo2_redo2=1"
        <<" history=2 canonical_exact=1 independent_current_fbo=1 cpu_fallback=0 infinite_retry=0 actual_plater_wx=0\n";
    // Keep the single repaired STL allocation for the independent fresh-empty
    // replay. Its source geometry has not been changed by either paint chain.
    fixture.release_resources();input.mesh=std::move(fixture.gpu.mesh);
}
void actual_empty_origin_history_case(GLuint work,GLuint publish,ActualOriginInput& input,FillMetrics& metrics){
    const TriangleSelector::TriangleSplittingData empty;
    ImportedOriginGlFixture fixture(work,publish,metrics,std::move(input.mesh),&empty,
        actual_origin_reference_node_limit,true,true);
    const auto original=fixture.volume->mmu_segmentation_facets.get_data();
    const auto epoch=fixture.volume->mmu_segmentation_facets.timestamp();
    require(fixture.request.key.mesh_hash==input.mesh_hash&&fixture.request.facet_count==8'461'756u&&
        fixture.gpu.options.scratch_budget_bytes==(256ull<<20u)&&fixture.source_geometry_bytes>0u&&
        fixture.full_budget>fixture.source_geometry_bytes&&original.triangles_to_split.empty()&&original.bitstream.empty()&&
        fixture.values.front().nodes.empty()&&fixture.gpu.owner->history_size()==0u,
        "full original STL fresh-empty entry must earn the real native baseline with default precision and budgets");
    fixture.fill_sample(input.seeds.at(1u),3u,metrics);fixture.fill_sample(input.seeds.at(2u),4u,metrics);
    empty_origin_native_history_reseed_denied(fixture,"actual_empty_native_page_current");
    const auto terminal=fixture.values.back();std::set<uint32_t> expected_roots;
    std::map<uint32_t,uint32_t> expected_states;
    for(size_t index=1u;index<3u;++index)for(uint32_t facet:input.components.at(index)){
        require(expected_roots.insert(facet).second,"actual empty two native Edge30 regions remain disjoint");
        expected_states.emplace(facet,index==1u?3u:4u);
    }
    require(terminal.nodes.size()==expected_roots.size(),"full canonical empty-origin result must contain exactly the two selected uniform root regions");
    for(const auto& node:terminal.nodes){const auto found=expected_states.find(node.key.facet_id);
        require(node.key.level==0u&&found!=expected_states.end()&&uint32_t(node.state)==found->second,
            "actual empty native Fill cannot paint any unselected source facet or alter its requested color");}
    for(uint32_t remote_facet:input.components.front())require(expected_roots.count(remote_facet)==0u,
        "independently selected remote source region must remain all-default in the fresh-empty chain");
    fixture.navigate(1u,metrics);fixture.navigate(0u,metrics);
    empty_origin_native_history_reseed_denied(fixture,"actual_empty_origin_with_native_redo");
    require(fixture.volume->mmu_segmentation_facets.get_data()==original&&fixture.volume->mmu_segmentation_facets.timestamp()==epoch&&
        fixture.gpu.owner->history_size()==2u&&fixture.gpu.owner->history_cursor()==0u&&fixture.snapshot().nodes.empty(),
        "actual STL second native Undo restores the exact original empty Model and epoch while retaining both Redos");
    fixture.compare_render(0u,metrics);fixture.reenter(metrics);fixture.compare_render(0u,metrics);
    fixture.navigate(1u,metrics);fixture.navigate(2u,metrics);fixture.compare_render(2u,metrics);
    require(fixture.snapshot()==terminal&&fixture.gpu.owner->history_size()==2u&&fixture.gpu.owner->history_cursor()==2u&&
        fixture.gpu.queue.pending.empty()&&!fixture.gpu.queue.failed&&fixture.warm_projection_original.expired(),
        "actual empty STL Undo2/resource-close/reentry/Redo2 must preserve exact paint and usable native input");
    std::cout<<"ActualEmptyOriginHistoryResult mode=full_original_stl_fresh_empty actual_geometry_facets="<<fixture.request.facet_count
        <<" mesh_hash="<<input.mesh_hash<<" complete_geometry=1 stl_load_count=1 initial_empty_annotation=1"
        <<" actual_native_permission=1 actual_pipeline_bootstrap=1 manual_page_seed=0 topology_prepublication=0"
        <<" source_seed_a="<<input.seeds.at(1u).facet_hint<<" source_seed_b="<<input.seeds.at(2u).facet_hint
        <<" source_region_a_roots="<<input.components.at(1u).size()<<" source_region_b_roots="<<input.components.at(2u).size()
        <<" remote_default_region_roots="<<input.components.front().size()<<" source_geometry_bytes="<<fixture.source_geometry_bytes
        <<" sampled_full_budget="<<fixture.full_budget<<" scratch_budget="<<fixture.gpu.options.scratch_budget_bytes
        <<" sealed_native_edge30_fills=2 native_history=2 undo2_redo2=1 initial_payload_epoch_preserved=1"
        <<" complete_independent_cpu_oracle=1 normal_renderer_nonblank=1 independent_current_fbo=1 durable_reentry=1"
        <<" unselected_roots_default=1 cpu_fallback=0 actual_plater_wx=0 original_mouse_trajectory_available=0\n";
}
} // namespace
void test_actual_imported_origin_history_runtime(GLuint work,GLuint publish,const char* output,const char* resources,const char* asset){
    const std::filesystem::path path=output?output:"gpu_paint_actual_imported_origin_history_gl_metrics.json";
    HeightTriangleHiddenApp app(resources,path.parent_path()/"actual_imported_origin_history_isolated_app_data");
    GpuPaintTest::RegressionMetrics metrics("gpu_paint_actual_imported_origin_history_gl",
        "Full original repair-enabled STL geometry loaded once, deterministic bounded source-facet centroid search, then separate genuine CPU-painted and fresh-empty origins. Actual complete import and production empty-entry pipeline bootstrap -> two sealed native Edge30 GPU Page/Model publications -> actual pipeline Prepared/typed Registry annotation/private baseline/owner install -> Undo2/close durable reentry/Redo2, full independent CPU canonical snapshots and current FBO. Optional real asset test; not original user paint or mouse trajectory, no actual Plater wx/history serializer, unchanged production precision/scratch and sampled total budget. Fixture oracle cap16M; process/requestedGL bytes are not VRAM or click latency.");
    ActualOriginInput input;
    metrics.run("actual_original_stl_load_cpu_edge30_and_source_seed_selection",[&](auto& sample){input.load(asset,sample);});
    if(metrics.passed())metrics.run("actual_original_stl_native_fill_origin_undo_close_reentry",[&](auto& sample){actual_imported_origin_history_case(work,publish,input,sample);});
    if(metrics.passed())metrics.run("actual_original_stl_fresh_empty_native_entry_fill_undo2_reentry",[&](auto& sample){actual_empty_origin_history_case(work,publish,input,sample);});
    metrics.write(path);require(metrics.passed(),"actual imported origin history regression failed; see distinct optional asset metrics");
}
#endif
