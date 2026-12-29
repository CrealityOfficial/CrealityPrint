#pragma once
#include "CpuPageFillLimits.hpp"
#include "CpuPageFillRegion.hpp"
#include "CpuPageSeed.hpp"
#include "CpuPageSmartFill.hpp"
#include <iterator>
#include <type_traits>

namespace Slic3r::GUI::PageFill::cpu_sparse {
struct FillBatchSeed { uint32_t root=UINT32_MAX; std::array<float,3> bary{}; };
struct FillBatchStats {
    uint64_t seeds=0,queries=0,covered_seeds=0,noop_seeds=0,selected=0;
    uint64_t visited_members=0,discovered_members=0; // Current component; sampled every 256 members.
    uint32_t seed_root=UINT32_MAX,seed_depth=0,seed_material=UINT32_MAX;
    const char* phase="admission";
};
namespace fill_batch_detail {
constexpr uint64_t host_limit=kFillHostLimitBytes;
// Covers this producer's bounded stack/control storage in addition to the
// caller's source, history and worker controls already charged to its scope.
struct ControlCharge {
    static constexpr uint64_t bytes=8192u;
    ControlCharge(){surface_paint_host_memory().acquire(bytes,SurfacePaintHostMemoryKind::Scratch);}
    ~ControlCharge(){surface_paint_host_memory().release(bytes,SurfacePaintHostMemoryKind::Scratch);}
    ControlCharge(const ControlCharge&)=delete;
    ControlCharge& operator=(const ControlCharge&)=delete;
};
template<class Check> struct CheckedSource final : Source {
    Source& source;Check& validate;FillBatchStats& stats;
    CheckedSource(Source& source,Check& validate,FillBatchStats& stats):source(source),validate(validate),stats(stats){}
    void member_progress(uint64_t visited,uint64_t discovered)override {
        stats.visited_members=visited;stats.discovered_members=discovered;
    }
    uint32_t facets()const override{return source.facets();}
    uint32_t group_count()const override{return source.group_count();}
    uint32_t root_token(uint32_t root)override{return source.root_token(root);}
    std::array<uint32_t,4> children(uint32_t group)override{return source.children(group);}
    Link neighbor(uint32_t root,uint32_t edge)override{return source.neighbor(root,edge);}
    void release_query_storage()override{validate();source.release_query_storage();}
    void reset_tokens()override{validate();source.reset_tokens();}
    void check()override{validate();source.check();}
    void step()override{validate();source.step();}
    void geometry_step()override{validate();source.geometry_step();}
    SourceCacheIdentity cache_identity()const noexcept override{return source.cache_identity();}
    uint64_t token_generation()const noexcept override{return source.token_generation();}
};
inline uint32_t summary(Source& source,uint32_t token,uint32_t depth) {
    source.step();detail::require(depth<=31u,"Page batch seed depth");
    if(token<=kSurfacePaintMaterialCount)return token;
    detail::require((token&0x80000000u)!=0u&&(token&0x7fffffffu)<source.group_count(),
        "Page batch seed group unavailable");
    const auto children=source.children(token&0x7fffffffu);
    const auto material=summary(source,children[0],depth+1u);
    if(material==UINT32_MAX)return material;
    for(size_t i=1;i<surface_paint_subdivision_child_count(detail::row_split(children));++i)
        if(summary(source,children[i],depth+1u)!=material)return UINT32_MAX;
    return material;
}
inline Key canonical_seed(Source& source,const PageHit& physical) {
    Key key{physical.key[0],0u,0u,0u};auto token=source.root_token(key[0]);
    for(uint32_t depth=0u;;++depth) {
        const auto material=summary(source,token,depth);
        if(material!=UINT32_MAX) {
            detail::require(material==physical.material,"Page batch canonical/physical material differs");
            return key;
        }
        detail::require(depth<physical.key[3],"Page batch seed normalization did not terminate");
        const auto child=uint32_t((detail::path(physical.key)>>(2u*depth))&3u);
        const auto path=detail::path(key)|(uint64_t(child)<<(2u*depth));
        key={key[0],uint32_t(path),uint32_t(path>>32u),depth+1u};
        token=source.children(token&0x7fffffffu)[child];
    }
}
inline bool key_less(const Key& a,const Key& b) {
    if(a[0]!=b[0])return a[0]<b[0];
    for(uint32_t depth=0u;depth<std::min(a[3],b[3]);++depth) {
        const auto x=(detail::path(a)>>(2u*depth))&3u,y=(detail::path(b)>>(2u*depth))&3u;
        if(x!=y)return x<y;
    }
    return a[3]<b[3];
}
inline bool contains(const Key& ancestor,const Key& key) {
    if(ancestor[0]!=key[0]||ancestor[3]>key[3])return false;
    const uint64_t mask=ancestor[3]==0u?0u:(uint64_t(1u)<<(2u*ancestor[3]))-1u;
    return (detail::path(key)&mask)==detail::path(ancestor);
}
}

template<class GetSeed,class Check>
std::shared_ptr<GpuPaintRegionEdit> build_fill_batch(Source& source,size_t seed_count,GetSeed&& get_seed,
    uint32_t target,const SurfacePaintRevision& revision,const Predicate* predicate,
    FillBatchStats& stats,Check&& check,SelectionMode mode=SelectionMode::Connected,
    const TriangleMesh* geometry=nullptr,const SmartFillParameters* smart_fill=nullptr)
{
    auto* scope=surface_paint_host_memory_scope();
    detail::require(scope&&scope->valid&&scope->limit_bytes<=fill_batch_detail::host_limit,
        "Page batch requires caller's bounded Host scope");
    detail::require(seed_count!=0u&&surface_paint_state_code_is_valid(target),"Page batch invalid frozen intent");
    detail::require(mode==SelectionMode::Connected||mode==SelectionMode::Triangle||
        mode==SelectionMode::SmartFill,"Page batch invalid selection mode");
    fill_batch_detail::ControlCharge controls;
    fill_batch_detail::CheckedSource<std::remove_reference_t<Check>> current(source,check,stats);
    current.check();stats={};stats.seeds=seed_count;stats.phase="selection";
    Selection aggregate;
    if(mode==SelectionMode::SmartFill) {
        detail::require(geometry&&smart_fill&&predicate,"Page smart fill parameters unavailable");
        // The caller supplies the same frozen geometric predicate used by hover.
        aggregate=select_smart_fill(current,*geometry,*smart_fill,*predicate,
            seed_count,[&](size_t i){return get_seed(i).root;},true);
        stats.queries=1u;
    }
    std::unordered_set<Key,detail::KeyHash,std::equal_to<Key>,detail::Allocator<Key>> physical_leaves;
    uint64_t comparisons=0u;
    const auto compare=[&](const Key& a,const Key& b) {
        if((comparisons++&4095u)==0u)current.check();
        return fill_batch_detail::key_less(a,b);
    };
    for(size_t index=0u;mode!=SelectionMode::SmartFill&&index<seed_count;++index) {
        current.check();const FillBatchSeed seed=get_seed(index);current.check();
        stats.phase="seed";stats.seed_root=seed.root;stats.visited_members=stats.discovered_members=0;
        const auto physical=page_hit(current,seed.root,seed.bary);
        stats.seed_depth=physical.key[3];stats.seed_material=physical.material;
        if(physical.material==target){++stats.noop_seeds;continue;}
        if(mode==SelectionMode::Triangle) {
            if(physical_leaves.find(physical.key)!=physical_leaves.end()) {++stats.covered_seeds;continue;}
            detail::require(aggregate.members.size()<kGpuPaintRegionMaxSelectedCells,
                "Page batch output cell limit");
            physical_leaves.insert(physical.key);aggregate.members.push_back(physical.key);++stats.queries;
            continue;
        }
        // A retained canonical ancestor also covers redundant physical leaves;
        // jitter inside it needs no second homogeneous-subtree proof.
        auto after=std::upper_bound(aggregate.members.begin(),aggregate.members.end(),physical.key,compare);
        if(after!=aggregate.members.begin()&&fill_batch_detail::contains(*std::prev(after),physical.key)) {
            ++stats.covered_seeds;continue;
        }
        stats.phase="canonical_seed";
        const auto canonical=fill_batch_detail::canonical_seed(current,physical);
        ++stats.queries;
        {
            // Click needs no contours or second boundary pass. Its smaller index
            // leaves room for Page source and exact shared membership.
            stats.phase="selection";
            auto selected=select(current,canonical,physical.material,predicate,nullptr,nullptr,true,true,16ull<<20);
            detail::require(!selected.members.empty(),"Page batch incomplete component");
            SurfacePaintHostVector<Boundary>().swap(selected.boundaries);
            SurfacePaintHostVector<DrawEdge>().swap(selected.contours);
            detail::require(selected.members.size()<=kGpuPaintRegionMaxSelectedCells&&
                aggregate.members.size()<=kGpuPaintRegionMaxSelectedCells-selected.members.size(),
                "Page batch output cell limit");
            if(aggregate.members.empty())aggregate.members=std::move(selected.members);
            else aggregate.members.insert(aggregate.members.end(),selected.members.begin(),selected.members.end());
        }
        std::sort(aggregate.members.begin(),aggregate.members.end(),compare);
        aggregate.members.erase(std::unique(aggregate.members.begin(),aggregate.members.end(),[&](const Key& a,const Key& b){
            if((comparisons++&4095u)==0u)current.check();return a==b;
        }),aggregate.members.end());
        current.check();
    }
    stats.selected=aggregate.members.size();current.check();
    // Logical keys outlive query-local handles. Retire those handles before the
    // RegionCells adapter reserves its output; source/version checks stay live.
    current.release_query_storage();current.check();
    if(aggregate.members.empty()) {
        auto result=std::make_shared<ChargedFillRegion>(sizeof(ChargedFillRegion)+256u);
        result->base_revision=revision;current.check();return result;
    }
    // Target-colored components were excluded before traversal. The single
    // transfer helper therefore emits every retained key, including mixed sources.
    const uint32_t non_target_material=target==0u?1u:0u;stats.phase="member_adapter";
    return make_fill_region(aggregate,non_target_material,target,current.facets(),revision,
        scope->used_bytes,[&]{current.check();},&aggregate.members);
}
}
