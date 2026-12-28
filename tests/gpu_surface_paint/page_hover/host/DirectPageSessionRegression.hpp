#pragma once
#include "../hierarchy/CpuPageRegionSessionReplay.hpp"

namespace direct_session_regression {
namespace cpu=Slic3r::GUI::PageFill::cpu_sparse;
namespace fixture=Slic3r::GUI::PageHoverTest::cpu_sparse::region_session_replay;
using fixture::require;
struct Input : fixture::Input {
    std::atomic<bool> stall{false},inside{false},unsupported{false},allocation_failure{false};
    std::atomic<unsigned> calls{0};
    std::atomic<size_t> scratch_bytes{0};
    struct Adapter : cpu::direct::Input {
        direct_session_regression::Input& data;cpu::Source& source;cpu::GeometryPredicate predicate;
        Adapter(direct_session_regression::Input& d,cpu::Source& s,const cpu::RegionSession::Request& q)
            :data(d),source(s),predicate(d.mesh,q.angle,q.plane,q.clipped){}
        cpu::direct::RootInfo describe(uint32_t f)override{return {source.root_token(f),0};}
        cpu::Link neighbor(uint32_t f,uint32_t e)override{return source.neighbor(f,e);}
        bool cross(uint32_t a,uint32_t b)override{return predicate.cross(a,b);}
        void check()override{source.check();}
        void decode(uint32_t,cpu::direct::Row*,uint32_t,uint32_t,const std::atomic<bool>&,cpu::direct::SharedLedger&)const override{
            throw std::runtime_error("uniform session fixture should not decode");}
    };
    static bool query(const void* pointer,cpu::Source& source,const cpu::RegionSession::Request& q,
        const cpu::Key& seed,uint32_t material,cpu::Selection& output,cpu::direct::Stats& stats,cpu::direct::WholeFaceIndex&) {
        auto& input=*const_cast<Input*>(static_cast<const Input*>(pointer));++input.calls;
        if(input.stall){input.inside=true;while(input.stall)std::this_thread::sleep_for(std::chrono::milliseconds(1));
            // Intentionally late Unsupported, not Cancelled: coordinator must
            // check the request ID BEFORE allowing any precise fallback.
            throw cpu::direct::Unsupported("late unsupported fixture");}
        if(q.clipped||input.unsupported)throw cpu::direct::Unsupported("clip/unsupported fixture");
        if(input.allocation_failure)throw std::bad_alloc();
        Slic3r::SurfacePaintHostVector<uint8_t> scratch(input.scratch_bytes.load());
        Adapter adapter(input,source,q);output=cpu::direct::query(adapter,seed,material,*q.cancelled,stats,2);return true;
    }
};
inline void run() {
    const auto start=Slic3r::surface_paint_host_memory().stats().used_bytes;
    auto input=std::make_shared<Input>();auto config=input->session_input(input);config.direct_query=Input::query;
    auto session=cpu::RegionSession::create(config);
    input->stall=true;const auto first=session->submit(fixture::request(30));
    fixture::until([&]{return input->inside.load();});
    const auto reverse=session->submit(fixture::request(31));
    const auto last=session->submit(fixture::request(30));input->stall=false;
    auto result=fixture::await(session,last);
    require(last>reverse&&reverse>first,"absolute-angle requests did not receive unique increasing IDs");
    require(!session->poll(first)&&!session->poll(reverse),"ABA published an obsolete angle");
    require(result.result().complete&&result.result().direct_used,"latest direct request not published");
    require(input->calls==2&&session->metrics().cache_builds==0&&session->metrics().session_fallbacks==0,
        "obsolete unsupported task entered fallback or pending requests were not coalesced");
    result=cpu::RegionSession::Lease{};
    for(float angle : {0.f,29.9f,30.f,30.1f,31.f,60.f,90.f,-1.f}) {
        result=fixture::await(session,session->submit(fixture::request(angle)));
        require(result.result().complete&&result.result().direct_used,"angle did not use direct query");
        Slic3r::GUI::PageHoverTest::cpu_sparse::region_graph_replay::Fixture source(input);
        cpu::GeometryPredicate predicate(input->mesh,angle,{},false);
        auto expected=cpu::select(source,{0,0,0,0},4u,&predicate,nullptr,nullptr,true);
        cpu::compact_contours(expected.contours,[]{});
        auto actual=result.result().selected.contours;
        std::sort(actual.begin(),actual.end());std::sort(expected.contours.begin(),expected.contours.end());
        require(expected.members==result.result().selected.members&&actual==expected.contours,
            "direct angle threshold differs from production exact predicate");
        if(angle==29.9f)require(expected.members.size()==1,"below-threshold fixture crossed crease");
        if(angle==30.1f)require(expected.members.size()==3,"above-threshold fixture did not cross crease");
        result=cpu::RegionSession::Lease{};
    }
    auto clipped=fixture::request(60);clipped.clipped=true;clipped.plane={1,0,0,-.25f};
    result=fixture::await(session,session->submit(clipped));fixture::exact(result.result(),input,60,0,clipped.plane,true);
    require(!result.result().direct_used&&session->metrics().cache_builds==0,"clipping built an interactive graph");
    result=cpu::RegionSession::Lease{};input->allocation_failure=true;
    result=fixture::await(session,session->submit(fixture::request()));fixture::exact(result.result(),input,30);
    require(!result.result().direct_used,"allocation failure bypassed exact fallback");
    result=cpu::RegionSession::Lease{};input->allocation_failure=false;input->generation=1;
    result=fixture::await(session,session->submit(fixture::request()));
    require(!result.result().complete,"stale model/Undo authority published a preview");
    result=cpu::RegionSession::Lease{};fixture::closed(session);session.reset();input.reset();config={};
    {
        input=std::make_shared<Input>();config=input->session_input(input);config.direct_query=Input::query;
        auto retained=std::make_shared<int>(1);
        config.reserved_host_owner=retained;config.reserved_host_bytes=cpu::RegionSession::host_limit_bytes-(2u<<20);
        session=cpu::RegionSession::create(config);
        result=fixture::await(session,session->submit(fixture::request()));
        require(result.result().complete&&result.result().direct_used,"small hover did not fit beside retained members");
        result=cpu::RegionSession::Lease{};input->scratch_bytes=3u<<20;
        result=fixture::await(session,session->submit(fixture::request()));
        require(result.result().complete&&!result.result().direct_used,"retained members bypassed joint admission");
        result=cpu::RegionSession::Lease{};retained.reset();
        result=fixture::await(session,session->submit(fixture::request()));
        require(result.result().complete&&result.result().direct_used,"retired members permanently reduced the hover quota");
        result=cpu::RegionSession::Lease{};fixture::closed(session);session.reset();input.reset();config={};
    }
    require(Slic3r::surface_paint_host_memory().stats().used_bytes==start,"direct session leaked ownership");
}
}
