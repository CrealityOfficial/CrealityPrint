#pragma once
#include "CpuPageEdgeIndex.hpp"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stdexcept>

namespace Slic3r::GUI::PageFill {
struct ContourLimits {
    static constexpr uint64_t edge_bytes = 8u * sizeof(uint32_t);
    static constexpr uint64_t data_bytes = 512ull << 20;
    static constexpr uint64_t chunk_bytes = 16ull << 20;
    static constexpr size_t max_chunks = data_bytes / chunk_bytes;
    // Raw boundary + draw records and vector-growth overlap remain charged.
    static constexpr uint64_t hover_host_bytes = 2ull << 30;
};

inline uint64_t contour_data_bytes(size_t count)
{
    if (count > ContourLimits::data_bytes / ContourLimits::edge_bytes)
        throw std::runtime_error("Page fill contour capacity");
    return uint64_t(count) * ContourLimits::edge_bytes;
}

namespace cpu_sparse {
// Integer interval union on each source-face line. No world-space tolerance,
// cross-face welding or discarded short edges can alter the selected boundary.
template<class Edges, class Check>
void compact_contours(Edges& edges, Check check)
{
    check();
    uint32_t steps = 0;
    const auto checkpoint = [&] { if ((++steps & 4095u) == 0u) check(); };
    const auto first=[](const auto& edge)->detail::Point{return {edge[1],edge[2]};};
    const auto last=[](const auto& edge)->detail::Point{return {edge[3],edge[4]};};
    const auto line=[&](const auto& edge){return detail::line(first(edge),last(edge));};
    for(const auto& edge:edges) {
        checkpoint();
        if(first(edge)>=last(edge) || int64_t(edge[1])+edge[2]>detail::D ||
            int64_t(edge[3])+edge[4]>detail::D || edge[5] || edge[6] || edge[7])
            throw std::runtime_error("Page fill invalid contour endpoints");
    }
    std::sort(edges.begin(),edges.end(),[&](const auto& a,const auto& b) {
        checkpoint();
        if(a[0]!=b[0])return a[0]<b[0];
        const auto x=line(a),y=line(b);
        return x==y?first(a)<first(b):x<y;
    });
    size_t count=0;
    for(size_t i=0;i<edges.size();++i) {
        checkpoint();const auto edge=edges[i];
        if(count && edges[count-1][0]==edge[0] && line(edges[count-1])==line(edge) &&
            first(edge)<=last(edges[count-1])) {
            auto& prior=edges[count-1];
            if(last(prior)<last(edge)){prior[3]=edge[3];prior[4]=edge[4];}
        }else edges[count++]=edge;
    }
    edges.resize(count);
    check();
}
}
}
