#pragma once
#include "../hierarchy/CpuPageRegionGraphReplay.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Fill/CpuPageCapacityMemo.hpp"

inline void fill_query_reuse_guards()
{
    namespace cpu=Slic3r::GUI::PageFill::cpu_sparse;
    namespace fixture=Slic3r::GUI::PageHoverTest::cpu_sparse::region_graph_replay;
    using Slic3r::SurfacePaintHostMemoryScope;
    const auto before=Slic3r::surface_paint_host_memory().stats().used_bytes;
    {
        SurfacePaintHostMemoryScope scope(128ull<<20);
        auto input=std::make_shared<fixture::Input>();
        struct Source final:cpu::Source {
            fixture::Fixture inner;uint64_t generation=0;
            explicit Source(std::shared_ptr<fixture::Input> input):inner(std::move(input)){}
            uint32_t facets()const override{return inner.facets();}
            uint32_t group_count()const override{return inner.group_count();}
            uint32_t root_token(uint32_t root)override{return inner.root_token(root);}
            std::array<uint32_t,4> children(uint32_t group)override{return inner.children(group);}
            cpu::Link neighbor(uint32_t root,uint32_t edge)override{return inner.neighbor(root,edge);}
            void check()override{inner.check();}
            void reset_tokens()override{++generation;}
            uint64_t token_generation()const noexcept override{return generation;}
            cpu::SourceCacheIdentity cache_identity()const noexcept override{return inner.cache_identity();}
        } source(input),other(input);
        cpu::detail::TraversalWorkspace workspace(source,true);
        const auto first=cpu::select(source,{0u,0u,0u,0u},4u,nullptr,nullptr,nullptr,true,false,
            cpu::detail::PageEdgeIndex::limit_bytes,&workspace);
        const auto repeated=cpu::select(source,{1u,0u,0u,0u},4u,nullptr,nullptr,nullptr,true,false,
            cpu::detail::PageEdgeIndex::limit_bytes,&workspace);
        fixture::require(first.members==repeated.members,"reused scratch changed exact membership");
        const auto run=[&](cpu::Source& s){return cpu::select(s,{0u,0u,0u,0u},4u,nullptr,nullptr,nullptr,true,false,
            cpu::detail::PageEdgeIndex::limit_bytes,&workspace);};
        fixture::rejects([&]{run(other);},"Source/handle generation");
        source.inner.wrong_identity=true;
        fixture::rejects([&]{run(source);},"Source/handle generation");source.inner.wrong_identity=false;
        source.reset_tokens();fixture::rejects([&]{run(source);},"Source/handle generation");

        cpu::Selection selected;selected.members={{0u,3u,0u,1u},{0u,2u,0u,1u},{0u,0u,0u,1u},{1u,0u,0u,0u}};
        cpu::CapacityMemo memo(source.cache_identity(),{0u,0u,0u,1u},4u);
        memo.remember(selected,[]{});
        fixture::require(memo.matches(source,{0u,2u,0u,1u},4u)&&memo.matches(source,{0u,2u,0u,2u},4u)&&
            !memo.matches(source,{0u,1u,0u,1u},4u)&&!memo.matches(source,{0u,0u,0u,0u},4u)&&
            !memo.matches(source,{2u,0u,0u,0u},4u)&&!memo.matches(source,{1u,0u,0u,0u},3u),
            "capacity intervals overgeneralized a component proof");
        source.inner.wrong_identity=true;
        fixture::require(!memo.matches(source,{1u,0u,0u,0u},4u),"capacity memo ignored source identity");
    }
    {
        SurfacePaintHostMemoryScope scope(128ull<<20);
        auto input=std::make_shared<fixture::Input>();fixture::Fixture source(input);
        cpu::Selection selected;
        // Alternating depth-11 addresses cannot coalesce; exceed the memo's
        // fixed cap without changing query correctness or the source tree.
        const auto key=[](uint32_t rank){
            uint32_t path=0;
            for(uint32_t d=0;d<11u;++d)path|=((rank>>(2u*(10u-d)))&3u)<<(2u*d);
            return cpu::Key{0u,path,0u,11u};
        };
        for(uint32_t i=900000u;i>0u;--i)selected.members.push_back(key(2u*(i-1u)));
        cpu::CapacityMemo memo(source.cache_identity(),key(1799998u),4u);
        memo.remember(selected,[]{});
        fixture::require(memo.bytes()<=cpu::CapacityMemo::limit_bytes&&memo.ranges()<selected.members.size()&&
            memo.matches(source,key(0u),4u)&&!memo.matches(source,key(1u),4u),
            "bounded partial memo lost exact membership or exceeded its byte cap");
        fixture::require(scope.valid&&scope.peak_bytes<=scope.limit_bytes,"capacity memo bypassed joint quota");
    }
    fixture::require(Slic3r::surface_paint_host_memory().stats().used_bytes==before,"query reuse leaked storage");
}
