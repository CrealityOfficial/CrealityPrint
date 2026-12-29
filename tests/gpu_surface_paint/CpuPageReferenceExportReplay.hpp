#pragma once
#include "CpuPageLargeOracleReplay.hpp"
#include <cstring>
namespace Slic3r::GUI::PageHoverTest::cpu_page_reference_export_replay {
inline nlohmann::json run() {
    using namespace large_oracle;
    cpu_page_large_oracle_replay::Fixture fixture(false,true);
    const auto d=denominator;
    std::stringstream members("[0,0,0,1]\n[0,1,0,1]\n[0,3,0,1]\n"),boundary;
    boundary<<"[0,0,1,0,0,0,"<<d<<",1]\n[0,0,1,"<<-d/2<<",0,0,"<<d/2<<",0]\n";
    CpuPageLargeOracle oracle(fixture.mesh,fixture.topology,fixture.receipt,members,boundary,[]{});
    oracle.prepare({.25f,.25f,0},0,4);const auto selected=oracle.select({.25f,.25f,0},0,-1.f,{});
    const nlohmann::json identity={{"request",17},{"parameter_generation",19},{"source_mesh_revision",23},{"source_commit_revision",29}};
    std::ostringstream out(std::ios::out|std::ios::binary);
    const auto manifest=oracle.export_float_boundaries(selected,out,identity);const auto bytes=out.str();
    demand(bytes.size()==96u+72u*selected.boundaries.size(),"float export fixture length");
    std::array<uint64_t,12> header{};std::memcpy(header.data(),bytes.data(),96);
    demand(header[0]==0x00323346524f5043ull&&header[1]==1&&header[2]==96&&header[3]==72&&
        header[4]==selected.boundaries.size()&&header[5]==17&&header[6]==19&&header[7]==23&&header[8]==29,
        "float export fixture sealed request/source header");
    uint64_t uv_hash=14695981039346656037ull,float_hash=uv_hash;
    const auto hash=[](const char* p,size_t n,uint64_t& h){for(size_t i=0;i<n;++i)h=(h^uint8_t(p[i]))*1099511628211ull;};
    for(size_t i=0;i<selected.boundaries.size();++i) {
        Segment uv{};std::array<float,6> point{};const auto* row=bytes.data()+96u+72u*i;
        std::memcpy(uv.data(),row,48);std::memcpy(point.data(),row+48,24);
        demand(uv==selected.boundaries[i],"float export fixture complete rootUV order");
        // This production fixture's source triangle is (0,0),(2,0),(0,2).
        // Its split-midpoint coordinates are exactly representable in float32.
        const std::array<float,6> expected{float(double(uv[1])*2/d),float(double(uv[2])*2/d),0,
            float(double(uv[3])*2/d),float(double(uv[4])*2/d),0};
        demand(point==expected,"float export fixture actual production-selector coordinates");hash(row,48,uv_hash);hash(row+48,24,float_hash);
    }
    demand(uv_hash==header[9]&&float_hash==header[10]&&manifest.at("count")==selected.boundaries.size(),"float export fixture stream hashes");
    bool stale=false;try{oracle.export_float_boundaries(selected,out,identity);}catch(...){stale=true;}
    demand(stale,"float export fixture accepted reused selector state");
    auto reordered=oracle.select({.25f,.25f,0},0,-1.f,{});demand(reordered.boundaries.size()>1,"float export fixture needs multiple contour rows");
    std::reverse(reordered.boundaries.begin(),reordered.boundaries.end());bool rejected=false;
    try{std::ostringstream other;oracle.export_float_boundaries(reordered,other,identity);}catch(...){rejected=true;}
    demand(rejected,"float export fixture accepted reordered rootUV stream");
    return {{"actual_selector_float_vertices",true},{"complete_root_uv_order",true},{"sealed_request_source_header",true},
        {"stream_hashes",true},{"stale_export_rejected",true},{"reordered_export_rejected",true},{"gpu_tested",false}};
}
}
