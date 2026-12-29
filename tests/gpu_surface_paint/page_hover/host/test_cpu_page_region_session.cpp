#include "../hierarchy/CpuPageRegionSessionReplay.hpp"
#include <iostream>
#include "FillQueryReuseRegression.hpp"
static void adaptive_depth31_hover() {
    namespace cpu=Slic3r::GUI::PageHoverTest::cpu_sparse;
    namespace replay=cpu::region_session_replay;
    auto input=std::make_shared<replay::Input>();
    input->labels={0x80000000u};input->links.assign(1,{});
    for(unsigned depth=0;depth<31;++depth)
        input->groups.push_back({depth==30?1u:0x80000000u|(depth+1),depth==0?2u:1u,0u,0x40000001u});
    auto session=cpu::RegionSession::create(input->session_input(input));
    for(float angle:{-1.f,30.f}) {
        auto query=replay::request(angle);query.bary={1,0,0};
        auto lease=replay::await(session,session->submit(query));
        const auto& result=lease.result();replay::require(result.complete,result.error.data());
        replay::require(result.physical_seed[3]==31 && result.material==1 && result.seed==cpu::Key{0,0,0,1} &&
            result.selected.members.size()==1 && result.selected.members[0]==result.seed &&
            cpu::frozen_selection_member(result.selected,0,query.bary)==result.seed,"31-deep Page query lost its folded member");
    }
    replay::closed(session);

    auto mixed=std::make_shared<replay::Input>();
    mixed->labels={0x80000000u};mixed->links.assign(1,{});
    for(unsigned depth=0;depth<17;++depth)
        mixed->groups.push_back({depth==16?2u:0x80000000u|(depth+1),1u,0u,0x40000001u});
    auto mixed_session=cpu::RegionSession::create(mixed->session_input(mixed));
    for(float angle:{-1.f,30.f}) {
        auto query=replay::request(angle);query.bary={1,0,0};
        auto lease=replay::await(mixed_session,mixed_session->submit(query));
        const auto& result=lease.result();
        replay::require(!result.complete && result.selected.members.empty() &&
            std::string(result.error.data()).find("canonical depth")!=std::string::npos,
            "hover fallback admitted canonical depth 17");
    }
    replay::closed(mixed_session);
}

int main()try {
    adaptive_depth31_hover();
    fill_query_reuse_guards();
    {
        Slic3r::SurfacePaintHostMemoryScope scope(512ull<<20);
        Slic3r::GUI::PageHoverTest::cpu_sparse::region_graph_replay::edge_index_guards();
        Slic3r::GUI::PageHoverTest::cpu_sparse::region_graph_replay::canonical_order();
        Slic3r::GUI::PageHoverTest::cpu_sparse::region_graph_replay::indexed_contacts();
        Slic3r::GUI::PageHoverTest::cpu_sparse::region_graph_replay::indexed_depth31();
        Slic3r::GUI::PageHoverTest::cpu_sparse::region_graph_replay::dense_contacts();
        Slic3r::GUI::PageHoverTest::cpu_sparse::region_graph_replay::run();
        if(!scope.valid||scope.used_bytes!=0u||scope.peak_bytes>scope.limit_bytes)
            throw std::runtime_error("indexed graph scratch/retained output escaped its Host scope");
    }
    Slic3r::GUI::PageHoverTest::cpu_sparse::region_graph_replay::bounded_index_capacity();
    Slic3r::GUI::PageHoverTest::cpu_sparse::region_session_replay::run();
    std::cout<<"Region session: worker-owned leases, cancellation, graph reuse, shutdown and joint cap passed\n";
    return 0;
}catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
