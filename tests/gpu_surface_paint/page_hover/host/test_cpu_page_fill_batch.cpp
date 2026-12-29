#include "../hierarchy/CpuPageFillBatch.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Fill/CpuPageFillMembers.hpp"
#include <future>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::GUI;
namespace batch = Slic3r::GUI::PageHoverTest::cpu_sparse;

void require(bool condition,const char* reason) { if(!condition)throw std::runtime_error(reason); }
template<class Action> void rejects(Action&& action,const char* reason) {
    bool failed=false;
    try { action(); } catch(const std::exception&) { failed=true; }
    require(failed,reason);
}
struct Fixture : batch::Source {
    std::vector<uint32_t> roots;
    std::vector<std::array<uint32_t,4>> groups;
    std::vector<std::array<batch::Link,3>> links;
    explicit Fixture(std::vector<uint32_t> values):roots(std::move(values)),links(roots.size()){}
    uint32_t facets()const override{return uint32_t(roots.size());}
    uint32_t group_count()const override{return uint32_t(groups.size());}
    uint32_t root_token(uint32_t root)override{return roots.at(root);}
    std::array<uint32_t,4> children(uint32_t group)override{return groups.at(group);}
    batch::Link neighbor(uint32_t root,uint32_t edge)override{return links.at(root).at(edge);}
    void check()override{}
    void connect(uint32_t a,uint32_t b) {
        links.at(a)[0]={b,1u,true};links.at(b)[1]={a,0u,true};
    }
};
struct Cut final : batch::Predicate {
    bool admissible(const batch::Key& key)const override{return key[0]!=1u;}
    bool cross(uint32_t a,uint32_t b)const override{return a!=1u&&b!=1u;}
};
batch::FillBatchSeed seed(uint32_t root) {return {root,{.25f,.25f,.5f}};}
template<class Check>
std::shared_ptr<GpuPaintRegionEdit> run(Fixture& source,const std::vector<batch::FillBatchSeed>& seeds,
    uint32_t target,batch::FillBatchStats& stats,Check&& check,const batch::Predicate* predicate=nullptr) {
    SurfacePaintRevision revision;revision.mesh_revision=7;revision.commit_revision=11;
    auto result=batch::build_fill_batch(source,seeds.size(),[&](size_t i){return seeds.at(i);},
        target,revision,predicate,stats,std::forward<Check>(check));
    require(result->base_revision==revision,"batch lost frozen revision");
    for(size_t i=0;i<result->cell_count();++i)require(result->cell_at(i).target==target,"batch lost frozen target");
    return result;
}

