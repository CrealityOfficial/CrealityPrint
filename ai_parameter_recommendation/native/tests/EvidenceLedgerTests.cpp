#include "parameter_recommendation/EvidenceLedger.hpp"
#include "FixtureMesh.hpp"
#include <condition_variable>
#include <future>
#include <thread>
#include <stdexcept>

using namespace Creality::ParameterRecommendation;
namespace {
void check(bool value,const char* message) { if(!value)throw std::runtime_error(message); }
Region patch(double area,bool resolved) {
  Region r;r.area=r.raw_area=area;r.pending=resolved?0:area;
  r.retained=resolved?area:0;r.evidence_stage=resolved?3:0;return r;
}
Json rules(const fs::path& assets) {
  return {{"mesh",read_json(assets/"mesh_analysis.v1.json")},
    {"recommendation",read_json(assets/"support_rule_recommendation.v1.json")},
    {"node_rules",read_json(assets/"node_rules.v2.json")}};
}
}

void run_evidence_ledger_regressions(const fs::path& assets)
{
  ObjectEvidence base;base.instance_id="ledger-object";base.total_faces=12;
  base.scanned_faces=12;base.scan_complete=true;base.footprint=100;
  auto already_stopped=std::make_shared<std::atomic<bool>>(false);
  EvidenceLedger initializing(already_stopped,base);
  auto initialized=initializing.freeze();
  check(initialized.progress.metadata.instance_id==base.instance_id,
        "Stop racing task initialization retains bound object identity");
  check(initialized.slots.empty() && initialized.progress.completed_commits==0,
        "Identity initialization never fabricates completed evidence");
  auto ledger=std::make_shared<EvidenceLedger>();
  ledger->reset_regions(base,{{patch(10,false)},{patch(100,false)}});
  const auto epoch=ledger->begin_stage("core_evidence",2);
  std::mutex mutex;std::condition_variable changed;
  bool committed=false,pending=false,release=false,late_accepted=true;
  std::thread completed([&]{
    auto parts=std::make_shared<const std::vector<Region>>(std::vector<Region>{patch(10,true)});
    check(ledger->commit_region(0,parts,epoch,"core_evidence",true),"Completed record accepted");
    std::unique_lock<std::mutex> lock(mutex);committed=true;changed.notify_all();
    changed.wait(lock,[&]{return release;}); // full snapshot publisher stalled
  });
  std::thread unfinished([&]{
    {std::unique_lock<std::mutex> lock(mutex);pending=true;changed.notify_all();changed.wait(lock,[&]{return release;});}
    auto parts=std::make_shared<const std::vector<Region>>(std::vector<Region>{patch(100,true)});
    late_accepted=ledger->commit_region(1,parts,epoch,"core_evidence",true);
  });
  {std::unique_lock<std::mutex> lock(mutex);changed.wait(lock,[&]{return committed&&pending;});}
  auto future=std::async(std::launch::async,[&]{return ledger->freeze();});
  const bool timely=future.wait_for(std::chrono::milliseconds(250))==std::future_status::ready;
  {std::lock_guard<std::mutex> lock(mutex);release=true;}changed.notify_all();
  completed.join();unfinished.join();auto frozen=future.get();
  check(timely,"Stop must not await publisher or unfinished geometry");
  check(!late_accepted,"Post-cutoff completion must not mutate sealed result");
  check(frozen.progress.completed_commits==1,"Only committed completion counted");
  check(frozen.progress.metadata.stage_progress["core_evidence"]["completed"]==1,"Count follows durable in-memory commit");
  const auto result=frozen.materialize({{"enable_support",false}},rules(assets));
  check(result.parameters.value("enable_support",false),"Unpublished completed ON evidence survives cutoff");
  check(result.regions[0].retained==10&&result.regions[1].pending==100,"Unfinished job is not fabricated");
  check(result.to_json()==frozen.materialize({{"enable_support",false}},rules(assets),true).to_json(),
        "Compact stop materialization preserves exact wire evidence");
  check(ledger->freeze().progress.sequence==frozen.progress.sequence,"Repeated freeze is stable");

  auto generations=std::make_shared<EvidenceLedger>();
  generations->reset_regions(base,{{patch(10,false)}});
  auto old=generations->begin_stage("bridge",1);auto next=generations->begin_stage("core_evidence",1);
  auto record=std::make_shared<const std::vector<Region>>(std::vector<Region>{patch(10,true)});
  check(!generations->commit_region(0,record,old,"bridge",true),"Obsolete stage cannot replace current ledger");
  check(generations->commit_region(0,record,next,"core_evidence",true),"Current stage completion accepted");
  generations->commit_region(0,record,next,"core_evidence",true);
  check(generations->progress().completed_commits==1,"Duplicate completion not counted twice");

  // All objects share one cutoff gate, independent of their preview locks.
  auto gate=std::make_shared<std::atomic<bool>>(true);
  EvidenceLedger one(gate),two(gate);one.reset_regions(base,{{patch(10,false)}});two.reset_regions(base,{{patch(10,false)}});
  auto e1=one.begin_stage("core_evidence",1),e2=two.begin_stage("core_evidence",1);
  one.commit_region(0,record,e1,"core_evidence",true);one.freeze();
  check(!two.commit_region(0,record,e2,"core_evidence",true),"One cutoff covers other object ledgers");

  // Exercise the actual geometry callback path with its full publisher blocked.
  const auto root=fs::temp_directory_path()/("ledger-test-"+sha256(std::to_string(Clock::now().time_since_epoch().count())).substr(0,12));
  const auto mesh=NativeFixture::bridge(40);NativeFixture::write_snapshot(root,mesh,"object-1");
  auto live=std::make_shared<EvidenceLedger>();Interrupt stop;stop.executor=std::make_shared<RegionExecutor>(2);
  bool blocked=false,unblock=false;std::exception_ptr failure;
  std::thread geometry([&]{
    try {
      analyze_object(root,"object-1",mesh.faces.size(),{{"layer_height_mm",.2},{"enable_support",false}},rules(assets),stop,
        [&](const ObjectEvidence&){
          if(live->progress().completed_commits>0){
            std::unique_lock<std::mutex> lock(mutex);
            if(!blocked){blocked=true;changed.notify_all();changed.wait(lock,[&]{return unblock;});}
          }
        },{},live);
    }catch(...){failure=std::current_exception();}
  });
  bool reached=false;
  {std::unique_lock<std::mutex> lock(mutex);reached=changed.wait_for(lock,std::chrono::seconds(10),[&]{return blocked;});}
  auto begin=Clock::now();auto sealed=live->freeze();auto elapsed=Clock::now()-begin;
  stop.stop=true;
  {std::lock_guard<std::mutex> lock(mutex);unblock=true;}changed.notify_all();geometry.join();
  if(failure)std::rethrow_exception(failure);
  check(reached,"Actual geometry reaches a committed-but-unpublished record");
  check(elapsed<std::chrono::milliseconds(250),"Actual geometry publisher cannot block freeze");
  check(sealed.progress.completed_commits>0,"Actual completed records retained despite blocked publication");
  const auto full=sealed.materialize({{"layer_height_mm",.2},{"enable_support",false}},rules(assets));
  const auto compact=sealed.materialize({{"layer_height_mm",.2},{"enable_support",false}},rules(assets),true);
  check(full.to_json()==compact.to_json(),"Actual geometry compact seal preserves parameters, evidence and area accounts");
}
