#pragma once
#include "CpuSparseCore.hpp"

namespace Slic3r::GUI::PageFill::cpu_sparse {
// A deterministic graph-capacity failure applies to its complete same-material
// component. A filtered exact result proves membership only for its own cells;
// never generalize that proof to an entire material, root, or model.
class CapacityMemo {
    struct Range { uint64_t lo,hi;uint32_t root; };
    SourceCacheIdentity m_source;
    Key m_seed;
    uint32_t m_material;
    PagedVector<Range> m_ranges;
    static bool interval(const Key& key,Range& value) {
        if(key[3]>31u || (detail::path(key)>>(2u*key[3]))!=0u)return false;
        uint64_t path=detail::path(key);
        path=(path<<32u)|(path>>32u);
        path=((path&0x0000ffff0000ffffull)<<16u)|((path&0xffff0000ffff0000ull)>>16u);
        path=((path&0x00ff00ff00ff00ffull)<<8u)|((path&0xff00ff00ff00ff00ull)>>8u);
        path=((path&0x0f0f0f0f0f0f0f0full)<<4u)|((path&0xf0f0f0f0f0f0f0f0ull)>>4u);
        path=((path&0x3333333333333333ull)<<2u)|((path&0xccccccccccccccccull)>>2u);
        const uint64_t lo=path>>2u;
        const uint64_t suffix=(uint64_t{1}<<(62u-2u*key[3]))-1u;
        value={lo,lo|suffix,key[0]};return true;
    }
public:
    static constexpr uint64_t limit_bytes=16ull<<20;
    CapacityMemo(SourceCacheIdentity source,const Key& seed,uint32_t material)
        :m_source(source),m_seed(seed),m_material(material){}
    bool matches(Source& source,const Key& seed,uint32_t material)const {
        if(!(m_source==source.cache_identity())||material!=m_material)return false;
        if(seed==m_seed)return true;
        Range wanted;if(!interval(seed,wanted))return false;
        const auto after=std::upper_bound(m_ranges.begin(),m_ranges.end(),wanted,[](const Range& a,const Range& b) {
            return a.root!=b.root?a.root<b.root:a.lo<b.lo;
        });
        if(after==m_ranges.begin())return false;
        const auto& candidate=*std::prev(after);
        return candidate.root==wanted.root&&candidate.lo<=wanted.lo&&candidate.hi>=wanted.hi;
    }
    uint64_t bytes()const noexcept{return m_ranges.retained_bytes();}
    size_t ranges()const noexcept{return m_ranges.size();}
    template<class Check>void remember(const Selection& selected,Check&& check) {
        m_ranges.clear();
        // Traverse each root in ascending dyadic order without a full sort/copy.
        // Selection's canonical order is root-ascending and child-descending.
        for(size_t begin=0;begin<selected.members.size();) {
            check();size_t end=begin+1u;
            while(end<selected.members.size()&&selected.members[end][0]==selected.members[begin][0]) {
                if((end&255u)==0u)check();++end;
            }
            for(size_t i=end;i>begin;) {
                --i;if((i&255u)==0u)check();Range current;
                detail::require(interval(selected.members[i],current),"capacity memo invalid canonical member");
                if(!m_ranges.empty()) {
                    auto& previous=m_ranges.back();
                    detail::require(previous.root<current.root || (previous.root==current.root&&previous.hi<current.lo),
                        "capacity memo requires disjoint canonical order");
                    if(previous.root==current.root&&previous.hi+1u==current.lo){previous.hi=current.hi;continue;}
                }
                // Fixed blocks avoid an old/new full-array peak. Reserve room
                // for the next payload block plus directory growth/control.
                if(m_ranges.size()==m_ranges.capacity()&&bytes()+1024u*sizeof(Range)+65536u>limit_bytes)return;
                m_ranges.push_back(current);
                detail::require(bytes()<=limit_bytes,"capacity memo byte cap");
            }
            begin=end;
        }
        check();
    }
};
}
