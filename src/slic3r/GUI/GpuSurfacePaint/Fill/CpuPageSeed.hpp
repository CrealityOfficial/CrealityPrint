#pragma once
#include "CpuSparseCore.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHierarchy.hpp"
#include "SelectionMode.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Geometry/SparseDomain.hpp"
#include <cmath>
#include <optional>

namespace Slic3r::GUI::PageFill::cpu_sparse {
struct PageHit { Key key{}; uint32_t material=0; SplitTrail trail{}; };

inline std::array<uint32_t,3> quantized_page_barycentric(const std::array<float,3>& bary)
{
    for(const auto coordinate:bary)
        detail::require(std::isfinite(coordinate) && coordinate>=-1e-4f && coordinate<=1.f+1e-4f,
            "Page hit outside finite simplex");
    detail::require(std::abs((bary[0]+bary[1]+bary[2])-1.f)<=1e-3f,"Page hit simplex sum");
    std::array<uint32_t,3> local{};
    detail::require(gpu_paint_sparse_quantize_lookup_barycentric(bary,local),"Page hit quantization");
    return local;
}

// The order at a midpoint and the rotations for children 2 and 3 match the fragment lookup.
inline uint32_t descend_page_barycentric(std::array<uint32_t,3>& local)
{
    constexpr uint32_t d=kGpuPaintSparseLookupBarycentricDenominator;
    const auto [a,b,c]=local;
    if (a>=d-a) { local={a-(d-a),b*2u,c*2u}; return 0u; }
    if (b>=d-b) { local={a*2u,b-(d-b),c*2u}; return 1u; }
    if (c>=d-c) { local={b*2u,c-(d-c),a*2u}; return 2u; }
    local={d-c*2u,d-a*2u,d-b*2u};
    return 3u;
}

inline uint32_t descend_page_barycentric(std::array<uint32_t,3>& local,SurfacePaintSubdivision split)
{
    if(split==SurfacePaintSubdivision::Red)return descend_page_barycentric(local);
    SurfacePaintRationalBarycentric point{{local[0],local[1],local[2]},kGpuPaintSparseLookupBarycentricDenominator};
    SurfacePaintChild child;
    detail::require(surface_paint_subdivision_select_child(split,point,child,point),"invalid adaptive hit");
    for(size_t i=0;i<3;++i)local[i]=uint32_t(point.numerator[i]);
    return uint32_t(child);
}

inline bool page_seed_contains(const Key& seed,uint32_t root,const std::array<float,3>& bary,const SplitTrail& trail={})
{
    if(seed[0]!=root || seed[3]>31u)return false;
    auto local=quantized_page_barycentric(bary);
    for(unsigned depth=0;depth<seed[3];++depth)
        if(descend_page_barycentric(local,trail.at(depth))!=((detail::path(seed)>>(2u*depth))&3u))return false;
    return true;
}

template<class Selected>
inline SurfacePaintSubdivision frozen_parent_split(const Selected& selected,const Key& parent)
{
    const auto& ancestors=selected.ancestors;
    const auto it=std::lower_bound(ancestors.begin(),ancestors.end(),parent,
        [](const auto& entry,const Key& key){return detail::canonical_key_less(entry.key,key);});
    return it!=ancestors.end() && it->key==parent?it->split:SurfacePaintSubdivision::Red;
}

template<class Selected>
inline detail::Triangle frozen_member_triangle(const Selected& selected,const Key& member)
{
    detail::require(member[3]<=31u,"invalid frozen member depth");
    auto triangle=detail::Root;
    Key parent{member[0],0,0,0};
    for(unsigned depth=0;depth<member[3];++depth) {
        const auto child=uint32_t((detail::path(member)>>(2*depth))&3u);
        triangle=detail::child_triangle(triangle,child,frozen_parent_split(selected,parent));
        parent[1+depth/16]|=child<<(2*(depth%16));++parent[3];
    }
    return triangle;
}

template<class Selected>
inline std::optional<Key> frozen_selection_member(const Selected& selected,uint32_t root,const std::array<float,3>& bary)
{
    const auto& members=selected.members;
    if(members.empty())return std::nullopt;
    auto local=quantized_page_barycentric(bary);
    Key lookup{root,0,0,0};
    for(unsigned depth=0;depth<31;++depth) {
        const auto child=descend_page_barycentric(local,frozen_parent_split(selected,lookup));
        lookup[1+depth/16]|=child<<(2*(depth%16));++lookup[3];
    }
    const auto after=std::upper_bound(members.begin(),members.end(),lookup,detail::canonical_key_less);
    if(after==members.begin())return std::nullopt;
    const auto& key=*std::prev(after);
    const auto mask=(uint64_t(1)<<(2*key[3]))-1;
    return key[0]==root && (detail::path(lookup)&mask)==detail::path(key)?std::optional<Key>(key):std::nullopt;
}

inline void append_ancestors(Selection& selection,const Key& key,const SplitTrail& trail,unsigned first=0)
{
    for(unsigned depth=first;depth<key[3];++depth) {
        const auto split=trail.at(depth);
        if(split==SurfacePaintSubdivision::Red)continue;
        const auto prefix=detail::path(key)&((uint64_t(1)<<(2*depth))-1);
        selection.ancestors.push_back({{key[0],uint32_t(prefix),uint32_t(prefix>>32),depth},split});
    }
}

// Members are sorted in DFS order. Ancestors shared with the preceding
// member have already been emitted, including their first diverging parent.
inline void freeze_membership(Source& source,Selection& selection) {
    for(size_t i=0;i<selection.members.size();++i) {
        source.geometry_step();
        const auto& key=selection.members[i];
        unsigned first=0;
        if(i && selection.members[i-1][0]==key[0]) {
            const auto& previous=selection.members[i-1];
            const auto differences=detail::path(previous)^detail::path(key);
            while(first<std::min(key[3],previous[3])) {
                if((differences>>(2*first++))&3u)break;
            }
        }
        if(first<key[3])append_ancestors(selection,key,detail::trail(source,key),first);
    }
}

// Physical leaf only. The selection caller may coalesce homogeneous ancestors.
inline PageHit page_hit(Source& source,uint32_t root,const std::array<float,3>& bary)
{
    source.check();
    detail::require(root<source.facets(),"Page hit root out of range");
    auto local=quantized_page_barycentric(bary);
    PageHit result; result.key[0]=root;
    uint32_t token=source.root_token(root);
    for(uint32_t depth=0u;;++depth) {
        source.check();
        if(token<=kSurfacePaintMaterialCount) {result.material=token;return result;}
        detail::require((token&0x80000000u)!=0u && depth<31u,"Page hit unresolved mixed depth");
        const auto children=source.children(token&0x7fffffffu);
        const auto split=detail::row_split(children);
        result.trail.set(depth,split);
        const uint32_t child=descend_page_barycentric(local,split);
        token=children[child];
        if(depth<16u)result.key[1]|=child<<(depth*2u);
        else result.key[2]|=child<<((depth-16u)*2u);
        result.key[3]=depth+1u;
    }
}

// Triangle mode keeps the physical leaf even when its siblings share a color.
// Its three complete edges are clipped by the ordinary contour renderer; there
// is no adjacency traversal, subtree summary, or clip-driven subdivision.
inline Selection physical_leaf_selection(const PageHit& hit)
{
    detail::require(hit.material<=kSurfacePaintMaterialCount,"Page leaf material invalid");
    const auto triangle=detail::triangle(hit.key,hit.trail);
    Selection selected;selected.members.push_back(hit.key);
    append_ancestors(selected,hit.key,hit.trail);
    selected.boundaries.reserve(3u);selected.contours.reserve(3u);
    for(uint32_t edge=0u;edge<3u;++edge) {
        const auto& a=triangle[edge];const auto& b=triangle[(edge+1u)%3u];
        selected.boundaries.push_back({hit.key[0],hit.key[1],hit.key[2],hit.key[3],
            edge,0u,uint32_t(detail::D),UINT32_MAX});
        selected.contours.push_back(detail::draw_edge(hit.key[0],a,b));
    }
    return selected;
}
}
