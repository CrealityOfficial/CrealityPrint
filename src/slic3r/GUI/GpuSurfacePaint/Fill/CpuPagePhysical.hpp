#pragma once
#include "CpuSparseCore.hpp"

namespace Slic3r::GUI::PageFill::cpu_sparse::detail {
struct PhysicalContact : Contact {SplitTrail trail{};};
struct PhysicalTraversalStats {
    uint64_t contact_queries=0,contact_frames=0,contact_stops=0,token_resets=0,token_groups_peak=0;
    uint64_t contact_seek_steps=0;
};
inline void physical_token_boundary(Source& source,uint32_t limit,PhysicalTraversalStats& stats,bool force=false)
{
    // The limit is a reset watermark, not permission to allocate past the Host
    // cap. A single in-flight contact still uses the existing charged allocator.
    const uint32_t groups=source.group_count();
    stats.token_groups_peak=std::max(stats.token_groups_peak,uint64_t(groups));
    if(groups && (force || groups>=limit)) {source.reset_tokens();++stats.token_resets;}
}
// Physical leaves are required for Gap area and exact multi-target edits. A
// uniform summary would erase float-midpoint geometry and source leaf identity.
inline uint32_t physical_token(Source& source, const Key& key)
{
    require(key[0]<source.facets(),"physical root range");
    require(key[3]<=31 && (path(key)>>(2u*key[3]))==0,"invalid physical address");
    uint32_t token=source.root_token(key[0]);
    for(uint32_t depth=0u;depth<key[3];++depth) {
        source.step();
        require((token&0x80000000u)!=0u && (token&0x7fffffffu)<source.group_count(),
            "physical path through a missing group");
        const auto children=source.children(token&0x7fffffffu);
        const auto c=(path(key)>>(2u*depth))&3u;
        require(c<surface_paint_subdivision_child_count(row_split(children)),"inactive physical child");
        token=children[c];
    }
    require(token<=kSurfacePaintMaterialCount || ((token&0x80000000u)!=0u && (token&0x7fffffffu)<source.group_count()),
        "invalid physical source token");
    return token;
}


// Fixed-denominator barycentric numerators for a same-level neighbor's
// centroid. Its dyadic coordinates cannot equal a half-weight (modulo three).
inline uint32_t physical_neighbor_child(std::array<int64_t,3>& q)
{
    constexpr int64_t n=3*D;
    require(q[0]!=n/2 && q[1]!=n/2 && q[2]!=n/2,"ambiguous physical neighbor centroid");
    const uint32_t child=q[0]>n/2?0u:q[1]>n/2?1u:q[2]>n/2?2u:3u;
    const auto previous=q;
    if(child==0u)q={2*previous[0]-n,2*previous[1],2*previous[2]};
    else if(child==1u)q={2*previous[0],2*previous[1]-n,2*previous[2]};
    else if(child==2u)q={2*previous[1],2*previous[2]-n,2*previous[0]};
    else q={n-2*previous[2],n-2*previous[0],n-2*previous[1]};
    return child;
}
template<class Check>
Frame physical_contact_start(Source& source,uint32_t root,uint32_t depth,Point q,
    Check&& check,PhysicalTraversalStats& stats)
{
    require(depth<=31u && q[0]>0 && q[1]>0 && q[0]+q[1]<3*D,"physical neighbor centroid outside root");
    std::array<int64_t,3> barycentric{3*D-q[0]-q[1],q[0],q[1]};
    Frame frame{source.root_token(root),0u,0u,Root};
    while(frame.depth<depth && frame.token>kSurfacePaintMaterialCount) {
        check();++stats.contact_seek_steps;
        require((frame.token&0x80000000u)!=0u && (frame.token&0x7fffffffu)<source.group_count(),
            "invalid physical neighbor group");
        const auto children=source.children(frame.token&0x7fffffffu);
        if(row_split(children)!=SurfacePaintSubdivision::Red)break;
        const uint32_t selected=physical_neighbor_child(barycentric);
        const auto next=child_triangle(frame.triangle,selected);
        frame={children[selected],frame.path|(uint64_t(selected)<<(2u*frame.depth)),frame.depth+1u,next};
    }
    return frame;
}

template<class Check, class Visit>
void physical_contacts(Source& source,const Key& key,SurfacePaintHostVector<PhysicalContact>& contacts,
    Check&& check,Visit&& visit,PhysicalTraversalStats& stats,uint32_t token_reset_groups,const SplitTrail* captured=nullptr)
{
    const auto splits=captured?*captured:trail(source,key);
    const Triangle original=triangle(key,splits);
    for(uint32_t edge=0u;edge<3u;++edge) {
        check(); source.step();
        Point a=original[edge],b=original[(edge+1u)%3u];
        const uint32_t re=root_edge(a,b);
        uint32_t target=key[0]; int64_t opposite=0;Point third{};
        if(re!=UINT32_MAX) {
            const auto link=source.neighbor(key[0],re);
            if(link.root==UINT32_MAX) {
                require(link.edge==255u && !link.flip,"invalid open physical topology");
                continue;
            }
            require(link.root<source.facets() && link.root!=key[0] && link.edge<3u,"invalid physical topology");
            const auto peer=source.neighbor(link.root,link.edge);
            require(peer.root==key[0] && peer.edge==re && peer.flip==link.flip,"missing reciprocal physical topology");
            target=link.root;
            const auto mapped=[&](Point p){const auto t=parameter(re,p);return edge_point(link.edge,link.flip?D-t:t);};
            a=mapped(a);b=mapped(b);
            const int64_t first=parameter(link.edge,a),last=parameter(link.edge,b);
            const int64_t width=std::max(first,last)-std::min(first,last);
            third=link.edge==0u?Point{std::min(a[0],b[0]),width}:
                link.edge==1u?Point{std::min(a[0],b[0]),std::min(a[1],b[1])}:
                    Point{width,std::min(a[1],b[1])};
        } else {
            const auto c=original[(edge+2u)%3u];opposite=line(a,b).at(c);
            third={a[0]+b[0]-c[0],a[1]+b[1]-c[1]};
        }
        const Point probe{a[0]+b[0]+third[0],a[1]+b[1]+third[1]};
        const auto l=line(a,b);const uint32_t axis=l.axis();
        const auto lo=std::min(a[axis],b[axis]),hi=std::max(a[axis],b[axis]);
        contacts.clear();
        ++stats.contact_queries;
        {
            // All borrowed tokens die before reset_tokens; callbacks see keys.
            struct ContactFrame : Frame {SplitTrail trail{};};
            std::array<ContactFrame,94> stack{};size_t count=1u;
            static_cast<Frame&>(stack[0])=splits.red()?physical_contact_start(source,target,key[3],probe,check,stats):Frame{source.root_token(target),0,0,Root};
            while(count) {
                // The supplied checkpoint already performs per-frame
                // cancellation and Source::step; do not validate twice.
                check();
                const auto frame=stack[--count];++stats.contact_frames;
                int64_t minimum=INT64_MAX,maximum=INT64_MIN,axis_minimum=D,axis_maximum=0;
                for(const Point p:frame.triangle) {
                    minimum=std::min(minimum,l.at(p));maximum=std::max(maximum,l.at(p));
                    axis_minimum=std::min(axis_minimum,p[axis]);axis_maximum=std::max(axis_maximum,p[axis]);
                }
                if(minimum>0 || maximum<0 || (opposite>0 && minimum>=0) ||
                   (opposite<0 && maximum<=0) || axis_maximum<=lo || axis_minimum>=hi)continue;
                if(frame.token>kSurfacePaintMaterialCount) {
                    require((frame.token&0x80000000u)!=0u && (frame.token&0x7fffffffu)<source.group_count(),
                        "invalid physical contact group");
                    require(frame.depth<31u && count+4u<=stack.size(),"physical contact depth limit");
                    const auto children=source.children(frame.token&0x7fffffffu);
                    const auto split=row_split(children);
                    auto child_trail=frame.trail;child_trail.set(frame.depth,split);
                    for(uint32_t child=0;child<surface_paint_subdivision_child_count(split);++child)
                        stack[count++]={{children[child],frame.path|(uint64_t(child)<<(2u*frame.depth)),
                            frame.depth+1u,child_triangle(frame.triangle,child,split)},child_trail};
                } else for(uint32_t e=0u;e<3u;++e) {
                    const Point x=frame.triangle[e],y=frame.triangle[(e+1u)%3u];
                    if(l.at(x)!=0 || l.at(y)!=0)continue;
                    const auto lower=std::max(lo,std::min(x[axis],y[axis]));
                    const auto upper=std::min(hi,std::max(x[axis],y[axis]));
                    if(lower<upper)contacts.push_back({{{target,uint32_t(frame.path),uint32_t(frame.path>>32u),frame.depth},
                        frame.token,lower,upper},frame.trail});
                }
            }
        }
        physical_token_boundary(source,token_reset_groups,stats);
        std::sort(contacts.begin(),contacts.end(),[&](const auto& x,const auto& y){
            check();return x.lo<y.lo || (x.lo==y.lo && x.hi<y.hi);});
        validate_coverage(contacts,lo,hi,check);
        // A false visitor result proves rejection, never small-component
        // acceptance. Coverage of this entire edge is already qualified.
        for(const auto& contact:contacts){check();if(!visit(contact)){++stats.contact_stops;return;}}
    }
}
}
