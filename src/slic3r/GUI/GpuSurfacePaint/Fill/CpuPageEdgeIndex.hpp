#pragma once
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <stdexcept>
#include <numeric>
#include <tuple>

namespace Slic3r::GUI::PageFill::cpu_sparse::detail {

using Point = std::array<int64_t, 2>;
constexpr int64_t D = int64_t{1} << 31;

// The simplex bounds the determinant by D squared. A canonical primitive
// direction identifies oblique and inherited edges independently of depth.
struct Line {
    int64_t dx=0,dy=0,constant=0;
    auto order() const {
        const unsigned family=dx==0?0u:dy==0?1u:dy==-dx?2u:3u;
        return std::make_tuple(family,dx,dy,dx==0?-constant:constant);
    }
    bool operator<(const Line& other) const {return order()<other.order();}
    bool operator==(const Line& other) const {return dx==other.dx && dy==other.dy && constant==other.constant;}
    int64_t at(Point p) const {return dx*p[1]-dy*p[0]-constant;}
    uint32_t axis() const {return dx==0?1u:0u;}
};
inline Line line(Point a, Point b) {
    auto dx=b[0]-a[0],dy=b[1]-a[1];
    const auto divisor=std::gcd(dx,dy);
    if(!divisor)throw std::runtime_error("degenerate contact edge");
    dx/=divisor;dy/=divisor;
    if(dx<0 || (!dx && dy<0)){dx=-dx;dy=-dy;}
    return {dx,dy,dx*a[1]-dy*a[0]};
}
inline std::array<uint32_t,8> draw_edge(uint32_t root,Point a,Point b) {
    if(b<a)std::swap(a,b);
    return {root,uint32_t(a[0]),uint32_t(a[1]),uint32_t(b[0]),uint32_t(b[1]),0,0,0};
}
// Exact edge intervals of canonical leaves in one source face. Opposite sides
// of a line are separate sorted lists, including coarse/fine contacts.
struct IndexedEdge {
    uint64_t path=0;
    Line line;
    uint32_t lo=0,hi=0,tag=0;
    uint32_t kind()const noexcept{return tag>>12u;}
    uint32_t depth()const noexcept{return tag&31u;}
    uint32_t state()const noexcept{return (tag>>5u)&127u;}
};
static_assert(sizeof(IndexedEdge)==48u);

class PageEdgeIndex {
public:
    using Edges=SurfacePaintHostVector<IndexedEdge>;
    static constexpr uint64_t limit_bytes=64ull<<20;

    explicit PageEdgeIndex(uint64_t budget=limit_bytes):m_limit(std::min(budget,limit_bytes)){}

    const Edges* find(uint32_t root) {
        if(m_disabled || m_bytes==0u)return nullptr;
        if(m_latest && m_latest->root==root){m_latest->used=++m_clock;return &m_latest->edges;}
        for(auto& slot:m_slots)if(slot.root==root){m_latest=&slot;slot.used=++m_clock;return &slot.edges;}
        return nullptr;
    }
    struct NoOptionalScratch {bool operator()() const noexcept{return false;}};
    template<class Build,class Check,class ReleaseOptional=NoOptionalScratch>
    const Edges* build(uint32_t root,uint64_t count,Build&& populate,Check&& check,ReleaseOptional release_optional={}) {
        if(m_disabled)return nullptr;
        if(count>m_limit/sizeof(IndexedEdge) || count*sizeof(IndexedEdge)+32u>m_limit) {
            disable();return nullptr;
        }
        const auto bytes=count*sizeof(IndexedEdge)+32u;
        Slot* target=nullptr;
        while(!target || m_bytes>m_limit-bytes) {
            Slot* oldest=&m_slots[0];
            for(auto& slot:m_slots) {
                if(slot.root==UINT32_MAX && !target)target=&slot;
                if(slot.root!=UINT32_MAX && (oldest->root==UINT32_MAX || slot.used<oldest->used))oldest=&slot;
            }
            if(target && m_bytes<=m_limit-bytes)break;
            clear(*oldest);target=oldest;
        }
        Edges edges;
        try {edges.reserve(size_t(count));}
        catch(const std::bad_alloc&) {
            // Preserve the existing index before retaining optional candidates.
            // Capacity policy and the bounded DFS fallback remain unchanged.
            if(!release_optional()){disable();return nullptr;}
            try {edges.reserve(size_t(count));}
            catch(const std::bad_alloc&){disable();return nullptr;}
        }
        if(uint64_t(edges.capacity())*sizeof(IndexedEdge)+32u>m_limit-m_bytes) {
            disable();return nullptr;
        }
        check();populate(edges);
        if(edges.size()!=count)throw std::runtime_error("Page edge index canonical leaf count changed");
        // Comparisons only read POD records. Bound cancellation latency by 64
        // comparisons instead of a virtual request check at every comparison.
        uint32_t comparisons=0;check();
        std::sort(edges.begin(),edges.end(),[&](const IndexedEdge& a,const IndexedEdge& b) {
            if((++comparisons&63u)==0u)check();
            if(a.kind()!=b.kind())return a.kind()<b.kind();
            if(!(a.line==b.line))return a.line<b.line;
            return a.lo<b.lo;
        });
        for(size_t i=1;i<edges.size();++i) {
            if((i&63u)==0u)check();const auto& a=edges[i-1];const auto& b=edges[i];
            if(a.kind()==b.kind() && a.line==b.line && a.hi>b.lo)
                throw std::runtime_error("Page edge index overlapping intervals");
        }
        check();target->edges=std::move(edges);target->root=root;target->used=++m_clock;
        m_bytes+=uint64_t(target->edges.capacity())*sizeof(IndexedEdge)+32u;m_latest=target;
        return &target->edges;
    }
    template<class Emit,class Check>
    static void query(const Edges& edges,uint32_t kind,const Line& line,uint32_t lo,uint32_t hi,
                      Emit&& emit,Check&& check) {
        check(); // At most 22 POD comparisons under the 64 MiB index cap.
        const auto begin=std::lower_bound(edges.begin(),edges.end(),lo,[&](const IndexedEdge& edge,uint32_t value) {
            if(edge.kind()!=kind)return edge.kind()<kind;
            if(!(edge.line==line))return edge.line<line;
            return edge.hi<=value;
        });
        for(auto it=begin;it!=edges.end() && it->kind()==kind && it->line==line && it->lo<hi;++it) {
            check();emit(*it,std::max(lo,it->lo),std::min(hi,it->hi));
        }
    }
private:
    uint64_t m_limit;
    struct Slot {uint32_t root=UINT32_MAX;uint64_t used=0;Edges edges;};
    void clear(Slot& slot) {
        if(slot.root!=UINT32_MAX)m_bytes-=uint64_t(slot.edges.capacity())*sizeof(IndexedEdge)+32u;
        Edges{}.swap(slot.edges);slot.root=UINT32_MAX;slot.used=0;m_latest=nullptr;
    }
    void disable(){for(auto& slot:m_slots)clear(slot);m_disabled=true;}
    std::array<Slot,512u> m_slots;
    Slot* m_latest=nullptr;
    uint64_t m_bytes=0,m_clock=0;
    bool m_disabled=false;
};
} // namespace Slic3r::GUI::PageFill::cpu_sparse::detail
