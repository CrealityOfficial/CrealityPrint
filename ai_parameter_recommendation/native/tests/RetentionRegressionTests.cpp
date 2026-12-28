#include "FixtureMesh.hpp"
#include "parameter_recommendation/EvidenceLedger.hpp"
#include "parameter_recommendation/Runtime.hpp"
#include <set>
#include <stdexcept>

namespace {
using namespace Creality::ParameterRecommendation;
void check(bool value, const char* message)
{
  if (!value) throw std::runtime_error(message);
}
void prepare(Mesh& mesh, const Interrupt& stop)
{
  mesh.lower = mesh.upper = mesh.vertices.front();
  for (const auto& v : mesh.vertices) {
    mesh.lower = mesh.lower.cwiseMin(v);
    mesh.upper = mesh.upper.cwiseMax(v);
  }
  mesh.prepare(stop); mesh.adjacency(stop);
}
Json rules(const fs::path& assets)
{
  return {{"mesh", read_json(assets / "mesh_analysis.v1.json")},
    {"recommendation", read_json(assets / "support_rule_recommendation.v1.json")},
    {"node_rules", read_json(assets / "node_rules.v2.json")}};
}
Region region(const Mesh& mesh, const std::vector<uint32_t>& faces)
{
  Region r; r.kind = "tip"; r.faces = faces; update_shape(r, mesh);
  return r;
}
Mesh pendant()
{
  Mesh mesh;
  mesh.vertices = {Vec3(0,0,5), Vec3(-1,-1,6), Vec3(1,-1,6),
    Vec3(1,1,6), Vec3(-1,1,6)};
  for (uint32_t i=1; i<=4; ++i) mesh.faces.emplace_back(0,i%4+1,i);
  mesh.faces.emplace_back(1,2,3); mesh.faces.emplace_back(1,3,4);
  // Separate bed-contact solid establishes the real object lower bound.
  auto bed=NativeFixture::bridge(8);
  const auto offset=uint32_t(mesh.vertices.size());
  for(auto p:bed.vertices){p.x()+=100;mesh.vertices.push_back(p);}
  for(auto f:bed.faces){f.array()+=offset;mesh.faces.push_back(f);}
  return mesh;
}
ObjectEvidence evidence(const Mesh& mesh, Region r)
{
  ObjectEvidence row; row.instance_id="retention-object";
  row.scan_complete=true; row.scanned_faces=row.total_faces=mesh.faces.size();
  row.candidate_area=r.area; row.footprint=100; row.regions.push_back(std::move(r));
  return row;
}
}

