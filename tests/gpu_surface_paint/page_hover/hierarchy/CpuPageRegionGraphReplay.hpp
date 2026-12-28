#pragma once
#include "CpuPageRegionGraph.hpp"
#include <string>
#include <vector>

namespace Slic3r::GUI::PageHoverTest::cpu_sparse::region_graph_replay {
inline void require(bool value,const char* reason){if(!value)throw std::runtime_error(reason);}
struct Input {
    TriangleMesh mesh;
    std::vector<uint32_t> labels{4u,4u,4u};
    std::vector<std::array<uint32_t,4>> groups;
    std::vector<std::array<Link,3>> links{3u};
    uint64_t epoch=0;bool low_memory=false;
    Input() {
        for(uint32_t i=0;i<3u;++i) {
            const float a=float(i)*float(3.14159265358979323846/6.);
            const auto first=int(mesh.its.vertices.size());
            mesh.its.vertices.emplace_back(0.f,0.f,0.f);mesh.its.vertices.emplace_back(2.f,0.f,0.f);
            mesh.its.vertices.emplace_back(0.f,2.f*std::cos(a),2.f*std::sin(a));
            mesh.its.indices.emplace_back(first,first+1,first+2);
        }
        join(0,0,1,0);join(1,1,2,0);join(2,1,0,1);
    }
    void join(uint32_t a,uint32_t ae,uint32_t b,uint32_t be) {links[a][ae]={b,uint8_t(be),true};links[b][be]={a,uint8_t(ae),true};}
    static void current(const void* pointer) {
        const auto& self=*static_cast<const Input*>(pointer);
        require(self.epoch==0,"fixture authority epoch/ABA changed");
    }
    RegionGraph::Binding binding(const std::shared_ptr<Input>& owner) {
        return {std::shared_ptr<const TriangleMesh>(owner,&mesh),owner,current};
    }
};
struct Fixture final:Source {
    std::shared_ptr<Input> input;uint64_t child_reads=0,checks=0,cancel_at=UINT64_MAX,pressure_at=UINT64_MAX;bool wrong_identity=false;
    explicit Fixture(std::shared_ptr<Input> input):input(std::move(input)){}
    uint32_t facets()const override{return uint32_t(input->labels.size());}
    uint32_t group_count()const override{return uint32_t(input->groups.size());}
    uint32_t root_token(uint32_t r)override{return input->labels.at(r);}
    std::array<uint32_t,4> children(uint32_t g)override{++child_reads;return input->groups.at(g);}
    Link neighbor(uint32_t r,uint32_t e)override{return input->links.at(r).at(e);}
    SourceCacheIdentity cache_identity()const noexcept override {
        return {input.get(),wrong_identity?static_cast<const void*>(this):static_cast<const void*>(input.get()),input.get()};
    }
    void check()override {
        if(++checks>=cancel_at)throw std::runtime_error("fixture graph cancelled");
        if(input->low_memory||checks>=pressure_at)throw std::runtime_error("fixture low memory");
    }
};
template<class Body> inline void rejects(Body&& body,const char* fragment) {
    bool rejected=false;try{body();}catch(const std::exception& error){rejected=std::string(error.what()).find(fragment)!=std::string::npos;}
    require(rejected,"region graph missed the expected guarded failure");
}
inline Selection compare(RegionGraph& graph,const std::shared_ptr<Input>& input,Key seed,float angle,
                         std::array<float,4> plane={0.f,0.f,0.f,0.f},bool clipped=false) {
    Fixture baseline_source(input),cached_source(input);
    GeometryPredicate predicate(input->mesh,angle,plane,clipped);
    const auto baseline=cpu_sparse::select(baseline_source,seed,4u,&predicate);
    QueryCosts query;PredicateCosts geometry;
    auto cached=graph.select(cached_source,seed,4u,angle,plane,clipped,&query,&geometry);
    require(baseline.members==cached.members&&baseline.boundaries==cached.boundaries&&baseline.contours==cached.contours,
        "cached graph changed complete members or exact boundary/draw intervals");
    require(query.canonical_calls==0&&query.membership_members==cached.members.size()&&
        query.boundary_members==cached.members.size()&&cached_source.checks>0,
        "cached query rebuilt canonical trees or skipped fresh-source guards");
    return cached;
}
inline void indexed_contacts() {
    // Differentially exercise both orientations and every paired source edge.
    for(uint32_t orientation=0;orientation<2u;++orientation)
    for(uint32_t first_edge=0;first_edge<3u;++first_edge)
    for(uint32_t other_edge=0;other_edge<3u;++other_edge) {
        auto input=std::make_shared<Input>();input->links.assign(3u,{});
        input->links[0][first_edge]={1u,uint8_t(other_edge),orientation!=0u};
        input->links[1][other_edge]={0u,uint8_t(first_edge),orientation!=0u};
        const auto tree=[&](auto&& self,uint32_t depth)->uint32_t {
            if(!depth)return 4u;
            const auto group=uint32_t(input->groups.size());input->groups.push_back({});
            input->groups[group][3]=2u;
            for(uint32_t child=0;child<3u;++child)input->groups[group][child]=self(self,depth-1u);
            return 0x80000000u|group;
        };
        // All exterior intervals are material 4, but interior material 2 stops
        // homogeneous collapse. The two faces have unequal canonical depths.
        input->labels={tree(tree,2u),tree(tree,3u),4u};
        const Key seed{0u,first_edge==1u?5u:0u,0u,2u};
        struct Observed final:ContactObserver {
            std::array<uint32_t,2> directions{};bool coarse_fine=false;
            void root_summary(uint32_t,uint32_t,uint32_t)override{}
            void contact(const Key& from,uint32_t,const Key& to,uint32_t state,uint32_t,uint32_t,const DrawEdge&)override {
                if(from[0]!=to[0]&&state==4u){++directions.at(from[0]);coarse_fine|=from[3]!=to[3];}
            }
        } observed;
        Fixture direct_source(input),indexed_source(input);
        const auto direct=cpu_sparse::select(direct_source,seed);
        const auto indexed=cpu_sparse::select(indexed_source,seed,4u,nullptr,nullptr,&observed,true);
        require(direct.members==indexed.members&&direct.boundaries==indexed.boundaries&&direct.contours==indexed.contours,
            "indexed cross-face traversal changed exact selection");
        require(observed.directions[0]>0u&&observed.directions[1]>0u&&observed.coarse_fine,
            "cross-face fixture did not traverse both directions and a coarse/fine contact");
        RegionGraph graph(input->binding(input));Fixture source(input);graph.build(source,seed);
        for(float angle:{0.f,31.f,90.f}) {
            (void)compare(graph,input,seed,angle);
            (void)compare(graph,input,seed,angle,{1.f,0.f,0.f,-.6f},true);
        }
        // The index is geometric only: collinear source normals must still
        // participate in the ordinary angle predicate, including same-root edges.
        graph.clear();input->mesh.its.vertices[2]=Vec3f(4.f,0.f,0.f);
        Fixture collinear(input);graph.build(collinear,seed);
        for(float angle:{0.f,89.f,90.f,-1.f})(void)compare(graph,input,seed,angle);
        graph.clear();
        Fixture cancelled(input);cancelled.cancel_at=std::max(uint64_t{1},source.checks/2u);
        rejects([&]{graph.build(cancelled,seed);},"cancelled");
        require(!graph.ready()&&graph.stats().nodes==0u,"index cancellation published partial graph");
    }
}
inline void indexed_depth31() {
    auto input=std::make_shared<Input>();input->labels={0x80000000u};input->links.assign(1u,{});
    for(uint32_t depth=0;depth<31u;++depth)
        input->groups.push_back({depth==30u?2u:(0x80000000u|(depth+1u)),4u,4u,4u});
    const Key seed{0u,1u,0u,1u};Fixture direct_source(input),indexed_source(input);
    struct Observed final:ContactObserver {
        uint32_t deepest=0;
        void root_summary(uint32_t,uint32_t,uint32_t)override{}
        void contact(const Key& from,uint32_t,const Key& to,uint32_t,uint32_t,uint32_t,const DrawEdge&)override {
            deepest=std::max(deepest,std::max(from[3],to[3]));
        }
    } observed;
    const auto direct=cpu_sparse::select(direct_source,seed);
    const auto indexed=cpu_sparse::select(indexed_source,seed,4u,nullptr,nullptr,&observed,true);
    require(observed.deepest==31u&&indexed.summary_count==31u,
        "depth31 index fixture collapsed away its deepest mixed path");
    require(direct.members==indexed.members&&direct.boundaries==indexed.boundaries&&direct.contours==indexed.contours,
        "depth31 indexed intervals changed selection");
}
inline void edge_index_guards() {
    using Index=detail::PageEdgeIndex;using Edge=detail::IndexedEdge;
    const auto start=surface_paint_host_memory().stats().used_bytes;
    {
        Index index;const auto populate=[](Index::Edges& edges) {
            edges.push_back(Edge{0u,{1,0,0},0u,4u,0u});
            edges.push_back(Edge{1u,{1,0,0},4u,8u,0u});
            edges.push_back(Edge{2u,{1,0,0},8u,16u,0u});
        };
        for(uint32_t root=0;root<513u;++root)
            require(index.build(root,3u,populate,[]{})!=nullptr,"bounded index admission");
        require(!index.find(0u)&&index.find(512u),"edge index LRU retained an evicted root");
        std::vector<std::array<uint32_t,2>> spans;
        Index::query(*index.find(512u),0u,{1,0,0},2u,12u,
            [&](const Edge&,uint32_t a,uint32_t b){spans.push_back({a,b});},[]{});
        require(spans==std::vector<std::array<uint32_t,2>>{{2u,4u},{4u,8u},{8u,12u}},"coarse/fine interval query changed");
        bool populated=false;
        require(!index.build(600u,Index::limit_bytes/sizeof(Edge)+1u,[&](Index::Edges&){populated=true;},[]{})&&!populated,
            "oversized optional index exceeded its hard cap");
        require(!index.find(512u),"disabled optional index retained scratch");
    }
    {
        Index index;uint32_t checkpoints=0;
        rejects([&]{index.build(0u,128u,[](Index::Edges& edges){
            for(uint32_t i=0;i<128u;++i)edges.push_back(Edge{0u,{1,0,0},i,i+1u,0u});
        },[&]{if(++checkpoints==4u)throw std::runtime_error("index sort cancelled");});},"cancelled");
        require(!index.find(0u),"cancelled index was published");
        rejects([&]{index.build(0u,2u,[](Index::Edges& edges){
            edges.push_back(Edge{0u,{1,0,0},0u,4u,0u});edges.push_back(Edge{0u,{1,0,0},2u,5u,0u});
        },[]{});},"overlapping");
        require(!index.find(0u),"overlapping edge index was published");
    }
    {
        SurfacePaintHostMemoryScope low(1024u);Index index;bool populated=false;
        require(!index.build(0u,1024u,[&](Index::Edges&){populated=true;},[]{})&&!populated,
            "optional index allocation failure did not permit direct traversal");
        require(low.valid&&low.used_bytes==0u,"failed index allocation hid a charge");
    }
    require(surface_paint_host_memory().stats().used_bytes==start,"index scratch leaked");
}
inline void canonical_order() {
    // Independent per-level reference, including ancestor/prefix pairs and
    // all 31 supported levels. The optimized comparison must be a strict order.
    const auto old=[](const Key& a,const Key& b) {
        if(a[0]!=b[0])return a[0]<b[0];
        for(uint32_t d=0;d<std::min(a[3],b[3]);++d) {
            const auto x=(detail::path(a)>>(2u*d))&3u,y=(detail::path(b)>>(2u*d))&3u;
            if(x!=y)return x>y;
        }
        return a[3]<b[3];
    };
    uint64_t random=0x19231905abcdef01ull;
    const auto next=[&](){random^=random<<13u;random^=random>>7u;random^=random<<17u;return random;};
    for(uint32_t i=0;i<20000u;++i) {
        const auto key=[&]() {
            const auto depth=uint32_t(next()%32u);const auto path=next()&((uint64_t{1}<<(2u*depth))-1u);
            return Key{uint32_t(next()%3u),uint32_t(path),uint32_t(path>>32u),depth};
        };
        const auto a=key();auto b=i%2u?key():a;
        if(!(i%2u)) {b[3]=uint32_t(next()%(a[3]+1u));const auto path=detail::path(b)&((uint64_t{1}<<(2u*b[3]))-1u);
            b[1]=uint32_t(path);b[2]=uint32_t(path>>32u);}
        require(detail::canonical_key_less(a,b)==old(a,b)&&detail::canonical_key_less(b,a)==old(b,a)&&
            !detail::canonical_key_less(a,a),"canonical member order changed");
    }
}
inline void dense_contacts() {
    auto input=std::make_shared<Input>();
    input->labels.assign(1u,0u);input->links.assign(1u,{});input->mesh.its.indices.resize(1u);
    const auto make_tree=[&](auto&& self,uint32_t depth,uint64_t path)->uint32_t {
        if(depth==7u)return path%17u==0u?2u:4u;
        const auto group=uint32_t(input->groups.size());input->groups.push_back({});
        for(uint32_t child=0;child<4u;++child)
            input->groups[group][child]=self(self,depth+1u,path|(uint64_t(child)<<(2u*depth)));
        return 0x80000000u|group;
    };
    input->labels[0]=make_tree(make_tree,0u,0u);
    const Key seed{0u,1u<<12,0u,7u};
    RegionGraph graph(input->binding(input));Fixture source(input);
    graph.build(source,seed);
    const auto selected=compare(graph,input,seed,30.f);
    require(selected.members.size()==5841u,("dense neighbor fixture selected="+std::to_string(selected.members.size())+" reads="+std::to_string(source.child_reads)).c_str());
    require(source.child_reads<=4u*input->groups.size()+256u,
        "first hover repeatedly descended from the root for each leaf edge");
}
inline void bounded_index_capacity() {
    auto input=std::make_shared<Input>();constexpr uint32_t count=140000u;
    input->labels.assign(count,4u);input->links.assign(count,{});
    input->mesh.its.indices.assign(count,input->mesh.its.indices.front());
    for(uint32_t i=1u;i<count;++i)input->join(i-1u,1u,i,0u);
    SurfacePaintHostMemoryScope scope(128ull<<20);
    {
        Fixture source(input);RegionGraph graph(input->binding(input),32ull<<20);
        graph.build(source,{0u,0u,0u,0u},4u);
        const auto selected=graph.select(source,{0u,0u,0u,0u},4u,30.f,{},false);
        require(selected.members.size()==count&&graph.stats().cache_bytes<=(32ull<<20),
            "small-cache graph index consumed its payload budget");
    }
    require(scope.valid&&scope.used_bytes==0u,"small-cache graph quota cleanup");
}
inline void run() {
    const auto starting=surface_paint_host_memory().stats().used_bytes;
    {
        auto input=std::make_shared<Input>();RegionGraph graph(input->binding(input));Fixture build(input);
        graph.build(build,{0u,0u,0u,0u});require(graph.ready(),"complete graph was not published");
        for(float angle:{0.f,15.f,30.f,31.f,32.f,35.f,45.f,60.f,90.f})
            for(uint32_t seed:{0u,1u,2u})(void)compare(graph,input,{seed,0u,0u,0u},angle);
        const auto detour=compare(graph,input,{0u,0u,0u,0u},35.f);
        require(detour.members.size()==3u&&detour.boundaries.empty(),"angle detour became a false cached boundary");
        const auto left=compare(graph,input,{0u,0u,0u,0u},15.f);
        const auto right=compare(graph,input,{2u,0u,0u,0u},15.f);
        require(left.members!=right.members,"new seed incorrectly reused a final cached answer");
        for(float offset:{-.1f,.25f,1.5f})
            for(uint32_t seed:{0u,2u})(void)compare(graph,input,{seed,0u,0u,0u},90.f,{1.f,0.f,0.f,offset},true);
        const auto clipped=compare(graph,input,{2u,0u,0u,0u},90.f,{1.f,0.f,0.f,1.f},true);
        require(clipped.members.size()==1u&&clipped.members[0][0]==2u,"cached clipped seed exception was lost");
        const auto before=graph.stats();Fixture cancelled(input);cancelled.cancel_at=4;
        rejects([&]{(void)graph.select(cancelled,{0u,0u,0u,0u},4u,35.f,{0.f,0.f,0.f,0.f},false);},"cancelled");
        require(graph.ready()&&graph.stats().cache_bytes==before.cache_bytes,"query cancellation discarded the complete ready graph");
        (void)compare(graph,input,{1u,0u,0u,0u},45.f);
        Fixture wrong(input);wrong.wrong_identity=true;
        rejects([&]{(void)graph.select(wrong,{0u,0u,0u,0u},4u,30.f,{0.f,0.f,0.f,0.f},false);},"identity");
        input->low_memory=true;Fixture pressure(input);
        rejects([&]{(void)graph.select(pressure,{0u,0u,0u,0u},4u,30.f,{0.f,0.f,0.f,0.f},false);},"low memory");
        input->low_memory=false;(void)compare(graph,input,{0u,0u,0u,0u},60.f);
        Fixture mid_pressure(input);mid_pressure.pressure_at=6;
        rejects([&]{(void)graph.select(mid_pressure,{0u,0u,0u,0u},4u,30.f,{0.f,0.f,0.f,0.f},false);},"low memory");
        require(graph.ready(),"mid-query pressure damaged the completed graph");
        {
            SurfacePaintHostMemoryScope fresh_scope(128ull<<20);Fixture fresh(input);
            rejects([&]{(void)graph.select(fresh,{0u,0u,0u,0u},4u,30.f,{0.f,0.f,0.f,0.f},false);},"original joint Host scope");
            require(fresh_scope.valid&&fresh_scope.used_bytes==0,"old graph was hidden or released in a fresh TLS scope");
        }
        input->epoch=1;Fixture aba(input);
        rejects([&]{(void)graph.select(aba,{0u,0u,0u,0u},4u,30.f,{0.f,0.f,0.f,0.f},false);},"epoch/ABA");
        require(before.cache_bytes<=RegionGraph::cache_limit_bytes&&before.binding_checks>0&&before.source_steps>0,
            "graph cache cap or audited guard counters missing");
        graph.clear();require(!graph.ready()&&graph.stats().nodes==0&&graph.stats().contacts==0,"graph clear retained payload");
    }
    {
        auto input=std::make_shared<Input>();input->labels[0]=0x80000000u;input->groups.push_back({4u,2u,4u,4u});
        RegionGraph graph(input->binding(input));Fixture source(input);graph.build(source,{0u,0u,0u,1u});
        for(float angle:{0.f,32.f,60.f,90.f})for(float offset:{.25f,1.5f})
            (void)compare(graph,input,{0u,0u,0u,1u},angle,{1.f,0.f,0.f,-offset},true);
    }
    for(const auto depth:{17u,31u}) {
        auto input=std::make_shared<Input>();
        input->labels={0x80000000u,4u,2u};
        for(uint32_t i=0;i<depth;++i)input->groups.push_back({i+1u==depth?(depth==17u?2u:4u):(0x80000000u|(i+1u)),4u,4u,4u});
        const Key seed=depth==31u?Key{0u,0u,0u,0u}:Key{0u,1u,0u,1u};
        RegionGraph graph(input->binding(input));Fixture source(input);graph.build(source,seed);
        require(graph.ready(),"full unpredicated deep proof graph failed to build");
        if(depth==31u) {
            const auto selected=compare(graph,input,seed,31.f);
            constexpr auto d=uint32_t(detail::D);
            require(selected.members.size()==2 && selected.members[0]==seed && selected.members[1]==Key{1,0,0,0} &&
                selected.contours.size()==2 && selected.contours[0]==DrawEdge{0,0,d,d,0,0,0,0} &&
                selected.contours[1]==DrawEdge{1,0,d,d,0,0,0,0},"folded graph material/seam boundary");
            const auto limited=compare(graph,input,seed,29.f);
            require(limited.members.size()==1 && limited.members[0]==seed,"folded graph lost angle gate");
            continue;
        }
        Fixture query(input);const char* kind="canonical depth";
        rejects([&]{(void)graph.select(query,seed,4u,30.f,{0.f,0.f,0.f,0.f},false);},kind);
        Fixture baseline(input);GeometryPredicate predicate(input->mesh,30.f,{0.f,0.f,0.f,0.f},false);
        rejects([&]{(void)cpu_sparse::select(baseline,seed,4u,&predicate);},kind);
    }
    {
        auto input=std::make_shared<Input>();RegionGraph partial(input->binding(input));Fixture cancelled(input);cancelled.cancel_at=10;
        rejects([&]{partial.build(cancelled,{0u,0u,0u,0u});},"cancelled");
        require(!partial.ready()&&partial.stats().nodes==0&&partial.stats().contacts==0,"partial cancelled graph was published");
        Fixture retry(input);partial.build(retry,{0u,0u,0u,0u});(void)compare(partial,input,{0u,0u,0u,0u},32.f);
    }
    {
        auto input=std::make_shared<Input>();RegionGraph small(input->binding(input),1ull<<20);Fixture source(input);
        rejects([&]{small.build(source,{0u,0u,0u,0u});},"region graph cache cap");
        require(!small.ready()&&small.stats().peak_cache_bytes<=1ull<<20,"cache admission hid transient peak or published failure");
    }
    require(surface_paint_host_memory().stats().used_bytes==starting,"ready/cancelled/failed graph blocks did not release");
    {
        SurfacePaintHostMemoryScope joint(128ull<<20);
        auto input=std::make_shared<Input>();RegionGraph graph(input->binding(input));Fixture source(input);graph.build(source,{0u,0u,0u,0u});
        const auto old=compare(graph,input,{0u,0u,0u,0u},30.f);
        require(joint.used_bytes>graph.stats().cache_bytes,"old output and graph were not jointly charged");
        const auto reserve=joint.limit_bytes-joint.used_bytes-16u;
        surface_paint_host_memory().acquire(size_t(reserve),SurfacePaintHostMemoryKind::Scratch);
        bool denied=false;
        try{Fixture fresh(input);(void)graph.select(fresh,{1u,0u,0u,0u},4u,45.f,{0.f,0.f,0.f,0.f},false);}
        catch(const std::bad_alloc&){denied=true;}
        surface_paint_host_memory().release(size_t(reserve),SurfacePaintHostMemoryKind::Scratch);
        require(denied&&graph.ready()&&joint.valid&&joint.peak_bytes<=128ull<<20,
            "new query escaped joint 128 MiB cap or destroyed its old ready graph");
    }
    require(surface_paint_host_memory().stats().used_bytes==starting,"joint Host lifetime did not balance");
}
} // namespace Slic3r::GUI::PageHoverTest::cpu_sparse::region_graph_replay
