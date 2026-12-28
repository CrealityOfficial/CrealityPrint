#pragma once
// CPU-only entry; included after CurrentPageLargeCostReplay.hpp for common helpers.
#include "page_hover/hierarchy/CpuPageLargeOracle.hpp"
#include "page_hover/hierarchy/CpuPagePredicate.hpp"
#include "page_hover/hierarchy/CpuPageQueryCosts.hpp"
#include "page_hover/hierarchy/CpuPageSeed.hpp"
#include "page_hover/hierarchy/CpuPageRegionGraph.hpp"
#include "page_hover/hierarchy/CpuPageRegionGraphReplay.hpp"
namespace original_page_predicate_cost {
namespace cpu=Slic3r::GUI::PageHoverTest::cpu_sparse;
namespace reference=Slic3r::GUI::PageHoverTest::large_oracle;
using Clock=std::chrono::steady_clock;
using Json=nlohmann::json;
inline double ms(Clock::time_point t){return std::chrono::duration<double,std::milli>(Clock::now()-t).count();}
struct Input {
    Model model;ActualLargeImportExtras extras;ModelVolume* volume=nullptr;GpuPaintSparseHierarchyStoreOwner imported;
    std::shared_ptr<SurfacePaintFacetTopology> topology=std::make_shared<SurfacePaintFacetTopology>();
    std::shared_ptr<GpuPaintCanonicalStoreOwner> owner=std::make_shared<GpuPaintCanonicalStoreOwner>();
    GpuPaintCanonicalPageBaseline baseline;GpuPaintCanonicalPageHistorySnapshot history;
    std::atomic<bool> cancelled{false};uint64_t annotation_hash=0,annotation_timestamp=0;Json setup;
    void check()const {
        require(!cancelled.load(std::memory_order_relaxed),"original CPU session cancelled");
        require(owner->current_page_baseline().receipt==baseline.receipt&&owner->page_history_snapshot_is_current(history),"original CPU source/history changed");
        require(volume&&volume->mmu_segmentation_facets.timestamp()==annotation_timestamp,"original CPU annotation timestamp changed");
    }
    Json identity()const {const auto& s=baseline.semantic_identity;return {{"mesh_revision",baseline.revision.mesh_revision},
        {"domain_revision",baseline.revision.domain_revision},{"commit_revision",baseline.revision.commit_revision},
        {"history_cursor",history.cursor()},{"annotation_token",15439889346104766820ull},
        {"page_visible_hash",s.visible_hash},{"page_structure_hash",s.structure_hash},{"page_logical_nodes",s.logical_node_count}};}
    void prepare(const std::string& path) {
        const auto all=Clock::now();auto began=all;DynamicPrintConfig config;
        ConfigSubstitutionContext substitutions(ForwardCompatibilitySubstitutionRule::EnableSilent);bool bbl=false;Semver version;
        require(load_bbs_3mf(path.c_str(),&config,&substitutions,&model,&extras.plates,&extras.presets,&bbl,&version,nullptr,
            LoadStrategy::LoadModel|LoadStrategy::Silence),"original CPU production 3MF load failed");
        for(auto* object:model.objects)for(auto* v:object->volumes)if(v->is_model_part()&&v->mesh().facets_count()==8461756u){require(!volume,"ambiguous original CPU volume");volume=v;}
        require(volume&&volume->mesh().its.vertices.size()==4244886u&&volume->is_mm_painted(),"original CPU mesh/paint inventory differs");
        setup["project_load_ms"]=ms(began);began=Clock::now();const auto& annotation=volume->mmu_segmentation_facets;
        annotation_timestamp=annotation.timestamp();annotation_hash=actual_annotation_hash(annotation.get_data());uint64_t token=0;
        require(gpu_paint_authority_annotation_token(annotation.get_data(),token)&&token==15439889346104766820ull,"original CPU annotation token differs");
        GpuPaintAuthorityReloadImportRequest request;request.volume_id=uint64_t(volume->id().id);request.facet_count=8461756u;
        request.new_epoch_revision={1u,1u,1u,0u};request.structural_node_budget=gpu_paint_sparse_hierarchy_node_budget();
        request.max_output_bytes=2959468048ull;request.decode_output_hard_limit_bytes=request.max_output_bytes;request.cancel=&cancelled;request.refresh_host_budget=true;
        GpuPaintAuthorityReloadImportReport report;const auto status=gpu_paint_import_authority_store_from_annotation(annotation.get_data(),request,imported,report);
        require(status==GpuPaintAuthorityReloadImportStatus::Imported&&imported.store.identity().explicit_node_count==99472248u,"original CPU complete production import failed");
        setup["authority_import_ms"]=ms(began);setup["import_private_peak_bytes"]=report.private_peak_bytes;setup["import_hard_limit_bytes"]=request.max_output_bytes;began=Clock::now();
        const auto verified=imported.store.snapshot_receipt();const auto archive=CanonicalPageSource::create(verified,8461756u,1u,&cancelled);
        auto receipt=std::make_shared<GpuPaintCanonicalPageReceipt>();
        require(archive&&GpuPaintCanonicalPageReceipt::prepare_store_projection(archive,verified,imported.store.revision(),verified.identity(),8461756u,SurfacePaintState::Unpainted,*receipt),"original CPU Page preparation failed");
        GpuPaintCanonicalStoreShadowReport seeded;
        require(owner->seed_store_projection(receipt,imported.store.revision(),verified.identity(),verified.hierarchy_shared(),8u,seeded)==GpuPaintCanonicalStoreShadowStatus::Seeded,"original CPU Page owner failed");
        baseline=owner->current_page_baseline();require(baseline.valid()&&uint32_t(baseline.receipt->provenance())==1,"original CPU source provenance differs");
        require(owner->capture_page_history_snapshot(owner->current(),history)==GpuPaintCanonicalStoreShadowStatus::HistoryPrepared,"original CPU history capture failed");
        setup["page_owner_prepare_ms"]=ms(began);began=Clock::now();PaintTopologyBuildReport topology_report;
        require(surface_paint_build_facet_topology(volume->mesh().its,*topology,topology_report)==PaintTopologyBuildResult::Success,"original CPU topology failed");
        setup["topology_prepare_ms"]=ms(began);setup["total_ms"]=ms(all);setup["excluded_from_query_timing"]=true;setup["gpu_resources_prepared"]=false;check();
    }
};
struct Query {std::string name;float angle=-1;uint32_t root=1046698u;bool profile=false,clip=false;std::array<float,4> plane{};bool reuse=false;};
inline std::vector<Query> matrix(const std::string& phase,const std::string& order="baseline_first") {
    require(phase=="profile_first"||phase=="full"||phase=="reuse","original CPU unknown phase");
    require(order=="baseline_first"||order=="reuse_first","original CPU unknown candidate order");
    require(phase=="reuse"||order=="baseline_first","non-reuse phase cannot reverse candidate order");
    if(phase=="reuse") {
        const auto group=[](const std::string& prefix,bool reuse){
            std::vector<Query> result={{prefix+(reuse?"angle30_firstbuild":"angle30_first"),30},{prefix+"angle30_repeat",30}};
            for(const int angle:{31,32,45,60})result.push_back({prefix+"angle"+std::to_string(angle),float(angle)});
            result.push_back({prefix+"clip37",90,1654141,false,true,{.5f,-.5f,.7071067690849304f,-67.19061279296875f}});
            result.push_back({prefix+"clip38",90,1654141,false,true,{.5f,-.5f,.7071067690849304f,-62.02210235595703f}});
            result.push_back({prefix+"angle30_seed1654141",30,1654141});result.push_back({prefix+"same_color",-1});
            for(auto& q:result)q.reuse=reuse;return result;
        };
        auto baseline=group("A_",false),reused=group("C_",true);
        baseline.push_back({"B_angle30_profiled",30,1046698,true});
        Query profiled{"D_angle30_profiled",30,1046698,true};profiled.reuse=true;reused.push_back(profiled);
        std::vector<Query> result;
        const auto append=[&](const auto& values){result.insert(result.end(),values.begin(),values.end());};
        if(order=="baseline_first"){append(baseline);append(reused);}else{append(reused);append(baseline);}return result;
    }
    std::vector<Query> rows={{"same_color",-1,1046698,false},{"angle30_plain",30,1046698,false},{"angle30_profiled",30,1046698,true},{"angle30_repeat",30,1046698,false}};
    if(phase=="full"){
        for(const int angle:{31,32,45,60})rows.push_back({"angle"+std::to_string(angle),float(angle),1046698,false});
        rows.push_back({"clip37",90,1654141,false,true,{.5f,-.5f,.7071067690849304f,-67.19061279296875f}});
        rows.push_back({"clip38",90,1654141,false,true,{.5f,-.5f,.7071067690849304f,-62.02210235595703f}});
    }return rows;
}
struct ControlCharge {static constexpr uint64_t bytes=131072u;
    ControlCharge(){surface_paint_host_memory().acquire(bytes,SurfacePaintHostMemoryKind::Scratch);}
    ~ControlCharge(){surface_paint_host_memory().release(bytes,SurfacePaintHostMemoryKind::Scratch);}};
struct Progress {Input& input;
    // Match GUI Work::progress: authority/pressure/deadline stay in PageSource's
    // production batched checks rather than adding owner locks to every step.
    static void check(void* p){const auto& self=*static_cast<Progress*>(p);require(!self.input.cancelled.load(std::memory_order_relaxed),"original CPU query cancelled");}};
inline Json core_json(const cpu::QueryCosts& c){Json r;
#define QUERY_FIELD(x) r[#x]=c.x
    QUERY_FIELD(seed_calls);QUERY_FIELD(seed_ns);QUERY_FIELD(membership_calls);QUERY_FIELD(membership_ns);QUERY_FIELD(boundary_calls);QUERY_FIELD(boundary_ns);
    QUERY_FIELD(sort_calls);QUERY_FIELD(sort_ns);QUERY_FIELD(membership_members);QUERY_FIELD(membership_contacts);QUERY_FIELD(boundary_members);QUERY_FIELD(boundary_contacts);
    QUERY_FIELD(canonical_calls);QUERY_FIELD(summary_hits);QUERY_FIELD(summary_misses);QUERY_FIELD(clock_reads);
#undef QUERY_FIELD
    return r;}
inline Json predicate_json(const cpu::PredicateCosts& c){Json r;
#define PREDICATE_FIELD(x) r[#x]=c.x
    PREDICATE_FIELD(admissible_calls);PREDICATE_FIELD(admissible_ns);PREDICATE_FIELD(leaf_vertices_calls);PREDICATE_FIELD(leaf_vertices_ns);
    PREDICATE_FIELD(cross_calls);PREDICATE_FIELD(cross_ns);PREDICATE_FIELD(normal_cache_hits);PREDICATE_FIELD(normal_cache_misses);PREDICATE_FIELD(clock_reads);
#undef PREDICATE_FIELD
    return r;}
inline Json graph_json(const cpu::RegionGraph::Stats& s){Json r;
#define GRAPH_FIELD(x) r[#x]=s.x
    GRAPH_FIELD(cache_bytes);GRAPH_FIELD(peak_cache_bytes);GRAPH_FIELD(nodes);GRAPH_FIELD(contacts);GRAPH_FIELD(builds);GRAPH_FIELD(queries);
    GRAPH_FIELD(binding_checks);GRAPH_FIELD(identity_checks);GRAPH_FIELD(source_steps);GRAPH_FIELD(max_physical_height);GRAPH_FIELD(max_logical_height);
#undef GRAPH_FIELD
    return r;}
inline Json query(const std::shared_ptr<Input>& retained_input,const Query& q,const std::filesystem::path& output,
                  SurfacePaintHostMemoryScope& scope,std::unique_ptr<cpu::RegionGraph>& graph){
    auto& input=*retained_input;
    Json row={{"name",q.name},{"complete",false},{"profile_enabled",q.profile},{"local_reuse",q.reuse},{"source_provenance",1},{"source_identity",input.identity()},{"cache_blocks",32},
        {"validation_batch",256},{"children_memo",true},{"encoding_pages",1},{"host_control_reserve_bytes",ControlCharge::bytes},{"timing_includes_source_teardown",true},
        {"timing_scope","ready Page/mesh/topology -> source construction, canonical seed, first graph build when needed, complete selection, validation and source teardown; excludes setup/export/reference"},
        {"graph_construct_ms",0.},{"graph_build_ms",0.},{"cache_binding_current",false},{"graph_bytes",0}};
    cpu::PageSource::Costs source_costs;cpu::QueryCosts core_costs;cpu::PredicateCosts predicate_costs;
    {
        input.check();Progress progress{input};const auto began=Clock::now();
        if(q.reuse&&!graph){const auto constructed=Clock::now();cpu::RegionGraph::Binding binding;
            binding.geometry=std::shared_ptr<const TriangleMesh>(retained_input,&input.volume->mesh());binding.authority=retained_input;
            binding.check_current=[](const void* p){static_cast<const Input*>(p)->check();};
            graph=std::make_unique<cpu::RegionGraph>(std::move(binding),32ull<<20);row["graph_construct_ms"]=ms(constructed);}
        auto phase=Clock::now();auto source=std::make_unique<cpu::PageSource>(*input.owner,*input.topology,Progress::check,&progress,q.profile?&source_costs:nullptr,32u,256u,true,1u);
        row["source_construct_ms"]=ms(phase);phase=Clock::now();const cpu::Key seed{q.root,0,0,0};
        const auto hit=cpu::page_hit(*source,q.root,{1.f/3,1.f/3,1.f/3});require(hit.key==seed&&hit.material==4,"original CPU seed not canonical material4 root");
        row["seed_resolution_ms"]=ms(phase);cpu::GeometryPredicate predicate(input.volume->mesh(),q.angle,q.plane,q.clip,q.profile?&predicate_costs:nullptr);
        cpu::Selection selected;
        if(q.reuse){require(graph!=nullptr,"original CPU reuse graph absent");
            if(!graph->ready()){phase=Clock::now();graph->build(*source,seed,4u);row["graph_build_ms"]=ms(phase);}
            phase=Clock::now();selected=graph->select(*source,seed,4u,q.angle,q.plane,q.clip,q.profile?&core_costs:nullptr,q.profile?&predicate_costs:nullptr);
            row["graph"]=graph_json(graph->stats());row["graph_bytes"]=graph->stats().cache_bytes;row["cache_binding_current"]=true;
        }else{phase=Clock::now();selected=cpu::select(*source,seed,4u,q.angle<0&&!q.clip?nullptr:&predicate,q.profile?&core_costs:nullptr);}
        row["core_selection_ms"]=ms(phase);phase=Clock::now();source->check();input.check();row["final_validation_ms"]=ms(phase);
        row["member_count"]=selected.members.size();row["boundary_count"]=selected.boundaries.size();row["page_reads"]=source->page_reads();row["registered_groups"]=source->group_count();
        row["authority_checks"]=source->authority_checks();row["source_content_peak_bytes"]=source->source_content_peak_bytes();row["configured_source_content_bytes"]=source->configured_source_content_bytes();
        row["children_memo_hits"]=source->children_memo_hits();row["children_memo_entries"]=source->children_memo_entries();
        const auto granular=source->granular_stats();row["page_encoding_ns"]=granular.encoding_ns;row["page_lookup_ns"]=granular.lookup_ns;
        phase=Clock::now();source.reset();row["source_destroy_ms"]=ms(phase);row["cpu_selection_ms"]=ms(began);
        const auto mp=output/("query-"+q.name+"-members.bin"),bp=output/("query-"+q.name+"-boundary.bin");
        large_cost_export(mp,selected.members);large_cost_export(bp,selected.boundaries);row["members_path"]=mp.u8string();row["boundary_path"]=bp.u8string();
        row["seed_key"]=seed;row["angle_degrees"]=q.angle;row["clip_plane"]=q.plane;row["clip_active"]=q.clip;row["complete"]=true;
    }
    row["host_peak_bytes"]=scope.peak_bytes;row["effective_scope_limit_bytes"]=scope.limit_bytes;require(scope.valid,"original CPU query Host ownership failed");
    row["costs"]=q.profile?large_cost_counters(source_costs):Json(nullptr);row["query_costs"]=q.profile?core_json(core_costs):Json(nullptr);
    row["predicate_costs"]=q.profile?predicate_json(predicate_costs):Json(nullptr);row["nested_cost_scope"]="source/predicate inclusive; Core phases mutually exclusive";
    std::cout<<"OriginalPredicateQuery "<<row.dump()<<std::endl;return row;
}
inline void candidates(const std::shared_ptr<Input>& input,const std::vector<Query>& queries,Json& e,const std::filesystem::path& output){
    SurfacePaintHostMemoryScope scope(cpu::PageSource::host_limit_bytes);uint64_t session_peak=0;std::exception_ptr failure;
    {
        ControlCharge controls;std::unique_ptr<cpu::RegionGraph> graph;
        for(size_t i=0;i<queries.size();++i){const auto& q=queries[i];scope.peak_bytes=scope.used_bytes;
            try{
                auto row=query(input,q,output,scope,graph);row["selection_query_ordinal"]=i;
                row["first_selection_in_process"]=i==0u;e["queries"].push_back(std::move(row));
                session_peak=std::max(session_peak,scope.peak_bytes);
                if(graph&&(i+1u==queries.size()||!queries[i+1u].reuse)){
                    const auto began=Clock::now();graph.reset();e["graph_release_ms"]=ms(began);
                    if(i+1u<queries.size())e["graph_released_before_baseline"]=true;}
            }catch(...){e["failed_query"]=q.name;if(graph)e["failed_graph"]=graph_json(graph->stats());failure=std::current_exception();break;}
        }
        session_peak=std::max(session_peak,scope.peak_bytes);graph.reset();
    }
    e["candidate_lifetime_scope"]={{"limit_bytes",cpu::PageSource::host_limit_bytes},{"peak_bytes",std::max(session_peak,scope.peak_bytes)},
        {"effective_limit_bytes",scope.limit_bytes},{"closed",false},{"graph_destroyed_before_close",true},{"previous_results_retained",false},{"remaining_bytes_before_close",scope.used_bytes}};
    require(scope.valid&&scope.used_bytes==0,"original CPU candidate/cache lifetime ownership failed");scope.close();e["candidate_lifetime_scope"]["closed"]=true;
    if(failure)std::rethrow_exception(failure);
}
inline void references(const std::shared_ptr<Input>& input,const std::vector<Query>& queries,Json& rows,const Json& config,const std::filesystem::path& output){
    std::ifstream members(config.at("reference_members").get<std::string>()),boundary(config.at("reference_boundary").get<std::string>());
    require(bool(members)&&bool(boundary),"original CPU pinned reference missing");const auto mesh=std::shared_ptr<const TriangleMesh>(input,&input->volume->mesh());
    reference::CpuPageLargeOracle oracle(mesh,input->topology,input->baseline.receipt,members,boundary,[&]{input->check();},&input->cancelled);
    oracle.prepare(actual_facet_centroid(*mesh,1046698),1046698,4);
    for(size_t i=0;i<queries.size();++i){const auto& q=queries[i];
        const auto clip=q.clip?TriangleSelector::ClippingPlane({q.plane[0],q.plane[1],q.plane[2],-q.plane[3]}):TriangleSelector::ClippingPlane{};
        const auto answer=oracle.select(actual_facet_centroid(*mesh,q.root),q.root,q.angle,clip);
        const auto mp=output/("query-"+q.name+"-reference-members.jsonl"),bp=output/("query-"+q.name+"-reference-boundary.jsonl");
        std::ofstream mout(mp),bout(bp);for(const auto& key:answer.members)mout<<Json(key).dump()<<'\n';for(const auto& edge:answer.boundaries)bout<<Json(edge).dump()<<'\n';
        mout.flush();bout.flush();require(bool(mout)&&bool(bout),"original CPU reference export failed");rows[i]["reference_members_path"]=mp.u8string();rows[i]["reference_boundary_path"]=bp.u8string();
        rows[i]["reference_member_count"]=answer.members.size();rows[i]["reference_boundary_count"]=answer.boundaries.size();rows[i]["reference_complete"]=true;
    }
}
inline Json run(const Json& config){
    Json e={{"schema","gpu_fill_original_page_predicate_cost_v1"},{"status","failed"},{"phase",config.value("phase","profile_first")},{"order",config.value("order","baseline_first")},{"source_provenance",1},
        {"facets",8461756},{"vertices",4244886},{"canonical_nodes",99472248},{"setup_excluded_from_queries",true},{"acceptance_complete",false},{"performance_qualified",false},{"gui_tested",false},{"gpu_tested",false}};
    const std::filesystem::path output=config.at("output").get<std::string>();
    try{auto input=std::make_shared<Input>();input->prepare(config.at("project").get<std::string>());e["source_setup"]=input->setup;e["source_identity"]=input->identity();
        const auto queries=matrix(e["phase"].get<std::string>(),e["order"].get<std::string>());auto& rows=e["queries"]=Json::array();candidates(input,queries,e,output);
        references(input,queries,rows,config,output);input->check();require(actual_annotation_hash(input->volume->mmu_segmentation_facets.get_data())==input->annotation_hash,"original CPU annotation changed");
        e["original_annotation_retained"]=true;e["status"]="recorded_complete";
    }catch(const std::exception& error){e["error"]=error.what();}
    std::ofstream out(output/"metrics.json");out<<e.dump(2)<<'\n';out.flush();require(bool(out),"original CPU metrics export failed");return e;
}
}
std::string test_original_page_predicate_cpu_runtime(const char* config_path){
    std::ifstream file(config_path);nlohmann::json config;file>>config;require(bool(file),"original CPU config unreadable");return original_page_predicate_cost::run(config).dump();
}
std::string test_original_page_reuse_self_test_runtime(){
    SurfacePaintHostMemoryScope scope(128ull<<20);
    Slic3r::GUI::PageHoverTest::cpu_sparse::region_graph_replay::run();
    require(scope.valid&&scope.used_bytes==0,"region graph self-test outer scope ownership failed");scope.close();
    return nlohmann::json({{"schema","gpu_fill_region_graph_self_test_v1"},{"status","passed"},{"gpu_tested",false},{"acceptance_complete",false},
        {"joint_scope_limit_bytes",128ull<<20},{"joint_scope_peak_bytes",scope.peak_bytes},{"joint_scope_closed",true},{"remaining_bytes",scope.used_bytes}}).dump();
}