int main()try {
    const auto baseline=surface_paint_host_memory().stats().used_bytes;
    unsigned cases=0;
    {
        Fixture source(std::vector<uint32_t>(600,3u));
        for(uint32_t i=0;i+1<source.facets();++i)source.connect(i,i+1);
        SurfacePaintHostMemoryScope scope(batch::kFillHostLimitBytes);batch::FillBatchStats stats;
        rejects([&]{run(source,{seed(0)},5,stats,[&]{
            if(stats.visited_members>=256u)throw std::runtime_error("cancelled during selection");
        });},"sampled traversal cancellation did not run");
        require(stats.visited_members==256u && stats.discovered_members>=256u && stats.selected==0u &&
            std::string(stats.phase)=="selection","failure lost partial component progress");
        require(scope.valid&&scope.used_bytes==0u,"partial diagnostic traversal leaked allocations");++cases;
    }
    {
        struct CheckSource : Fixture {
            using Fixture::Fixture;
            unsigned heavy=0,geometry=0;
            void step()override{++heavy;}
            void geometry_step()override{++geometry;}
        } source({3u});
        unsigned callbacks=0;auto check=[&]{++callbacks;};
        batch::FillBatchStats progress;
        batch::fill_batch_detail::CheckedSource<decltype(check)> wrapped(source,check,progress);
        for(unsigned i=0;i<1000;++i)wrapped.geometry_step();
        require(source.geometry==1000u && source.heavy==0u,
            "click wrapper loses the cheap geometry checkpoint path");++cases;
    }
    {
        Fixture source({3u,3u,4u,3u,2u});source.connect(0,1);source.connect(1,2);
        SurfacePaintHostMemoryScope scope(batch::kFillHostLimitBytes);
        batch::FillBatchStats stats;
        auto result=run(source,{seed(0),seed(1),seed(0)},5,stats,[]{});
        require(result->member_source && scope.used_bytes>=result->member_source->retained_bytes(),
            "cold result retired its member quota before the provider");
        require(result->cell_count()==2u&&stats.seeds==3u&&stats.queries==1u&&stats.covered_seeds==2u&&stats.selected==2u,
            "same-component pointer jitter was not deduplicated");++cases;
    }
    require(surface_paint_host_memory().stats().used_bytes==baseline,"jitter case leaked charges");
    {
        Fixture source({3u,3u,4u,3u,2u});source.connect(0,1);source.connect(1,2);
        SurfacePaintHostMemoryScope scope(batch::kFillHostLimitBytes);
        batch::FillBatchStats stats;
        auto result=run(source,{seed(0),seed(3)},5,stats,[]{});
        require(result->cell_count()==3u&&stats.queries==2u,"disconnected same-color regions were lost");++cases;
        auto mixed=run(source,{seed(0),seed(2),seed(3)},5,stats,[]{});
        require(mixed->cell_count()==4u&&stats.queries==3u,"different source colors were not unioned");++cases;
        auto partial_noop=run(source,{seed(0),seed(2)},3,stats,[]{});
        require(partial_noop->cell_count()==1u&&partial_noop->cell_at(0u).key.facet_id==2u&&stats.noop_seeds==1u,
            "target-colored seed changed or hid another source region");++cases;
        auto noop=run(source,{seed(0),seed(1),seed(3)},3,stats,[]{});
        require(noop->empty()&&stats.queries==0u&&stats.noop_seeds==3u&&stats.selected==0u,
            "complete same-color batch was not an explicit empty no-op");++cases;
        require(scope.valid&&scope.peak_bytes<=scope.limit_bytes,"batch scope accounting invalid");
    }
    require(surface_paint_host_memory().stats().used_bytes==baseline,"multi-region case leaked charges");
    {
        Fixture source({0x80000000u});source.groups.push_back({3u,3u,3u,3u});
        SurfacePaintHostMemoryScope scope(batch::kFillHostLimitBytes);
        batch::FillBatchStats stats;
        auto result=run(source,{{0u,{.8f,.1f,.1f}},{0u,{.1f,.8f,.1f}}},5,stats,[]{});
        require(result->cell_count()==1u&&result->cell_at(0).key.level==0u&&stats.queries==1u&&stats.covered_seeds==1u,
            "physical split seeds were not normalized to their uniform ancestor");++cases;
    }
    {
        Fixture source({0x80000000u});source.groups.push_back({3u,4u,5u,6u});
        SurfacePaintHostMemoryScope scope(batch::kFillHostLimitBytes);
        batch::FillBatchStats stats;
        auto result=run(source,{{0u,{.5f,.5f,0.f}}},7,stats,[]{});
        require(result->cell_count()==1u&&result->cell_at(0).key.level==1u&&result->cell_at(0).key.child_path==0u,
            "batch seed differs from production quantizer tie-child order");++cases;
    }
    {
        Fixture source({3u,3u,3u});source.connect(0,1);source.connect(1,2);Cut predicate;
        SurfacePaintHostMemoryScope scope(batch::kFillHostLimitBytes);
        batch::FillBatchStats stats;
        auto result=run(source,{seed(0),seed(2)},5,stats,[]{},&predicate);
        require(result->cell_count()==2u&&result->cell_at(0).key.facet_id==0u&&result->cell_at(1).key.facet_id==2u,
            "batch ignored the geometry predicate");++cases;
    }
    {
        Fixture source({3u,3u});source.connect(0,1);
        SurfacePaintHostMemoryScope scope(batch::kFillHostLimitBytes);batch::FillBatchStats stats;
        size_t checks=0;
        rejects([&]{run(source,{seed(0),seed(1)},5,stats,[&]{if(++checks==8u)throw std::runtime_error("cancelled");});},
            "cancellation did not interrupt traversal");++cases;
        checks=0;
        rejects([&]{run(source,{seed(0),seed(1)},5,stats,[&]{if(++checks==12u)throw std::runtime_error("source version changed");});},
            "source version change was accepted");++cases;
        rejects([&]{run(source,{},5,stats,[]{});},"empty unsealed intent accepted");++cases;
        rejects([&]{run(source,{seed(0)},99,stats,[]{});},"invalid target accepted");++cases;
    }
    {
        Fixture source({3u});batch::FillBatchStats stats;
        rejects([&]{run(source,{seed(0)},5,stats,[]{});},"missing caller memory scope accepted");++cases;
    }
    {
        Fixture source({3u,4u});batch::FillBatchStats stats;
        SurfacePaintHostMemoryScope scope(batch::kFillHostLimitBytes);
        bool changed=false;SurfacePaintRevision revision;
        rejects([&]{batch::build_fill_batch(source,2u,[&](size_t index){
            if(index==1u)changed=true;return seed(uint32_t(index));
        },5u,revision,nullptr,stats,[&]{if(changed)throw std::runtime_error("later-seed source version changed");});},
            "partially selected batch survived a later source version change");
        require(stats.queries==1u&&scope.used_bytes==0u&&scope.valid,"partial batch retained/published earlier component");++cases;
    }
    {
        Fixture source({3u});batch::FillBatchStats stats;
        SurfacePaintHostMemoryScope scope(batch::kFillHostLimitBytes);
        const uint64_t retained=scope.limit_bytes-4096u;
        surface_paint_host_memory().acquire(size_t(retained),SurfacePaintHostMemoryKind::Scratch);
        rejects([&]{run(source,{seed(0)},5,stats,[]{});},"caller-retained controls/source quota was ignored");
        require(scope.used_bytes==retained&&scope.valid,"batch changed the caller's retained charge");
        surface_paint_host_memory().release(size_t(retained),SurfacePaintHostMemoryKind::Scratch);++cases;
    }
    {
        Fixture source({3u});batch::FillBatchStats stats;
        SurfacePaintHostMemoryScope scope(batch::kFillHostLimitBytes+1u);
        rejects([&]{run(source,{seed(0)},5,stats,[]{});},"batch accepted a scope above its hard click preparation ceiling");++cases;
    }
    {
        Fixture source(std::vector<uint32_t>(200u,3u));
        for(uint32_t i=1;i<source.facets();++i)source.connect(i-1,i);
        SurfacePaintHostMemoryScope scope(12288u);batch::FillBatchStats stats;
        rejects([&]{run(source,{seed(0)},5,stats,[]{});},"hard joint memory cap was bypassed");
        require(scope.valid&&scope.peak_bytes<=scope.limit_bytes,"budget failure corrupted the scope");++cases;
    }
    {
        Fixture source({0x80000000u});source.groups.push_back({3u,4u,3u,3u});
        Cut cut;
        const batch::Key key{0u,0u,0u,1u};
        const auto full=batch::select(source,key,3u,&cut);
        batch::QueryCosts costs;
        const auto members=batch::select(source,key,3u,&cut,&costs,nullptr,true,true,16ull<<20);
        require(full.members==members.members && !full.contours.empty() &&
            members.contours.empty() && members.boundaries.empty() && costs.boundary_members==0u,
            "members-only traversal changed membership or constructed contours");++cases;
        auto packet=batch::FillMembers::share(full,[]{});
        require(packet->selection.members==full.members && &packet->selection.members[0]==&full.members[0] &&
            packet->bytes<full.members.capacity()*sizeof(batch::Key)+4096u,
            "handoff copied more than members");
        const auto retained=surface_paint_host_memory().stats().used_bytes;
        auto worker=std::async(std::launch::async,[packet,retained]() mutable {
            SurfacePaintHostMemoryScope scope(batch::kFillHostLimitBytes);
            {
                batch::FillMembers::Admission admission(scope,*packet);
                require(scope.used_bytes==packet->bytes && surface_paint_host_memory().stats().used_bytes==retained,
                    "handoff missing private admission or charged globally twice");
            }
            require(scope.valid && scope.used_bytes==0u,"handoff admission unbalanced");
            SurfacePaintHostMemoryScope tiny(1u);
            rejects([&]{batch::FillMembers::Admission denied(tiny,*packet);},"foreign members bypassed quota");
        });
        worker.get();++cases;
        SurfacePaintHostMemoryScope unrelated(1024u);
        packet.reset();
        require(unrelated.valid && unrelated.used_bytes==0u,"foreign packet release corrupted caller quota");++cases;
        rejects([&]{batch::FillMembers::share(full,[]{throw std::runtime_error("cancel export");});},
            "handoff ignored cancellation");++cases;
    }
    require(surface_paint_host_memory().stats().used_bytes==baseline,"batch failure/success leaked Host charges");
    std::cout<<"Page fill batch: "<<cases<<" cases passed (multi-seed union, jitter/canonical dedup, no-op, predicate, cancellation/version and joint quota)\n";
    return 0;
}catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
