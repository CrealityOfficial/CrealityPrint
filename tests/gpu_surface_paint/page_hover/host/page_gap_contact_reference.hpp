#pragma once
#include "slic3r/GUI/GpuSurfacePaint/Fill/CpuPagePhysical.hpp"

// Frozen Root-DFS oracle for the production neighbor-seek regression.
namespace Slic3r::GUI::PageFill::cpu_sparse::detail::reference {
template<class Check, class Visit>
void physical_contacts(Source& source,const Key& key,SurfacePaintHostVector<Contact>& contacts,
    Check&& check,Visit&& visit,PhysicalTraversalStats& stats,uint32_t token_reset_groups)
{
    const Triangle original=triangle(key);
    for(uint32_t edge=0u;edge<3u;++edge) {
        check(); source.step();
        Point a=original[edge],b=original[(edge+1u)%3u];
        const uint32_t re=root_edge(a,b);
        uint32_t target=key[0]; int64_t opposite=0;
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
        } else opposite=line(a,b).at(original[(edge+2u)%3u]);
        const auto l=line(a,b);const uint32_t axis=l.axis();
        const auto lo=std::min(a[axis],b[axis]),hi=std::max(a[axis],b[axis]);
        contacts.clear();
        ++stats.contact_queries;
        {
            // All borrowed tokens die before reset_tokens; callbacks see keys.
            std::array<Frame,94> stack{};size_t count=1u;
            stack[0]={source.root_token(target),0u,0u,Root};
            while(count) {
                // The supplied checkpoint already performs per-frame
                // cancellation and Source::step; do not validate twice.
                check();
                const Frame frame=stack[--count];++stats.contact_frames;
                int64_t minimum=2*D,maximum=-2*D,axis_minimum=D,axis_maximum=0;
                for(const Point p:frame.triangle) {
                    minimum=std::min(minimum,l.at(p));maximum=std::max(maximum,l.at(p));
                    axis_minimum=std::min(axis_minimum,p[axis]);axis_maximum=std::max(axis_maximum,p[axis]);
                }
                if(minimum>0 || maximum<0 || (opposite>0 && minimum>=0) ||
                   (opposite<0 && maximum<=0) || axis_maximum<=lo || axis_minimum>=hi)continue;
                if(frame.token>64u) {
                    require((frame.token&0x80000000u)!=0u && (frame.token&0x7fffffffu)<source.group_count(),
                        "invalid physical contact group");
                    require(frame.depth<31u && count+4u<=stack.size(),"physical contact depth limit");
                    const auto children=source.children(frame.token&0x7fffffffu);
                    for(uint32_t child=0;child<4u;++child)
                        stack[count++]={children[child],frame.path|(uint64_t(child)<<(2u*frame.depth)),
                            frame.depth+1u,child_triangle(frame.triangle,child)};
                } else for(uint32_t e=0u;e<3u;++e) {
                    const Point x=frame.triangle[e],y=frame.triangle[(e+1u)%3u];
                    if(l.at(x)!=0 || l.at(y)!=0)continue;
                    const auto lower=std::max(lo,std::min(x[axis],y[axis]));
                    const auto upper=std::min(hi,std::max(x[axis],y[axis]));
                    if(lower<upper)contacts.push_back({{target,uint32_t(frame.path),uint32_t(frame.path>>32u),frame.depth},
                        frame.token,lower,upper});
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
