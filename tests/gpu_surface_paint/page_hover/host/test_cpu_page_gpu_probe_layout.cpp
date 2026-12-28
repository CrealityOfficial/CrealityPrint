#include "tests/gpu_surface_paint/page_hover/hierarchy/CpuPageGpuProbe.hpp"
#include <cassert>
using Slic3r::GUI::PageHoverTest::large_oracle::CpuPageGpuProbe;
int main(){
    using Slic3r::GUI::PageHoverTest::large_oracle::cpu_page_gpu_probe_buffer_range;
    int64_t bytes=0;
    assert(cpu_page_gpu_probe_buffer_range(1,0,0,32,bytes)&&bytes==32);
    assert(cpu_page_gpu_probe_buffer_range(1,0,64,64,bytes)&&bytes==64); // Base followed by resize can query positive SIZE.
    assert(cpu_page_gpu_probe_buffer_range(1,4,32,68,bytes)&&bytes==32);
    assert(!cpu_page_gpu_probe_buffer_range(0,0,0,32,bytes));
    assert(!cpu_page_gpu_probe_buffer_range(1,0,0,0,bytes));
    assert(!cpu_page_gpu_probe_buffer_range(1,1,0,32,bytes));
    assert(!cpu_page_gpu_probe_buffer_range(1,-1,32,64,bytes));
    assert(!cpu_page_gpu_probe_buffer_range(1,0,-1,64,bytes));
    assert(!cpu_page_gpu_probe_buffer_range(1,33,32,64,bytes));
    assert(!cpu_page_gpu_probe_buffer_range(1,INT64_MAX,32,INT64_MAX,bytes));
    constexpr auto image=CpuPageGpuProbe::full_ms_bytes(1535,992,4);
    static_assert(image==24363520u);
    static_assert(image*2u>(32u<<20),"simultaneous full color+depth violates the unchanged cap");
    constexpr auto tf=56345ull*2u*20u,ref=56345ull*24u,roi=288ull*32u*4u*16u;
    static_assert(roi<=1u<<20);
    static_assert(image+tf+ref+roi<=32u<<20,"serial aspect+actual TF+ref geometry must fit jointly");
    CpuPageGpuProbe::Options options;assert(!options.capture_vertices&&!options.capture_samples);
    assert((options.roi_gl==std::array<int,4>{688,296,288,128}));
    assert(CpuPageGpuProbe::valid_roi(1535,992,options.roi_gl));
    assert(!CpuPageGpuProbe::valid_roi(1535,992,{INT_MAX,296,INT_MAX,128}));
    assert(!CpuPageGpuProbe::valid_roi(1535,992,{688,INT_MAX,288,INT_MAX}));
    using Slic3r::GUI::PageHoverTest::large_oracle::CpuPageGpuProbeRetirementPolicy;
    CpuPageGpuProbeRetirementPolicy context;
    {assert(context.adopt(5,image+roi));assert(!context.can_admit());} // Producer dies; context debt survives.
    assert(!context.finish(false,true)&&context.bytes==image+roi&&!context.can_admit());
    assert(!context.finish(true,false)&&context.bytes==image+roi&&!context.can_admit());
    assert(context.finish(true,true)&&context.can_admit()&&context.bytes==0);
    assert(context.adopt(5,image+roi));context.valid=false;
    assert(context.adopt(3,ref)&&context.bytes==image+roi+ref&&!context.can_admit());
    assert(!context.finish(true,true)&&context.bytes==image+roi+ref); // Invalid release evidence cannot erase debt.
}