void run_retention_regressions(const Creality::ParameterRecommendation::fs::path& assets)
{
  using namespace Creality::ParameterRecommendation;
  const Json context={{"layer_height_mm",.2},{"enable_support",false}};
  auto policy=rules(assets);
  Interrupt stop; stop.executor=std::make_shared<RegionExecutor>(2);
  stop.deadline=Clock::now()+std::chrono::seconds(30);
  auto mesh=pendant(); prepare(mesh,stop);
  auto tip=region(mesh,{0,1,2,3});
  const auto positive=tip_morphology_filter(mesh,tip,policy["mesh"],context,stop);
  check(positive.evidence.value("morphology_is_tip",false) &&
    positive.retain_region && positive.safe_faces.empty(),
    "Confirmed tip is positive retention, never a safe-face exclusion");
  SpatialQueries solid(mesh,stop);
  auto row=evidence(mesh,tip);
  review_region_jobs(row,mesh,context,policy,solid,stop,[](const auto&){});
  double retained=0; std::set<uint32_t> faces;
  for(const auto& r:row.regions) if(r.retained>0){
    retained+=r.retained;
    for(auto f:r.faces)check(faces.insert(f).second,"Ridge discovery must not duplicate retained tip faces");
    check(r.required_by_morphology && r.stage=="tip_morphology_retained",
      "Later filters cannot remove or reclassify confirmed tip evidence");
  }
  check(row.complete && std::abs(retained-tip.area)<1e-8,
    "Confirmed tip remains fully retained after all stages");
  check(row.stage_progress["local_support"]["submitted"]==0 &&
    row.stage_progress["core_finalize"]["submitted"]==0,
    "Terminal morphology proof does not schedule later exclusion jobs");

  auto flat=NativeFixture::bridge(8,true);prepare(flat,stop);
  std::vector<uint32_t> underside;
  for(uint32_t i=0;i<flat.faces.size();++i)
    if(flat.normals[i].z()<-.99 && flat.centers[i].z()>7)underside.push_back(i);
  auto general=region(flat,underside);
  for(bool deferred:{false,true}){
    general.checks["tip_morphology_deferred"]=deferred;
    const auto no_match=tip_morphology_filter(flat,general,policy["mesh"],context,stop);
    check(!no_match.evidence.value("morphology_is_tip",true) &&
      no_match.safe_faces.empty() && !no_match.retain_region && no_match.verified,
      "Non-tip and merge-deferred candidates continue checking without exclusion or forced retention");
  }
  // Isolate the no-proof path: if every exclusion is disabled/inapplicable,
  // finalisation must keep the original candidate area, including small bands.
  auto no_proof=policy;
  for(const char* key:{"progressive_closure_enabled","thin_supported_filter_enabled",
    "bridge_thin_band_enabled","local_slope_filter_enabled",
    "local_slope_layer_fallback_enabled","narrow_side_overhang_enabled",
    "residual_internal_enabled"})no_proof["mesh"][key]=false;
  no_proof["mesh"]["circular_extension_min_faces"]=100000;
  SpatialQueries flat_solid(flat,stop);
  auto survivor=evidence(flat,general);
  review_region_jobs(survivor,flat,context,no_proof,flat_solid,stop,[](const auto&){});
  double survivor_area=0;
  for(const auto& r:survivor.regions)survivor_area+=r.retained;
  check(survivor.complete && std::abs(survivor_area-general.area)<1e-8,
    "A completed candidate without a valid exclusion retains its full area");
  check(survivor.stage_progress["local_support"]["submitted"]!=0 &&
    survivor.stage_progress["narrow_side"]["submitted"]!=0,
    "A failed morphology match reaches the later checks");
  check(survivor.parameters.value("enable_support",false),
    "Remaining candidate evidence reaches the recommendation");

  // Even a stale scalar-only stage-2 account must not become a completed
  // positive. Evidence classification is checked at the consumer boundary.
  auto provisional=evidence(flat,general);
  auto& provisional_region=provisional.regions.front();
  provisional_region.retained=provisional_region.area;
  provisional_region.pending=0;
  provisional_region.evidence_stage=2;
  recommend_object(provisional,context,no_proof);
  const auto provisional_summary=evidence_summary(provisional);
  check(provisional_summary["retained_area_mm2"]==0 &&
    provisional_summary["pending_area_mm2"].get<double>()>0 &&
    !provisional_summary["completed_region_trigger"].get<bool>() &&
    provisional.parameters.at("enable_support").is_boolean() &&
    provisional.decisions["enable_support"]["action"]=="reference_only" &&
    !provisional.to_json()["computation"]["switch_evidence_sufficient"].get<bool>(),
    "Core-only evidence returns a provisional Boolean, never a reliable conclusion");

  {
    Interrupt cutoff;cutoff.executor=std::make_shared<RegionExecutor>(2);
    auto ledger=std::make_shared<EvidenceLedger>();
    auto core=evidence(flat,general);
    try{
      review_region_jobs(core,flat,context,no_proof,flat_solid,cutoff,
        [&](const auto& value){
          for(const auto& r:value.regions)
            if(r.stage=="core_checks_pending_refinement")cutoff.stop=true;
        },{},ledger);
    }catch(const Interrupted&){}
    check(cutoff.stop.load(),"Fixture reaches core completion before supplemental checks");
    const auto sealed=ledger->freeze().materialize(context,no_proof,true);
    const auto summary=evidence_summary(sealed);
    check(!sealed.complete && summary["retained_area_mm2"]==0 &&
      summary["pending_area_mm2"].get<double>()>0 &&
      sealed.parameters.at("enable_support").is_boolean() &&
      sealed.decisions["enable_support"]["action"]=="reference_only",
      "Stopping after core checks cannot promote provisional evidence");
  }

  // Stop after the same classification, before later verification. The ledger
  // must preserve the distinction between a positive proof and an open check.
  for(bool confirmed:{false,true}){
    Interrupt cutoff;cutoff.executor=std::make_shared<RegionExecutor>(2);
    auto ledger=std::make_shared<EvidenceLedger>();
    auto pending=evidence(confirmed?mesh:flat,confirmed?tip:general);
    try{
      review_region_jobs(pending,confirmed?mesh:flat,context,no_proof,
        confirmed?solid:flat_solid,cutoff,[&](const auto& value){
          for(const auto& r:value.regions)
            if(r.checks.contains("tip_morphology") &&
               r.checks["tip_morphology"].contains("morphology_is_tip"))
              cutoff.stop=true;
        },{},ledger);
    }catch(const Interrupted&){}
    const auto frozen=ledger->freeze();
    check(cutoff.stop.load(),"Stop fixture reaches the actual morphology publication");
    const auto sealed=frozen.materialize(context,no_proof);
    double known=0,unknown=0;
    for(const auto& r:sealed.regions){known+=r.retained;unknown+=r.pending;}
    check(!sealed.complete,"Stop cannot fabricate completion of later stages");
    check(confirmed?known>0 && unknown==0:known==0 && unknown>0,
      "Stop keeps confirmed retention and unfinished checks distinct");
    const auto compact=frozen.materialize(context,no_proof,true);
    check(compact.to_json()==sealed.to_json(),
      "Compact wire result preserves morphology retention and pending evidence");
    for(const auto& r:compact.regions)
      if(r.retained>0)check(r.required_by_morphology,
        "Compact stop materialisation preserves the terminal morphology marker");
    check(sealed.to_json()==ledger->freeze().materialize(context,no_proof).to_json(),
      "Repeated stop materialisation returns the same retained evidence");
  }
}

