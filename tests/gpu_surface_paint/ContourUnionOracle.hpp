#pragma once
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include <algorithm>
#include <array>
#include <numeric>
#include <stdexcept>

namespace contour_oracle {
inline void hash_word(uint64_t& hash,uint64_t word,unsigned bytes) {
    for(unsigned i=0;i<bytes;++i){hash^=uint8_t(word>>(8*i));hash*=1099511628211ull;}
}

// The source simplex bounds both products and their difference by D squared.
template<class Edge> std::array<int64_t,4> line(const Edge& e) {
    const int64_t x=e[1],y=e[2],u=e[3],v=e[4];
    if(x+y>(int64_t{1}<<31) || u+v>(int64_t{1}<<31) || (x==u && y==v))
        throw std::runtime_error("invalid reference contour endpoints");
    if(x==u)return {e[0],0,1,-x};
    if(y==v)return {e[0],1,0,y};
    if(x+y==u+v)return {e[0],1,-1,x+y};
    const auto step=std::gcd(u-x,v-y)*(u>x?1:-1);
    const auto dx=(u-x)/step,dy=(v-y)/step;
    return {e[0],dx,dy,dx*y-dy*x};
}
}

// Compare the historical red-only fixture in its original wire order.
template<class Edges> uint64_t historical_red_contour_hash(const Edges& edges) {
    uint64_t hash=1469598103934665603ull;
    for(const auto& e:edges) {
        const auto line=contour_oracle::line(e);
        const unsigned type=line[1]==0?0u:(line[2]==0?1u:2u);
        if(type==2u && (line[1]!=1 || line[2]!=-1))
            throw std::runtime_error("historical contour outside red geometry");
        const auto first=e[type==0?2:1],second=e[type==0?4:3];
        const uint32_t constant=uint32_t(type==0?-line[3]:line[3]);
        for(const auto word:std::array<uint32_t,8>{e[0],type,constant,std::min(first,second),std::max(first,second),0,0,0})
            contour_oracle::hash_word(hash,word,4);
    }
    return hash;
}

// Independent event sweep over exact endpoint geometry. Sort indices to keep
// both events per segment within the reference budget on the pinned large asset.
template<class Edges> uint64_t contour_union_hash(const Edges& edges) {
    Slic3r::SurfacePaintHostMemoryScope reference_scope(192ull<<20);
    if(edges.size()>UINT32_MAX/2)throw std::runtime_error("reference contour event capacity");
    Slic3r::SurfacePaintHostVector<uint32_t> events(edges.size()*2u);
    std::iota(events.begin(),events.end(),0u);
    const auto point=[&](uint32_t event) {
        const auto& edge=edges[event/2];
        const auto line=contour_oracle::line(edge);
        const unsigned axis=line[1]==0?2:1;
        const uint32_t x=edge[axis],y=edge[axis+2];
        return std::array<int64_t,5>{line[0],line[1],line[2],line[3],(event&1)?std::max(x,y):std::min(x,y)};
    };
    std::sort(events.begin(),events.end(),[&](uint32_t a,uint32_t b){return point(a)<point(b);});
    uint64_t hash=1469598103934665603ull;
    int64_t active=0,begin=0;
    for(size_t i=0;i<events.size();) {
        const auto key=point(events[i]);int64_t delta=0;
        do {delta+=(events[i++]&1)?-1:1;} while(i<events.size() && point(events[i])==key);
        const auto next=active+delta;
        if(next<0)throw std::runtime_error("negative reference interval coverage");
        if(active==0 && next>0)begin=key[4];
        if(active>0 && next==0) {
            for(unsigned field=0;field<4;++field)contour_oracle::hash_word(hash,uint64_t(key[field]),8);
            contour_oracle::hash_word(hash,uint64_t(begin),8);
            contour_oracle::hash_word(hash,uint64_t(key[4]),8);
        }
        active=next;
    }
    if(active)throw std::runtime_error("unterminated reference interval coverage");
    return hash;
}
