#include "CpuPageLargeOracleGeometry.hpp"
#include <cassert>
using namespace Slic3r::GUI::PageHoverTest::large_oracle;
int main() {
    // One implicit root is absent from mappings; state extensions still reserve nibbles.
    assert(selector_triangle_capacity(6,2,8,1)==9);
    assert(selector_triangle_capacity(6,2,8,2)==8);
    require_callback_inventory(2,2,2,0);
    const std::array<uint64_t,4> unbalanced{6549u,9u,21u,1u},exact_limit{16381u,1u,1u,1u};
    assert(admit_contour_patch_nodes(unbalanced.data(),unbalanced.size())==6580u);
    assert(admit_contour_patch_nodes(exact_limit.data(),exact_limit.size())==16384u);
    for(const auto& counts:std::vector<std::array<uint64_t,4>>{{16382u,1u,1u,1u},{UINT64_MAX,1u,1u,1u},{0u,1u,1u,1u}}) {
        bool bad=false;try{admit_contour_patch_nodes(counts.data(),counts.size());}catch(...){bad=true;}assert(bad);
    }
    bool incomplete=false;try{require_callback_inventory(2,1,1,0);}catch(...){incomplete=true;}assert(incomplete);
    incomplete=false;try{require_callback_inventory(2,2,2,1);}catch(...){incomplete=true;}assert(incomplete);
    const auto d=denominator;
    assert((candidate_draw_segment({7,0,0,0,uint32_t(d),0,0,0})==Segment{7,0,0,0,d,0xffffffffll}));
    assert((candidate_draw_segment({7,0,0,uint32_t(d),0,0,0,0})==Segment{7,0,0,d,0,0xffffffffll}));
    assert((candidate_draw_segment({7,0,uint32_t(d),uint32_t(d),0,0,0,0})==Segment{7,0,d,d,0,0xffffffffll}));
    for(const auto& edge:std::vector<std::array<uint32_t,8>>{{7,3,0,0,1,0,0,0},{7,2,0,0,1,0,0,0},
            {7,0,uint32_t(d),0,1,0,0,0},{7,0,0,uint32_t(d),1,0,0,0},{7,0,0,0,1,1,0,0}}) {
        bool bad=false;try{candidate_draw_segment(edge);}catch(...){bad=true;}assert(bad);
    }
    assert(normalize_segments({{7,0,0,d/2,0,9},{7,d/2,0,d,0,9}})==
           normalize_segments({{7,d,0,0,0,9}}));
    assert(normalize_segments({{7,0,0,d,0,9},{7,0,0,d,0,9}}).size()==2);
    assert(normalize_segments({{7,0,0,d,0,8}})!=normalize_segments({{7,0,0,d,0,9}}));
    for(uint8_t edge=0;edge<3;++edge)for(auto t:{int64_t(0),d/4,d}) {
        int64_t actual=-1;assert(edge_parameter(edge,edge_uv(edge,t),actual)&&actual==t);
        const auto neighbor=edge_uv(edge,d-t);assert(edge_parameter(edge,neighbor,actual)&&actual==d-t);
    }
    bool rejected=false;try{normalize_segments({{0,0,0,0,0,0}});}catch(...){rejected=true;}assert(rejected);
}
