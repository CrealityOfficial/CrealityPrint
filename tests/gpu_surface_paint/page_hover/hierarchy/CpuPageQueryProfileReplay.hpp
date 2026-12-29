#pragma once
#include "CpuSparseCore.hpp"
#include "CpuPagePredicate.hpp"
#include "CpuPageQueryCosts.hpp"
#include <string>
#include <vector>

namespace Slic3r::GUI::PageHoverTest::cpu_sparse::profile_replay {
inline void require(bool value,const char* reason) {if(!value)throw std::runtime_error(reason);}
struct Fixture final:Source {
    uint64_t checks=0,cancel_at=UINT64_MAX;
    uint32_t facets()const override{return 2u;}
    uint32_t group_count()const override{return 1u;}
    uint32_t root_token(uint32_t root)override{return root==0u?0x80000000u:4u;}
    std::array<uint32_t,4> children(uint32_t)override{return {4u,2u,4u,4u};}
    Link neighbor(uint32_t root,uint32_t edge)override{return edge==0u?Link{1u-root,0u,true}:Link{};}
    void check()override {if(++checks>=cancel_at)throw std::runtime_error("profile fixture cancellation");}
};
inline void equal(const Selection& a,const Selection& b) {
    require(a.members==b.members&&a.boundaries==b.boundaries&&a.contours==b.contours&&
        a.summary_count==b.summary_count&&a.contact_count==b.contact_count&&a.operation_count==b.operation_count,
        "profiling changed complete exact query output");
}
inline uint64_t test_clock_calls=0;
inline uint64_t test_clock() noexcept {return ++test_clock_calls*10u;}
inline void run() {
    QueryCosts timer_costs;
    test_clock_calls=0;
    {detail::ScopedQueryCost<QueryCosts> timer(nullptr,&QueryCosts::seed_calls,&QueryCosts::seed_ns,test_clock);}
    require(test_clock_calls==0,"disabled profile read its clock");
    try {
        detail::ScopedQueryCost<QueryCosts> timer(&timer_costs,&QueryCosts::seed_calls,&QueryCosts::seed_ns,test_clock);
        throw std::runtime_error("timer unwind");
    }catch(const std::runtime_error&){}
    require(test_clock_calls==2&&timer_costs.seed_calls==1&&timer_costs.seed_ns==10&&timer_costs.clock_reads==2,
        "profile timer lost exceptional exit or clock accounting");

    TriangleMesh mesh;
    mesh.its.vertices={Vec3f(0.f,0.f,0.f),Vec3f(2.f,0.f,0.f),Vec3f(0.f,2.f,0.f),Vec3f(0.f,-2.f,0.f)};
    mesh.its.indices={Vec3i32(0,1,2),Vec3i32(1,0,3)};
    for(bool clip:{false,true}) {
        const std::array<float,4> plane{1.f,0.f,0.f,-.6f};
        Fixture off_source,on_source;QueryCosts query;PredicateCosts predicate;
        GeometryPredicate off(mesh,30.f,plane,clip),on(mesh,30.f,plane,clip,&predicate);
        const auto baseline=select(off_source,{0u,0u,0u,1u},4u,&off);
        const auto profiled=select(on_source,{0u,0u,0u,1u},4u,&on,&query);
        equal(baseline,profiled);
        require(off_source.checks==on_source.checks,"profiling changed cancellation/check cadence");
        require(query.seed_calls==1&&query.membership_calls==1&&query.boundary_calls==1&&query.sort_calls==1&&
            query.clock_reads==8,"query phase inventory or disabled-path clock policy differs");
        require(query.membership_members==profiled.members.size()&&query.boundary_members==profiled.members.size()&&
            query.membership_contacts+query.boundary_contacts==profiled.contact_count&&
            query.canonical_calls>0&&query.summary_misses==1&&query.summary_hits>0,
            "query phase counts do not cover complete traversal");
        require(predicate.admissible_calls>0&&
            predicate.clock_reads==2u*(predicate.admissible_calls+predicate.leaf_vertices_calls+predicate.cross_calls),
            "predicate inclusive cost/cached-normal counts differ");
        if(!clip)require(predicate.cross_calls>0&&predicate.normal_cache_misses>0&&predicate.normal_cache_hits>0,
            "unclipped profile did not exercise normal cache hits and misses");
        require(clip?predicate.leaf_vertices_calls>0:predicate.leaf_vertices_calls==0,
            "inactive clip unexpectedly reconstructed float leaves");
    }
    Fixture old_off,old_on;QueryCosts old_costs;
    const auto old_baseline=select(old_off,{0u,0u,0u,1u});
    const auto old_profile=select(old_on,{0u,0u,0u,1u},4u,nullptr,&old_costs);
    equal(old_baseline,old_profile);
    require(old_costs.membership_calls==1&&old_costs.boundary_calls==0&&old_costs.boundary_ns==0&&
        old_costs.membership_contacts==old_profile.contact_count&&old_costs.clock_reads==6,
        "one-pass legacy boundary work was misleadingly reported as a second phase");
    Fixture cancelled_off,cancelled_on;cancelled_off.cancel_at=cancelled_on.cancel_at=1;
    QueryCosts cancelled;std::string off_error,on_error;
    try{(void)select(cancelled_off,{0u,0u,0u,1u});}catch(const std::runtime_error& e){off_error=e.what();}
    try{(void)select(cancelled_on,{0u,0u,0u,1u},4u,nullptr,&cancelled);}catch(const std::runtime_error& e){on_error=e.what();}
    require(!off_error.empty()&&off_error==on_error&&cancelled_off.checks==cancelled_on.checks&&
        cancelled.seed_calls==1&&cancelled.membership_calls==0&&cancelled.sort_calls==0&&cancelled.clock_reads==2,
        "profiled cancellation changed failure or left an active phase");
}
} // namespace Slic3r::GUI::PageHoverTest::cpu_sparse::profile_replay
