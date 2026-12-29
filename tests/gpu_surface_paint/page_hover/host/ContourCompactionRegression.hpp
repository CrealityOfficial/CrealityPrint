#pragma once
#include "slic3r/GUI/GpuSurfacePaint/Fill/CpuPageContour.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include "../../ContourUnionOracle.hpp"
#include <array>
#include <map>
#include <random>
#include <stdexcept>

namespace contour_compaction_regression {
using Edge = std::array<uint32_t, 8>;
using Edges = Slic3r::SurfacePaintHostVector<Edge>;
inline void require(bool ok, const char* reason) { if (!ok) throw std::runtime_error(reason); }
inline void run()
{
    using namespace Slic3r::GUI::PageFill;
    Slic3r::SurfacePaintHostMemoryScope scope(16ull << 20);
    {
        // Original eight-word records cover all three red line types in wire order.
        const Edges red{{3,7,9,7,2},{3,2,4,5,4},{5,7,2,2,7}};
        require(historical_red_contour_hash(red)==12898836254014521814ull,"historical red contour encoding changed");
        const Edges whole{{0,0,0,8,0}, {0,0,0,0,8}, {0,0,0,8,16}};
        const Edges split{{0,3,6,8,16},{0,0,0,4,0},{0,0,0,0,5},{0,0,5,0,8},{0,0,0,3,6},{0,4,0,8,0}};
        require(contour_union_hash(whole)==contour_union_hash(split),
            "endpoint oracle lost horizontal/vertical/oblique union");
        auto gap=split;gap[0][1]=4;gap[0][2]=8;
        require(contour_union_hash(whole)!=contour_union_hash(gap),"endpoint oracle hid an oblique gap");
        Edges edges{{1,5,8,5,10}, {1,5,0,5,4}, {1,5,4,5,7}, {1,5,3,5,6},
                    {1,5,8,5,10}, {2,5,0,5,4}, {1,0,5,4,5}, {1,6,0,6,4}};
        cpu_sparse::compact_contours(edges, []{});
        const Edges expected{{1,5,0,5,7}, {1,5,8,5,10}, {1,6,0,6,4}, {1,0,5,4,5}, {2,5,0,5,4}};
        require(edges == expected, "contour union bridged a gap/root/line or lost interval coverage");
        Edges depth31{{0,0x7ffffffeu,2u,0x7fffffffu,1u},{0,0x7fffffffu,1u,0x80000000u,0u}};
        cpu_sparse::compact_contours(depth31, []{});
        require(depth31==Edges{{0,0x7ffffffeu,2u,0x80000000u,0u}},"depth31 contour lost integer precision");
        std::mt19937 random(817u);
        Edges generated;
        for(unsigned i=0;i<10000;++i) {
            const uint32_t low=random()%63u,high=low+1u+random()%(64u-low);
            const uint32_t slope=random()%4u,offset=random()%5u;
            generated.push_back({random()%9u,low,offset+low*slope,high,offset+high*slope});
        }
        const auto coverage=[](const Edges& lines) {
            std::map<std::array<uint32_t,3>,uint64_t> output;
            for(const auto& e:lines) {
                const auto slope=(e[4]-e[2])/(e[3]-e[1]);
                for(uint32_t x=e[1];x<e[3];++x)output[{e[0],slope,e[2]-slope*e[1]}]|=uint64_t(1)<<x;
            }
            return output;
        };
        const auto before=coverage(generated);
        cpu_sparse::compact_contours(generated, []{});
        require(coverage(generated)==before, "independent discrete interval union differs");
        Edges cancelled(20000, Edge{0,0,0,0,1});
        unsigned calls=0; bool stopped=false;
        try { cpu_sparse::compact_contours(cancelled,[&]{if(++calls==3)throw std::runtime_error("cancelled");}); }
        catch(const std::runtime_error&) { stopped=true; }
        require(stopped, "contour compaction ignored cancellation");
        require(contour_data_bytes(4937371u)==157995872u, "large cone contour rejected");
        require(contour_data_bytes(16777216u)==(512ull<<20), "512 MiB contour boundary rejected");
        bool refused=false;
        try { (void)contour_data_bytes(16777217u); } catch(const std::runtime_error&) { refused=true; }
        require(refused, "contour data cap bypassed");
        require(ContourLimits::chunk_bytes==(16ull<<20) && ContourLimits::max_chunks==32u,
                "contour upload must remain bounded independently of total data");
        require(ContourLimits::hover_host_bytes==(2ull<<30), "hover query must retain its 2 GiB joint Host budget");
    }
    require(scope.valid && scope.used_bytes==0u, "contour compaction leaked Host ownership");
}
}
