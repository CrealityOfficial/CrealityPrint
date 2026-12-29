#pragma once
// Oracle ranges are capacity-diagnostic input only, never hover dependencies.
struct GroupCensusExperiment {
    ComponentExperiment fine;
    GLuint compute=0;
    nlohmann::json rows=nlohmann::json::array();
    std::array<uint64_t,9> totals{};
    uint64_t alignment=0,fixed_future_bytes=0;
    uint32_t requested=0,errors=0;
    bool complete=false;
    double elapsed_ms=0;
    std::string stop;
    explicit GroupCensusExperiment(const nlohmann::json& config,uint32_t facets,Clock::time_point began)
        :fine(config.at("shader_directory").get<std::string>(),facets,config.at("deadline_ms").get<uint32_t>(),began,config.at("budget_mib").get<uint32_t>()) {
        alignment=std::lcm(uint64_t(4),fine.cache_alignment());
        compute=program({{GL_COMPUTE_SHADER,read(config.at("shader_directory").get<std::string>()+"/complete_group_census.cs")}});
    }
    ~GroupCensusExperiment(){if(compute)glDeleteProgram(compute);}
    static std::vector<std::pair<uint32_t,uint32_t>> ranges(const nlohmann::json& config,uint32_t facets) {
        const auto path=std::filesystem::u8path(config.at("ranges_manifest").get<std::string>());
        if(std::filesystem::file_size(path)>2u*1024u*1024u)throw std::runtime_error("census ranges manifest size");
        std::ifstream file(path,std::ios::binary);if(!file)throw std::runtime_error("census ranges manifest open");
        nlohmann::json m;file>>m;
        if(m.at("schema")!="gpu_fill_group_census_ranges_v1"||m.at("oracle_guided_capacity_only")!=true||
            m.at("source_facets")!=facets||m.at("block_roots")!=256||!m.at("ranges").is_array()||
            m.at("ranges").empty()||m.at("ranges").size()>4096)throw std::runtime_error("census ranges manifest identity");
        std::vector<std::pair<uint32_t,uint32_t>> result;result.reserve(m.at("ranges").size());uint32_t end=0;
        for(const auto& v:m.at("ranges")) {
            if(!v.is_array()||v.size()!=2)throw std::runtime_error("census range shape");
            for(const auto& value:v)if(!value.is_number_integer()||(!value.is_number_unsigned()&&value.get<int64_t>()<0)||value.get<uint64_t>()>UINT32_MAX)
                throw std::runtime_error("census range integer");
            const auto begin=v[0].get<uint32_t>(),count=v[1].get<uint32_t>();
            if(begin>=facets||begin%256||begin<end||count!=std::min(256u,facets-begin))throw std::runtime_error("census range bounds/order");
            result.emplace_back(begin,count);end=begin+count;
        }
        return result;
    }
    void run(const nlohmann::json& config,const GpuPaintMeshResources& source,const TriangleMesh& mesh,const SurfacePaintFacetTopology& topology) {
        try {
            if(!collect_retired_blocks())throw std::runtime_error("census previous allocations still retiring");
            if(surface_paint_select_host_memory_budget(surface_paint_query_host_memory(),0).headroom_bytes<32u*1024u*1024u)
                throw std::runtime_error("census host headroom");
            const auto inputs=ranges(config,uint32_t(source.source_facet_count));requested=uint32_t(inputs.size());
            fine.prepare(source,false);
            // These are the future query's buffers, not allocations made by this census.
            fixed_future_bytes=complete_group::checked_add(fine.core.budget.live_bytes(),uint64_t(ComponentExperiment::arena_words)*4u+4096u*32u);
            for(const auto& input:inputs) {
                fine.check();fine.core.source.bind(source,mesh,BorrowedFacetNeighbors(topology));
                if(surface_paint_select_host_memory_budget(surface_paint_query_host_memory(),0).headroom_bytes<32u*1024u*1024u)
                    throw std::runtime_error("census host headroom changed");
                const auto id=fine.directory.locate(input.first);
                const auto range=fine.directory.at(id);
                if(range.begin!=input.first||range.count!=input.second)throw std::runtime_error("census partition differs");
                if(!fine.fine(source,mesh,topology,id))throw std::runtime_error("census requested range needs refinement; census incomplete");
                std::array<uint32_t,4> graph{};fine.read_words(fine.core.buffers[5],0,4,graph.data());
                const auto bound=fine.directory.at(id);
                fine.request_uniforms(fine.programs[0],graph[0],0,bound);uu(fine.programs[0],"edge_count",graph[1]);
                fine.dispatch(fine.programs[0],1);fine.wait();fine.require_control(0);
                fine.clear(fine.core.buffers[8]);glBindBufferBase(GL_SHADER_STORAGE_BUFFER,1,fine.core.buffers[8]);
                fine.source_uniforms(compute,source,bound);
                uu(compute,"node_count",graph[0]);uu(compute,"seed_count",0);uu(compute,"material",4);
                uu(compute,"clip_active",0);uu(compute,"request_mode",0);uu(compute,"work_capacity",200000);
                uu(compute,"frontier_capacity",1048576);uu(compute,"boundary_capacity",1048576);
                uu(compute,"source_identity",1);uu(compute,"request_source_identity",1);
                uu(compute,"source_clip_tag",0);uu(compute,"request_clip_tag",0);
                fine.dispatch(compute,(graph[0]+63u)/64u);fine.wait();
                std::array<uint32_t,32> count{};fine.read_words(fine.core.buffers[8],0,uint32_t(count.size()),count.data());
                errors|=count[1];if(count[1])throw std::runtime_error("census GPU error "+std::to_string(count[1])+" at "+std::to_string(input.first));
                const auto layout=complete_group::complete_group_layout({graph[0],count[4],count[0],count[2],count[3]},alignment);
                const std::array<uint64_t,9> row={graph[0],graph[1],count[4],count[0],count[2],count[3],count[5],layout.raw_bytes,layout.span_bytes};
                for(size_t i=0;i<row.size();++i)totals[i]=complete_group::checked_add(totals[i],row[i]);
                rows.push_back({{"begin",input.first},{"count",input.second},{"nodes",row[0]},{"edges",row[1]},
                    {"groups",row[2]},{"members",row[3]},{"frontiers",row[4]},{"boundaries",row[5]},{"ports",row[6]},
                    {"raw_bytes",row[7]},{"span_bytes",row[8]}});
            }
            fine.check();fine.core.source.capture(source);complete=true;
        }catch(const std::exception& e){stop=e.what();complete=false;}
        elapsed_ms=std::chrono::duration<double,std::milli>(Clock::now()-fine.began).count();
    }
    nlohmann::json observation()const {
        return {{"oracle_guided_capacity_only",true},{"complete",complete},{"errors",errors},{"stop_reason",stop},
            {"requested_ranges",requested},{"completed_ranges",rows.size()},{"rows",rows},
            {"totals_counts",{{"nodes",totals[0]},{"edges",totals[1]},{"groups",totals[2]},{"members",totals[3]},
                {"frontiers",totals[4]},{"boundaries",totals[5]},{"ports",totals[6]},{"raw_bytes",totals[7]},{"span_bytes",totals[8]}}},
            {"alignment",alignment},{"fixed_future_bytes",fixed_future_bytes},{"elapsed_ms",elapsed_ms},
            {"budget_bytes",fine.core.budget.limit_bytes()},{"owned_live_bytes",fine.core.budget.live_bytes()},
            {"owned_peak_bytes",fine.core.budget.peak_bytes()},{"cpu_selector_prepared",false},{"cpu_leaf_graph_prepared",false},
            {"candidate_cache_allocated",false},{"hover_latency_qualified",false}};
    }
};
