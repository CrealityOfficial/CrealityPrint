#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <numeric>
#include <limits>
#include <stdexcept>
#include <vector>

namespace Slic3r::GUI::PageHoverTest::large_oracle {
using Segment = std::array<int64_t,6>; // root,x0,y0,x1,y1,otherRoot; D=2^31.
using NormalizedSegment = std::array<int64_t,8>;
inline constexpr int64_t denominator = int64_t{1} << 31;
inline void demand(bool value,const char* reason) { if(!value)throw std::runtime_error(reason); }
inline size_t selector_triangle_capacity(size_t nodes,size_t roots,size_t nibbles,size_t mapped_roots) {
    demand(mapped_roots<=nibbles&&nibbles-mapped_roots<=std::numeric_limits<size_t>::max()-roots,
        "large oracle invalid selector reserve counts");
    return std::max({nodes,nibbles,roots+nibbles-mapped_roots});
}
inline void require_callback_inventory(size_t requested,size_t delivered,size_t succeeded,size_t skipped) {
    demand(requested==delivered&&requested==succeeded&&skipped==0,"large oracle incomplete CURRENT root callbacks");
}
inline constexpr size_t contour_patch_node_limit=16384;
inline size_t admit_contour_patch_nodes(const uint64_t* counts,size_t count) {
    demand(counts&&count>0&&count<=4,"endpoint patch metadata root count");
    size_t total=0;
    for(size_t i=0;i<count;++i) {
        demand(counts[i]>0&&counts[i]<=contour_patch_node_limit-total,"endpoint patch metadata node budget");
        total+=size_t(counts[i]);
    }
    return total;
}
inline Segment candidate_draw_segment(const std::array<uint32_t,8>& edge) {
    demand(int64_t(edge[1])+edge[2]<=denominator && int64_t(edge[3])+edge[4]<=denominator &&
        (edge[1]<edge[3] || (edge[1]==edge[3] && edge[2]<edge[4])) &&
        edge[5]==0u&&edge[6]==0u&&edge[7]==0u,"candidate draw edge protocol");
    return {edge[0],edge[1],edge[2],edge[3],edge[4],0xffffffffll};
}
inline NormalizedSegment line_record(const Segment& s) {
    for(size_t i=1;i<=4;++i)demand(s[i]>=0&&s[i]<=denominator,"large oracle UV range");
    int64_t a=s[2]-s[4],b=s[3]-s[1],c=-(a*s[1]+b*s[2]);
    const int64_t divisor=std::gcd(std::gcd(std::abs(a),std::abs(b)),std::abs(c));
    demand(divisor!=0,"large oracle zero boundary");a/=divisor;b/=divisor;c/=divisor;
    if(a<0||(a==0&&b<0)){a=-a;b=-b;c=-c;}
    const int64_t axis=s[1]!=s[3]?0:1;
    const auto lo=std::min(s[1+axis],s[3+axis]),hi=std::max(s[1+axis],s[3+axis]);
    return {s[0],a,b,c,axis,lo,hi,s[5]};
}
inline std::vector<NormalizedSegment> normalize_segments(const std::vector<Segment>& input) {
    std::vector<NormalizedSegment> lines;lines.reserve(input.size());
    for(const auto& s:input)lines.push_back(line_record(s));
    const auto identity=[](const auto& r){return std::array<int64_t,6>{r[0],r[1],r[2],r[3],r[4],r[7]};};
    std::sort(lines.begin(),lines.end(),[&](const auto& a,const auto& b){
        return identity(a)!=identity(b)?identity(a)<identity(b):a<b;});
    std::vector<NormalizedSegment> output;output.reserve(lines.size());
    for(size_t i=0;i<lines.size();) {
        const auto first=lines[i];const auto id=identity(first);
        std::vector<std::pair<int64_t,int>> events;
        while(i<lines.size()&&identity(lines[i])==id) {
            events.push_back({lines[i][5],1});events.push_back({lines[i][6],-1});++i;
        }
        std::sort(events.begin(),events.end());std::vector<int64_t> starts;
        for(size_t j=0;j<events.size();) {
            const auto point=events[j].first;int delta=0;
            while(j<events.size()&&events[j].first==point)delta+=events[j++].second;
            if(delta>0)while(delta--)starts.push_back(point);
            else while(delta++) {demand(!starts.empty(),"large oracle boundary sweep");auto r=first;
                r[5]=starts.back();starts.pop_back();r[6]=point;output.push_back(r);}
        }
        demand(starts.empty(),"large oracle incomplete boundary sweep");
    }
    std::sort(output.begin(),output.end());return output;
}
inline std::array<int64_t,2> edge_uv(uint8_t edge,int64_t t) {
    demand(edge<3&&t>=0&&t<=denominator,"large oracle source edge parameter");
    if(edge==0)return {t,0};if(edge==1)return {denominator-t,t};return {0,denominator-t};
}
inline bool edge_parameter(uint8_t edge,std::array<int64_t,2> p,int64_t& t) {
    if(edge==0&&p[1]==0){t=p[0];return true;}
    if(edge==1&&p[0]+p[1]==denominator){t=p[1];return true;}
    if(edge==2&&p[0]==0){t=denominator-p[1];return true;}return false;
}
}
