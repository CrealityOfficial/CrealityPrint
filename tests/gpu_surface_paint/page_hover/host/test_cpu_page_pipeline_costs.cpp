#include "../hierarchy/CpuPagePipelineCosts.hpp"
#include "../hierarchy/CpuPageRegionSessionReplay.hpp"
#include <atomic>
#include <iostream>

using namespace Slic3r::GUI::PageHoverTest::cpu_sparse;
using Slic3r::surface_paint_host_memory;
namespace {
std::atomic<uint64_t> ticks{0};
uint64_t fake_clock() noexcept {return ticks.fetch_add(1000u)+1000u;}
void require(bool value,const char* message) {if(!value)throw std::runtime_error(message);}
void helper_cases() {
    const auto before=ticks.load();
    {ScopedPipelineCost<UploadCosts> off(nullptr,&UploadCosts::buffer_data,fake_clock);}
    require(ticks.load()==before,"null profile read an added clock");
    UploadCosts costs;costs.now=fake_clock;
    {ScopedPipelineCost<UploadCosts> phase(&costs,&UploadCosts::buffer_data);}
    try {ScopedPipelineCost<UploadCosts> phase(&costs,&UploadCosts::bindings);throw std::runtime_error("cancel");}
    catch(const std::runtime_error&){}
    require(costs.buffer_data.calls==1&&costs.buffer_data.ns==1000u&&costs.bindings.calls==1&&
        costs.bindings.ns==1000u&&costs.clock_reads==4u,"disjoint or exception phase recording changed");
    TimelineRing<WorkerTimeline,16> ring;
    for(uint64_t i=1;i<=19u;++i){WorkerTimeline row;row.request=i;row.outcome=PipelineOutcome::Cancelled;ring.push(row);}
    require(ring.size()==16u&&ring.overwritten()==3u&&ring.at(0).request==4u&&ring.at(15).request==19u,
        "bounded timeline ring lost order or overwrite evidence");
}
void session_cases() {
    using namespace region_session_replay;
    const auto beginning=surface_paint_host_memory().stats().used_bytes;
    auto input=std::make_shared<Input>();auto session=RegionSession::create(input->session_input(input));
    auto plain=await(session,session->submit(request()));exact(plain.result(),input,30.f);
    auto reference_members=plain.result().selected.members;
    auto reference_boundaries=plain.result().selected.boundaries;
    require(!plain.result().timeline.enabled&&session->timelines().total==0u,"off query emitted diagnostics");
    plain=RegionSession::Lease{};
    auto query=request();query.gui_request=71u;query.parameter_generation=9u;query.diagnostic_now=fake_clock;
    auto timed=await(session,session->submit(query));const auto& t=timed.result().timeline;
    require(t.enabled&&t.request==71u&&t.parameter_generation==9u&&t.session_id>0&&
        t.submit_us<=t.worker_start_us&&t.worker_start_us<=t.worker_finish_us&&
        t.worker_finish_us<=t.publish_us&&t.publish_us<=t.gui_poll_us,"worker handoff clock/identity is incomplete");
    require(timed.result().selected.members==reference_members&&timed.result().selected.boundaries==reference_boundaries,
        "diagnostic on/off changed complete query output");
    timed=RegionSession::Lease{};
    input->hold=true;input->pause_after=1;query.gui_request=72u;
    const auto cancelled=session->submit(query);until([&]{return input->entered.load();});session->cancel(cancelled);
    input->hold=false;input->pause_after=UINT64_MAX;
    until([&]{return !session->metrics().session_pending;});
    auto rows=session->timelines();bool found=false;
    for(size_t i=0;i<rows.size();++i)if(rows.at(i).request==72u) {
        found=rows.at(i).outcome==PipelineOutcome::Cancelled&&rows.at(i).worker_finish_us>=rows.at(i).worker_start_us;
    }
    require(found&&!session->poll(cancelled),"cancelled worker timing vanished or became publishable");
    query.gui_request=73u;auto reused=await(session,session->submit(query));exact(reused.result(),input,30.f);
    require(session->metrics().cache_builds==1u,"timed cancelled query destroyed ready graph");
    reused=RegionSession::Lease{};
    input->entered=false;input->hold=true;input->pause_after=1;query.gui_request=74u;
    session->submit(query);until([&]{return input->entered.load();});
    query.gui_request=75u;session->submit(query);query.gui_request=76u;const auto replacement=session->submit(query);
    input->hold=false;input->pause_after=UINT64_MAX;auto final=await(session,replacement);exact(final.result(),input,30.f);
    rows=session->timelines();found=false;
    for(size_t i=0;i<rows.size();++i)if(rows.at(i).request==75u)found=rows.at(i).outcome==PipelineOutcome::Cancelled&&
        rows.at(i).worker_start_us==0u&&rows.at(i).publish_us==0u&&rows.at(i).worker_finish_us>=rows.at(i).submit_us;
    require(found,"superseded queued request was hidden or presented as executed");
    final=RegionSession::Lease{};
    for(uint64_t i=0;i<18u;++i){query.gui_request=100u+i;auto row=await(session,session->submit(query));exact(row.result(),input,30.f);}
    rows=session->timelines();require(rows.size()==16u&&rows.overwritten()>0u,"real worker ring grew or hid overwritten records");
    closed(session);session.reset();input.reset();
    reference_members={};reference_members.shrink_to_fit();reference_boundaries={};reference_boundaries.shrink_to_fit();
    require(surface_paint_host_memory().stats().used_bytes==beginning,"timed session changed ownership/release");
}
}
int main()try {helper_cases();session_cases();std::cout<<"Pipeline costs: null clocks, phases, exception, ring, on/off exact output, cancel/handoff and release passed\n";return 0;}
catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
