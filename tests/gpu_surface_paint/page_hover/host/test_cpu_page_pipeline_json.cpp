#include "../hierarchy/CpuPagePipelineCosts.hpp"
#include <nlohmann/json.hpp>
#include <cstdlib>
#include <iostream>
#include <new>
#include <stdexcept>

namespace allocation {
bool enabled=false;size_t live=0,peak=0;
struct alignas(std::max_align_t) Header {size_t bytes;bool charged;};
}
void* operator new(size_t bytes) {
    auto* p=static_cast<allocation::Header*>(std::malloc(sizeof(allocation::Header)+bytes));
    if(!p)throw std::bad_alloc();p->bytes=bytes;p->charged=allocation::enabled;
    if(p->charged){allocation::live+=bytes;allocation::peak=std::max(allocation::peak,allocation::live);}
    return p+1;
}
void operator delete(void* value)noexcept {
    if(!value)return;auto* p=static_cast<allocation::Header*>(value)-1;
    if(p->charged)allocation::live-=p->bytes;std::free(p);
}
void operator delete(void* value,size_t)noexcept {::operator delete(value);}
void* operator new[](size_t bytes){return ::operator new(bytes);}
void operator delete[](void* value)noexcept{::operator delete(value);}
void operator delete[](void* value,size_t)noexcept{::operator delete(value);}

namespace Slic3r::GUI::PageHoverTest {
#include "../hierarchy/CpuPagePipelineJson.hpp"
}
int main()try {
    using namespace Slic3r::GUI::PageHoverTest;
    using namespace cpu_sparse;
    TimelineRing<WorkerTimeline,16> history;WorkerTimeline row;
    row.enabled=true;row.outcome=PipelineOutcome::Completed;
    row.request=row.parameter_generation=row.session_id=row.request_us=row.submit_us=row.worker_start_us=
        row.worker_finish_us=row.publish_us=row.gui_poll_us=row.upload_begin_us=row.upload_end_us=row.first_draw_us=UINT64_MAX;
    for(unsigned i=0;i<16;++i)history.push(row);
    UploadCosts costs;costs.complete=true;costs.capture_vertices=true;costs.begin_us=UINT64_MAX-1000u;costs.end_us=UINT64_MAX;
    size_t serialized=0;
    allocation::enabled=true;
    {
        const nlohmann::json observed={{"pipeline_diagnostics",true},{"capture_vertices",true},
            {"upload_costs",CpuPagePipelineJson::upload_observation(costs)},
            {"pipeline_timeline",CpuPagePipelineJson::timeline_observation(row)},
            {"worker_history",CpuPagePipelineJson::worker_history(history)},
            {"pipeline_history",{{"total",UINT64_MAX},{"overwritten",UINT64_MAX},{"capacity",16u},{"details_in_default_observation",false}}}};
        if(observed["worker_history"]["records"].size()!=16u||observed["upload_costs"]["shader"]["compile"]["calls"]!=0u)
            throw std::runtime_error("diagnostic JSON shape differs");
        serialized=observed.dump().size();
    }
    allocation::enabled=false;
    constexpr size_t fixed=sizeof(TimelineRing<PipelineRecord,16>)+sizeof(TimelineRing<WorkerTimeline,16>)+2u*sizeof(PipelineRecord);
    if(allocation::live!=0u||allocation::peak+fixed>pipeline_gui_control_bytes)
        throw std::runtime_error("full worker history/default JSON and fixed records exceed GUI diagnostic control reserve");
    std::cout<<"Pipeline JSON: heap_peak="<<allocation::peak<<" fixed_records="<<fixed<<" combined="<<allocation::peak+fixed
        <<" reserve="<<pipeline_gui_control_bytes<<" serialized="<<serialized<<" bytes; released=0\n";
    return 0;
}catch(const std::exception& error){allocation::enabled=false;std::cerr<<error.what()<<" peak="<<allocation::peak<<'\n';return 1;}