void run_provisional_regressions(const Creality::ParameterRecommendation::fs::path& assets)
{
  using namespace Creality::ParameterRecommendation;
  const auto policy=rules(assets);
  const Json context={{"enable_support",false},{"support_type","normal(auto)"}};
  auto proposal=[&](const std::string& id,double pending){
    ObjectEvidence row;row.instance_id=id;row.footprint=100;
    row.scan_complete=true;row.candidate_area=pending;
    Region r;r.area=r.raw_area=r.pending=pending;r.evidence_stage=1;
    row.regions.push_back(r);recommend_object(row,context,policy);return row;
  };
  auto on=proposal("object-1",20),off=proposal("object-2",.01);
  check(on.parameters["enable_support"]==true && off.parameters["enable_support"]==false,
    "The deployed tree yields both provisional ON and provisional OFF");
  for(const auto* row:{&on,&off}){
    const auto wire=row->to_json();
    check(wire["decisions"]["enable_support"]["action"]=="reference_only" &&
      wire["decisions"]["enable_support"]["confidence"]=="low" &&
      wire["computation"]["switch_evidence_sufficient"]==false &&
      wire["computation"]["all_complete"]==false,
      "Tentative values carry explicit low-evidence flags without completing geometry");
  }
  ObjectEvidence empty;empty.instance_id="not-started";
  recommend_object(empty,context,policy);
  check(empty.parameters["enable_support"].is_boolean() &&
    empty.decisions["enable_support"]["action"]=="reference_only",
    "An early stop also has a bound provisional Boolean");
  ObjectEvidence verified=off;verified.regions[0].retained=20;verified.regions[0].pending=0;
  verified.regions[0].evidence_stage=3;recommend_object(verified,context,policy);
  check(verified.parameters["enable_support"]==true &&
    verified.to_json()["computation"]["switch_evidence_sufficient"]==true,
    "Completed positive evidence keeps its original fusion authority");
  auto request=NativeFixture::request("provisional-plate",12);request["task"]="global_initial";
  request["objects"]["object-2"]=request["objects"]["object-1"];
  request["support_context"]["target_instance_ids"]=Json::array({"object-1","object-2"});
  const auto aggregate=aggregate_objects(request,compute_plan(request),{on,off},Json::object(),policy);
  check(aggregate["parameters"]["enable_support"]==true &&
    aggregate["decisions"]["enable_support"]["action"]=="reference_only" &&
    aggregate["computation"]["switch_evidence_sufficient"]==false,
    "Plate provisional OR must not become verified local_object_evidence");
  auto complete_off=off;complete_off.instance_id="object-1";complete_off.complete=true;complete_off.regions.clear();
  recommend_object(complete_off,context,policy);
  const auto unknown_off=aggregate_objects(request,compute_plan(request),{complete_off,off},Json::object(),policy);
  check(unknown_off["parameters"]["enable_support"]==false &&
    unknown_off["decisions"]["enable_support"]["action"]=="reference_only",
    "One provisional OFF prevents a verified all-objects-OFF claim");
  const auto verified_on=aggregate_objects(request,compute_plan(request),{on,verified},Json::object(),policy);
  check(verified_on["parameters"]["enable_support"]==true &&
    verified_on["computation"]["switch_evidence_sufficient"]==true,
    "One verified ON still suffices for plate support despite provisional peers");
}
