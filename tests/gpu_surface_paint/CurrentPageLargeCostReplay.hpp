#pragma once
// Included after ActualLargeBrushReplay.hpp; never materializes a full snapshot.
namespace {
using LargeCostClock=std::chrono::steady_clock;
thread_local uint32_t large_cost_selection_queries=0u;
double large_cost_ms(LargeCostClock::time_point began)
{ return std::chrono::duration<double,std::milli>(LargeCostClock::now()-began).count(); }
nlohmann::json large_cost_counters(const sparse_page::PageSource::Costs& costs)
{
    nlohmann::json result;
#define LARGE_COST_FIELD(name) result[#name]=costs.name
    LARGE_COST_FIELD(check_calls); LARGE_COST_FIELD(check_ns);
    LARGE_COST_FIELD(authority_calls); LARGE_COST_FIELD(authority_ns);
    LARGE_COST_FIELD(memory_calls); LARGE_COST_FIELD(memory_ns);
    LARGE_COST_FIELD(page_calls); LARGE_COST_FIELD(page_ns);
    LARGE_COST_FIELD(root_calls); LARGE_COST_FIELD(root_ns);
    LARGE_COST_FIELD(node_calls); LARGE_COST_FIELD(node_ns);
    LARGE_COST_FIELD(neighbor_calls); LARGE_COST_FIELD(neighbor_ns);
#undef LARGE_COST_FIELD
    return result;
}
template<class Records> void large_cost_export(const std::filesystem::path& path,const Records& records)
{
    std::ofstream stream(path,std::ios::binary|std::ios::trunc);
    for (const auto& record:records)
        stream.write(reinterpret_cast<const char*>(record.data()),std::streamsize(sizeof(record)));
    stream.flush(); require(bool(stream),"write complete large Page selection records");
}
nlohmann::json large_cost_query(const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner,
    ActualLargeInput& input,const char* name,sparse_page::Key seed,uint32_t material,
    const std::filesystem::path& output,const std::set<uint32_t>& affected_roots,bool profile,bool find_seed,
    uint32_t cache_blocks=8u,uint32_t validation_batch=1u,bool children_memo=false,uint32_t encoding_pages=0u)
{
    const uint32_t query_ordinal=large_cost_selection_queries++;
    const auto before=owner->current_page_baseline();
    const auto history=owner->history_cursor();
    sparse_page::PageSource::Costs costs;
    sparse_page::Selection result;
    nlohmann::json row={{"name",name},{"complete",false},{"source_provenance",uint32_t(before.receipt->provenance())},
        {"member_count",0},{"boundary_count",0},{"page_reads",0},{"registered_groups",0},{"cursor_cache_peak_bytes",0},
        {"cache_blocks_requested",cache_blocks},{"cache_blocks_selected",cache_blocks},
        {"validation_batch",validation_batch},{"profile_enabled",profile},{"authority_checks",0},
        {"children_memo_enabled",children_memo},
        {"children_memo_capacity",children_memo?sparse_page::PageSource::memo_capacity_entries:0u},
        {"children_memo_bytes",0},{"children_memo_hits",0},{"children_memo_entries",0},
        {"cursor_cache_hits",0},{"cursor_cache_misses",0},{"cursor_cache_evictions",0},
        {"cursor_cold_blocks",0},{"cursor_cold_read_bytes",0},{"cursor_encoded_blocks",0},{"cursor_materialized_pages",0},
        {"cursor_cache_allocated_blocks",0},{"cursor_cache_admission_fallbacks",0},{"cursor_cache_failed_blocks",0},
        {"cursor_cache_memory_denied_blocks",0},{"cursor_cache_allocation_failed_blocks",0},
        {"cursor_encode_us",0},{"cursor_cold_read_us",0}};
    row["selection_query_ordinal"]=query_ordinal;
    row["encoding_pages"]=encoding_pages;row["fallback_cache_blocks"]=encoding_pages && encoding_pages!=4096u?8u:cache_blocks;
    row["canonical_available"]=false;row["origin_index_prepared"]=false;
    row["source_content_peak_bytes"]=0;row["configured_source_content_bytes"]=0;
    const auto copy_granular=[&](const sparse_page::GranularPageReader::Stats& stats){
#define GRANULAR_FIELD(name) row["granular_" #name]=stats.name
        GRANULAR_FIELD(canonical_requests);GRANULAR_FIELD(fallback_requests);GRANULAR_FIELD(successful_fills);
        GRANULAR_FIELD(span_hits);GRANULAR_FIELD(span_misses);GRANULAR_FIELD(span_refills);GRANULAR_FIELD(span_evictions);
        GRANULAR_FIELD(generated_pages);GRANULAR_FIELD(unique_generated_pages);GRANULAR_FIELD(unique_requested_pages);
        GRANULAR_FIELD(unique_spans);GRANULAR_FIELD(unique_blocks);GRANULAR_FIELD(original_block_revisits);
        GRANULAR_FIELD(cache_peak_bytes);GRANULAR_FIELD(encoding_ns);GRANULAR_FIELD(lookup_ns);GRANULAR_FIELD(failures);
        GRANULAR_FIELD(diagnostic_bytes);GRANULAR_FIELD(diagnostic_peak_bytes);
#undef GRANULAR_FIELD
    };
    copy_granular({});
    const auto began=LargeCostClock::now();
    {
        SurfacePaintHostMemoryScope scope(sparse_page::PageSource::host_limit_bytes);
        std::unique_ptr<sparse_page::PageSource> source;
        try {
            source=std::make_unique<sparse_page::PageSource>(*owner,input.topology,nullptr,nullptr,profile?&costs:nullptr,cache_blocks,validation_batch,children_memo,encoding_pages);
            if (find_seed) seed=sparse_first_seed(*source,material,seed[0]);
            result=sparse_page::select(*source,seed,material);
            source->check();
            require(owner->current_page_baseline().receipt==before.receipt && owner->history_cursor()==history,
                "large Page query changed authority/history");
            require(!result.members.empty(),"large Page query must select a nonempty region");
            if (find_seed) for (const auto& member:result.members)
                require(affected_roots.count(member[0])!=0,"new material escaped the changed wire roots");
            row["complete"]=true;
        } catch(const std::exception& error) {
            row["error"]=error.what();
        }
        row["cpu_selection_ms"]=large_cost_ms(began);
        if (source) {
            const auto& stats=source->stats();
            row["canonical_available"]=source->canonical_available();
            row["fallback_cache_blocks"]=source->fallback_cache_blocks();
            row["source_content_peak_bytes"]=source->source_content_peak_bytes();
            row["configured_source_content_bytes"]=source->configured_source_content_bytes();
            copy_granular(source->granular_stats());
            row["page_reads"]=source->page_reads();row["registered_groups"]=source->group_count();
            row["cursor_cache_peak_bytes"]=stats.cache_peak_bytes;
            row["cursor_cache_hits"]=stats.cached_pages;row["cursor_cache_misses"]=stats.cache_misses;
            row["cursor_cold_blocks"]=stats.cold_blocks;row["cursor_cold_read_bytes"]=stats.cold_read_bytes;
            row["cursor_encoded_blocks"]=stats.encoded_blocks;row["cursor_materialized_pages"]=stats.materialized_pages;
            row["cursor_cache_evictions"]=stats.cache_evictions;
            row["cache_blocks_selected"]=source->cache_blocks();row["authority_checks"]=source->authority_checks();
            row["children_memo_bytes"]=source->children_memo_bytes();
            row["children_memo_hits"]=source->children_memo_hits();row["children_memo_entries"]=source->children_memo_entries();
            row["cursor_cache_allocated_blocks"]=stats.cache_allocated_blocks;
            row["cursor_cache_admission_fallbacks"]=stats.cache_admission_fallbacks;
            row["cursor_cache_failed_blocks"]=stats.failed_blocks;
            row["cursor_cache_memory_denied_blocks"]=stats.memory_denied_blocks;
            row["cursor_cache_allocation_failed_blocks"]=stats.allocation_failed_blocks;
            row["cursor_encode_us"]=stats.encode_us;row["cursor_cold_read_us"]=stats.cold_read_us;
        }
        source.reset();
        row["host_peak_bytes"]=scope.peak_bytes;
        require(scope.valid,"large Page candidate Host ownership invalid");
        scope.close(); // selected result outlives private accounting; owner remains alive.
    }
    row["seed"]=seed;row["material"]=material;
    row["cpu_selection_timing_scope"]="PageSource construction, optional seed resolution, select and final source validation; excludes source teardown, record export and oracle comparison";
    row["costs"]=profile?large_cost_counters(costs):nlohmann::json(nullptr);
    row["costs_relationship"]="root/node/neighbor include check; check includes authority and memory; page includes read_page and granular checkpoint checks; granular encoding includes lookup; inclusive costs overlap";
    if (row["complete"].get<bool>()) {
        row["member_count"]=result.members.size();row["boundary_count"]=result.boundaries.size();
        row["summary_count"]=result.summary_count;row["operation_count"]=result.operation_count;
        row["contact_count"]=result.contact_count;
        if (!find_seed) {
            const auto members=output/(std::string("large-")+name+"-members.bin");
            const auto boundaries=output/(std::string("large-")+name+"-boundary.bin");
            large_cost_export(members,result.members);large_cost_export(boundaries,result.boundaries);
            row["members_path"]=members.string();row["boundary_path"]=boundaries.string();
        } else row["limited_new_stroke_evidence"]="nonempty exact material5 component confined to changed roots; no independent new-stroke oracle";
    }
    std::cout<<"LargePageQuery "<<row.dump()<<std::endl;
    return row;
}
void current_page_large_cost_replay(GLuint work,GLuint publish,const nlohmann::json& config,nlohmann::json& evidence)
{
    large_cost_selection_queries=0u;
    const std::filesystem::path output=config.at("output").get<std::string>();
    const auto setup_began=LargeCostClock::now();
    std::set<uint32_t> golden_roots;
    {
        std::ifstream stream(config.at("reference_members").get<std::string>());
        std::string line;size_t records=0;
        while (std::getline(stream,line)) {
            const auto record=nlohmann::json::parse(line).get<sparse_page::Key>();
            require(record[0]<actual_large_facets,"golden root range");
            golden_roots.insert(record[0]);++records;
        }
        require(stream.eof() && records==137147u && golden_roots.size()==53858u,"complete frozen original root oracle");
    }
    ActualLargeInput input;GpuPaintTest::CaseMetrics metrics;
    const std::string project=config.at("project").get<std::string>();
    input.prepare(work,publish,project.c_str(),metrics,false,true,true);
    require(input.origin_snapshot.nodes.empty() && input.imported.store.identity().explicit_node_count==99472248u,
        "large cost preparation must not create full-node snapshot");
    const auto& states=input.volume->mmu_segmentation_facets.get_data().used_states;
    require(states.size()>5u && !states[5],"diagnostic material5 must be unused in exact imported paint");
    evidence.update({{"import_ms",input.import_ms},{"geometry_upload_ms",input.geometry_upload_ms},
        {"initial_page_stage_ms",input.page_stage_ms},{"canonical_nodes",input.imported.store.identity().explicit_node_count},
        {"annotation_token",15439889346104766820ull},{"facets",actual_large_facets},{"vertices",actual_large_vertices},
        {"full_snapshot_prepared",false},{"material5_previously_unused",true},{"golden_selected_roots",golden_roots.size()}});
    auto began=LargeCostClock::now();
    PaintTopologyBuildReport topology_report;
    require(surface_paint_build_facet_topology(input.volume->mesh().its,input.topology,topology_report)==
        PaintTopologyBuildResult::Success,"large cost production topology");
    evidence["topology_ms"]=large_cost_ms(began);
    require(large_cost_ms(began)<180000.,"large topology bounded phase");
    began=LargeCostClock::now();
    GpuPaintPersistentHierarchySegmentBuildReport geometry_report;
    require(gpu_paint_prepare_persistent_hierarchy_segment_geometry(input.volume->mesh(),input.topology,
        make_surface_paint_transform_metric(input.transform),input.geometry,geometry_report)==
        GpuPaintPersistentHierarchySegmentBuildStatus::Success,"large cost production segment geometry");
    evidence["segment_geometry_ms"]=large_cost_ms(began);
    require(large_cost_ms(began)<180000.,"large segment geometry bounded phase");
    auto owner=input.make_replay_owner();
    began=LargeCostClock::now();
    auto source=input.stage(work,publish,owner);
    evidence["owned_page_stage_ms"]=large_cost_ms(began);
    const auto before=owner->current_page_baseline();
    std::set<uint32_t> affected_roots;
    uint32_t selected_root=UINT32_MAX;
    began=LargeCostClock::now();
    for (uint32_t root=0;root<128u;++root) {
        require(large_cost_ms(began)<30000.,"large bounded stroke producer deadline");
        if (golden_roots.count(root)) continue;
        const auto& f=input.volume->mesh().its.indices[root];
        const auto& vertices=input.volume->mesh().its.vertices;
        const Vec3f normal=(vertices[f[1]]-vertices[f[0]]).cross(vertices[f[2]]-vertices[f[0]]);
        if (normal.squaredNorm()<=1e-16f) continue;
        GpuPaintStrokeBrushSample point;
        point.mode=GpuPaintStrokeBrushMode::Sphere;point.cursor_type=TriangleSelector::SPHERE;
        point.radius=.5f;point.state_value=5u;point.p0=point.p1=actual_facet_centroid(input.volume->mesh(),root);
        point.dir=-normal.normalized();point.facet_hint=point.seed_cell_id=int(root);
        require(gpu_paint_compute_facet_barycentric(input.volume->mesh(),root,point.p0,point.hit_barycentric),
            "bounded diagnostic stroke valid source hit");
        input.samples={point};input.build_wire(work,publish,5u,metrics,false,source);
        if (input.wire.roots.size()>10000u || input.wire.segments.size()>4096u) continue;
        bool disjoint=true;
        for (const auto& wire_root:input.wire.roots)
            if (golden_roots.count(wire_root.facet_id)) { disjoint=false;break; }
        if (!disjoint) continue;
        for (const auto& wire_root:input.wire.roots) affected_roots.insert(wire_root.facet_id);
        selected_root=root;break;
    }
    require(selected_root!=UINT32_MAX && !affected_roots.empty(),"no bounded stroke disjoint from ALL original selected roots");
    evidence.update({{"stroke_build_ms",large_cost_ms(began)},{"wire_roots_disjoint",true},
        {"stroke_source_root",selected_root},{"wire_roots",input.wire.roots.size()},
        {"affected_unique_roots",affected_roots.size()},{"stroke_radius",.5},{"stroke_material",5}});
    auto options=gpu_paint_persistent_hierarchy_working_options_for_source(actual_large_facets,false,input.full_budget,true,true);
    require(options.scratch_budget_bytes==(256ull<<20u),"large cost retains production scratch ceiling");
    ActualLargeRuntimeOwner runtime_owner;auto& runtime=runtime_owner.runtime;
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    began=LargeCostClock::now();
    const auto deadline=began+std::chrono::seconds(180);
    Status status;
    do {
        require(LargeCostClock::now()<deadline,"large cost real geometry-charged Page begin deadline");
        status=gpu_paint_persistent_hierarchy_working_begin_from_paged_store(runtime,source,
            before.semantic_identity,before.compatibility_identity,before.compatibility_identity_available,
            before.revision.mesh_revision,before.revision.domain_revision,before.revision.commit_revision,
            7001u,options,work,report,input.mesh_bytes);
        if (status==Status::Pending) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while(status==Status::Pending);
    require(status==Status::Success,"large bounded stroke Page begin");
    options.total_residency_budget_bytes=input.full_budget-input.mesh_bytes;
    const auto drain_began=LargeCostClock::now();
    // Terminal sealing requires a complete WORK prefix; checkpointing an empty
    // READY immediately after begin is correctly rejected as SourceNotReady.
    for (;;) {
        require(LargeCostClock::now()<deadline,"large bounded WORK drain deadline");
        check_status(gpu_paint_persistent_hierarchy_working_poll(runtime,report),"large bounded WORK poll");
        require(owner->current_page_baseline().receipt==before.receipt && owner->history_size()==0u,
            "large private WORK must retain original authority/history");
        if (runtime.ready.publication_verified && !runtime.ready.continuation_pending &&
            !runtime.candidate.dispatch_pending && runtime.ready.update_serial==1u &&
            runtime.ready.applied_segment_count==input.wire.segments.size()) break;
        if (!runtime.candidate.dispatch_pending)
            check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime,input.wire,work,1u,options,report),
                "large bounded WORK dispatch");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    require(runtime.ready.applied_segment_count>0u,
        "large terminal seal requires nonempty completed WORK prefix");
    evidence.update({{"work_drain_ms",large_cost_ms(drain_began)},{"work_prefix_drained",true},
        {"wire_segments",input.wire.segments.size()},{"work_applied_segments",runtime.ready.applied_segment_count},
        {"work_update_serial",runtime.ready.update_serial}});
    // Shared helper archives terminal COW and seals the private receipt AFTER WORK.
    const auto receipt=seal_page_result(runtime,input.wire,work,options,owner,
        GpuPaintCanonicalPageAuthorityOperation::Brush,1u,deadline);
    require(receipt && receipt->provenance()==GpuPaintCanonicalPageReceiptProvenance::TerminalWorkingCandidate &&
        receipt->page_semantic_identity()!=before.semantic_identity &&
        owner->current_page_baseline().receipt==before.receipt,"real changed terminal Page before publication");
    publish_page_result(owner,receipt);
    require(owner->history_size()==1u && owner->history_cursor()==1u &&
        owner->current_page_baseline().receipt==receipt,"one genuine committed stroke transaction");
    input.check_annotation();
    evidence.update({{"stroke_seal_publish_ms",large_cost_ms(began)},{"history_transactions",1},
        {"source_provenance",uint32_t(receipt->provenance())},{"semantic_identity_changed",true},
        {"original_annotation_retained",true},{"setup_total_ms",large_cost_ms(setup_began)},
        {"commit_revision",receipt->revision().commit_revision}});
    auto& queries=evidence["queries"]=nlohmann::json::array();
    if(config.value("single_page_first_request",false)) {
        require(!config.value("encoding_granularity_experiments",false) &&
            !config.value("memoized_page_experiments",false) && !config.value("cache_check_experiments",false),
            "first-request mode must be exclusive");
        evidence["prior_selection_queries"]=large_cost_selection_queries;
        evidence["query_execution_order"]=nlohmann::json::array({"page1"});
        queries.push_back(large_cost_query(owner,input,"page1",{1141818,0,0,0},4u,output,affected_roots,false,false,32u,256u,true,1u));
        require(large_cost_selection_queries==1u && evidence["prior_selection_queries"]==0u,
            "single-page selection was not the first and only query");
    } else if(config.value("encoding_granularity_experiments",false)) {
        queries.push_back(large_cost_query(owner,input,"baseline",{1141818,0,0,0},4u,output,affected_roots,false,false,32u,256u,true,4096u));
        queries.push_back(large_cost_query(owner,input,"span64",{1141818,0,0,0},4u,output,affected_roots,false,false,32u,256u,true,64u));
        queries.push_back(large_cost_query(owner,input,"page1",{1141818,0,0,0},4u,output,affected_roots,false,false,32u,256u,true,1u));
        queries.push_back(large_cost_query(owner,input,"profiled",{1141818,0,0,0},4u,output,affected_roots,true,false,32u,256u,true,1u));
        queries.push_back(large_cost_query(owner,input,"new_stroke",{selected_root,0,0,0},5u,output,affected_roots,false,true,32u,256u,true,1u));
    } else if(config.value("memoized_page_experiments",false)) {
        queries.push_back(large_cost_query(owner,input,"baseline",{1141818,0,0,0},4u,output,affected_roots,false,false,32u,1u,false));
        queries.push_back(large_cost_query(owner,input,"memo32",{1141818,0,0,0},4u,output,affected_roots,false,false,32u,1u,true));
        queries.push_back(large_cost_query(owner,input,"batch_memo32",{1141818,0,0,0},4u,output,affected_roots,false,false,32u,256u,true));
        queries.push_back(large_cost_query(owner,input,"profiled",{1141818,0,0,0},4u,output,affected_roots,true,false,32u,256u,true));
        queries.push_back(large_cost_query(owner,input,"new_stroke",{selected_root,0,0,0},5u,output,affected_roots,false,true,32u,256u,true));
    } else if(config.value("cache_check_experiments",false)) {
        queries.push_back(large_cost_query(owner,input,"baseline",{1141818,0,0,0},4u,output,affected_roots,false,false,8u,1u));
        queries.push_back(large_cost_query(owner,input,"cache32",{1141818,0,0,0},4u,output,affected_roots,false,false,32u,1u));
        queries.push_back(large_cost_query(owner,input,"cache48",{1141818,0,0,0},4u,output,affected_roots,false,false,48u,1u));
        queries.push_back(large_cost_query(owner,input,"batch48",{1141818,0,0,0},4u,output,affected_roots,false,false,48u,256u));
        queries.push_back(large_cost_query(owner,input,"profiled",{1141818,0,0,0},4u,output,affected_roots,true,false,48u,256u));
        queries.push_back(large_cost_query(owner,input,"new_stroke",{selected_root,0,0,0},5u,output,affected_roots,false,true,48u,256u));
    } else {
        queries.push_back(large_cost_query(owner,input,"baseline",{1141818,0,0,0},4u,output,affected_roots,false,false));
        queries.push_back(large_cost_query(owner,input,"profiled",{1141818,0,0,0},4u,output,affected_roots,true,false));
        queries.push_back(large_cost_query(owner,input,"new_stroke",{selected_root,0,0,0},5u,output,affected_roots,false,true));
    }
    bool complete=true;for (const auto& query:queries) complete=complete && query.at("complete").get<bool>();
    evidence["status"]=complete?"recorded_complete":"recorded_incomplete";
    input.check_annotation();
}
}
void test_current_page_large_cost_runtime(GLuint work,GLuint publish,const char* config_path)
{
    std::ifstream config_stream(config_path);nlohmann::json config;config_stream>>config;
    require(bool(config_stream),"read current Page large cost config");
    nlohmann::json evidence={{"schema",config.value("single_page_first_request",false)?"gpu_fill_current_page_first_request_v1":
        config.value("encoding_granularity_experiments",false)?"gpu_fill_current_page_granularity_v1":
        config.value("memoized_page_experiments",false)?"gpu_fill_current_page_memo_v1":
        config.value("cache_check_experiments",false)?"gpu_fill_current_page_experiments_v1":"gpu_fill_current_page_large_cost_v1"},{"status","failed"},
        {"endpoint","cpu_exact_selection"},{"acceptance_complete",false},{"gui_tested",false},
        {"gpu_outline_tested",false},{"performance_qualified",false}};
    std::exception_ptr failure;
    try { current_page_large_cost_replay(work,publish,config,evidence); }
    catch(const std::exception& error) {evidence["status"]="failed";evidence["error"]=error.what();failure=std::current_exception();}
    const auto path=std::filesystem::path(config.at("output").get<std::string>())/"metrics.json";
    std::ofstream stream(path,std::ios::binary);stream<<evidence.dump(2)<<'\n';stream.flush();
    require(bool(stream),"write current Page large cost evidence");
    if (failure) std::rethrow_exception(failure);
}
