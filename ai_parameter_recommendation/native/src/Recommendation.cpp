#include "parameter_recommendation/Geometry.hpp"
#include <algorithm>
#include <set>

namespace Creality { namespace ParameterRecommendation {
namespace {
std::string predict(const Json& rule,double area,double footprint)
{
  const auto kind=rule.value("kind",std::string());
  if(kind=="constant")return rule.value("prediction",std::string("unknown"));
  if(kind!="decision_tree")return "unknown";
  Json node=rule.at("tree");
  for(int depth=0;depth<64;++depth){
    if(node.contains("prediction"))return node.at("prediction");
    const auto metric=node.value("metric",std::string());double value;
    if(metric=="overall.dangerous_area_mm2")value=area;
    else if(metric=="overall.dangerous_area_to_footprint_ratio")value=area/std::max(footprint,1e-9);
    else return "unknown";
    const auto op=node.value("operator",std::string());const double threshold=node.at("threshold");
    if(op!="<=" && op!=">=")return "unknown";
    Json next=node.at((op=="<="?value<=threshold:value>=threshold)?"if_true":"if_false");node=std::move(next);
  }
  return "unknown";
}
Json note(const std::string& source,const std::string& reason,const std::string& confidence,
          const std::string& status,const Json& proof,bool reference=false)
{
  return {{"source",source},{"reason",reason},{"confidence",confidence},
    {"evidence_status",status},{"confidence_evidence",proof},
    {"action",reference?"reference_only":"recommend"}};
}
struct Shape {Json parameters=Json::object();std::string rule;double area=0;};
Shape shape_proposal(const std::vector<Region>& regions,const Json& context,const Json& policy,bool complete)
{
  double total=0,planar=0,height=0;size_t count=0;bool all_clear=true;
  for(const auto& r:regions){
    const bool final=r.required_by_morphology || r.evidence_stage>=3;
    const double retained=final?r.retained:0.;
    const double pending=r.pending+(final?0.:r.retained);
    const double demand=retained+(!complete && r.evidence_stage>=1?.6*pending:0.);
    if(demand<=0)continue;
    total+=demand;height=std::max(height,r.height_p90);++count;
    all_clear &= r.reachable>=policy.at("normal_min_vertical_reachable_share").get<double>();
    if(r.kind=="near_horizontal" && r.resultant>=policy.at("planar_min_resultant").get<double>() &&
       r.spread<=policy.at("planar_max_normal_spread_deg").get<double>())planar+=demand;
  }
  Shape result;if(!count || total<=0)return result;
  result.area=total;result.rule=complete?"T01":"PT01";
  const double share=planar/total;std::string type="tree(auto)",style="tree_organic";
  const bool low=height<=policy.at("normal_max_support_height_mm").get<double>();
  if(share>=policy.at("normal_min_planar_share").get<double>() && low &&
      (complete?all_clear:context.value("support_on_build_plate_only",true))){
    type="normal(auto)";style=share>=policy.at("grid_min_planar_share").get<double>() &&
      planar>=policy.at("grid_min_planar_area_mm2").get<double>()?"grid":"snug";
    result.rule=complete?"T02":"PT02";
  }else if((!complete || all_clear) && share>=policy.at("hybrid_min_planar_share").get<double>() &&
           count>=policy.at("hybrid_min_region_count").get<size_t>()){
    style="tree_hybrid";result.rule=complete?"T03":"PT03";
  }else if(!complete && share>=policy.at("normal_min_planar_share").get<double>() &&
            planar>=policy.at("grid_min_planar_area_mm2").get<double>() && !low){
    style="tree_strong";result.rule="PT04";
  }
  if(context.value("support_type",std::string("normal(auto)")).find("(manual)")!=std::string::npos)
    type.replace(type.find("(auto)"),6,"(manual)");
  result.parameters={{"support_type",type},{"support_style",style}};return result;
}
bool accepted_switch(const ObjectEvidence& row)
{
  if(!row.parameters.contains("enable_support"))return false;
  const auto& decision=row.decisions.at("enable_support");
  if(decision.value("action",std::string())!="recommend")return false;
  const auto source=decision.value("source",std::string());
  return source=="algorithm" || source=="algorithm_gravity" || source=="stage_geometry" || source=="region_geometry_with_severity";
}
}

Json evidence_summary(const ObjectEvidence& row)
{
  double total=0,retained=0,pending=0,parallel=0,unknown=0,shaped=0,margin=0;
  bool trigger=false,start=false;
  for(const auto& r:row.regions){
    const bool final=r.required_by_morphology || r.evidence_stage>=3;
    const double known=final?r.retained:0.,open=r.pending+(final?0.:r.retained);
    total+=r.raw_area>0?r.raw_area:r.area;retained+=known;pending+=open;
    const double pp=r.evidence_stage>=1?open:0.;parallel+=pp;unknown+=r.evidence_stage<1?open:0.;
    if(r.evidence_stage>=1)shaped+=known+.6*pp;
    const double threshold=r.kind=="tip"?2.:6.;
    trigger |= final && open<=1e-9 && known>=threshold;
    start |= final && r.suspended_start && open<=1e-9;
    margin=std::max(margin,(known+.6*pp)/threshold);
  }
  const double active=retained+.6*parallel;
  return {{"candidate_area_mm2",std::max(total,row.candidate_area)},
    {"raw_region_area_mm2",total},{"retained_area_mm2",retained},{"pending_area_mm2",pending},
    {"parallel_pending_area_mm2",parallel},{"unprocessed_area_mm2",unknown},
    {"weighted_demand_mm2",active},{"parallel_pending_weight",.6},
    {"checked_area_share",total>0?std::clamp(1-unknown/total,0.,1.):0.},
    {"shape_area_share",active+unknown>0?shaped/(active+unknown):0.},
    {"largest_weighted_trigger_ratio",margin},{"completed_region_trigger",trigger},
    {"suspended_start_trigger",start},{"tip_candidate_scan_complete",row.tip_scan_complete},
    {"supplemental_checks_complete",row.supplemental_complete},
    {"grading_policy","completed_stage_evidence_v1"},
    {"meaning","工程证据等级，不是打印成功概率"}};
}

void recommend_object(ObjectEvidence& row,const Json& context,const Json& assets)
{
  row.parameters=Json::object();row.decisions=Json::object();
  const auto proof=evidence_summary(row);
  const double retained=proof.at("retained_area_mm2"),pending=proof.at("pending_area_mm2");
  // Python's suspended-start topology participates in the final component
  // policy. Do not promote it from an unfinished component ledger early.
  const bool trigger=proof.at("completed_region_trigger").get<bool>() ||
    (row.complete && proof.at("suspended_start_trigger").get<bool>());
  const auto& rule=assets.at("node_rules").at("nodes").at("support_needed").at("active_rule");
  const auto prediction=predict(rule,retained,row.footprint);
  bool positive=trigger || prediction=="yes" || (row.complete && prediction=="unsure");
  std::string source,confidence,status,reason;
  if(row.gravity_triggered){
    positive=true;source="algorithm_gravity";confidence="high";status="verified_gravity";
    reason="已完成的重心证据独立触发开启，不依赖其他区域完成";
  }else if(row.complete){
    if(!positive && prediction!="no")return;
    source="algorithm";confidence="high";status="complete_geometry";
    reason=positive?"完整几何按面积、独立区域及起点规则触发开启":"全部候选检查完成，剩余几何未触发开启规则";
  }else if(positive){
    const bool stable=trigger || pending<=1e-9;
    source=stable?"stage_geometry":"partial_region_geometry";
    status=trigger?"completed_region_trigger":stable?"stage_rule_trigger":"provisional_serial";
    confidence=trigger?"high":stable && proof.at("checked_area_share").get<double>()>=.6 &&
      proof.at("largest_weighted_trigger_ratio").get<double>()>=1.25?"medium":"low";
    reason=stable?"已完成核心检查的区域触发规则，未完成区域仍单列":"暂时保留区域触发规则，后续检查未完成，仅供参考";
  }else if(!row.regions.empty() && row.scan_complete && row.tip_scan_complete && pending<=1e-9 && retained<=1e-9 && prediction=="no"){
    source="stage_geometry";confidence="high";status="resolved_candidates";
    reason="普通与尖端候选检查已覆盖，剩余有效悬垂为零";
  }else{
    // Always expose a stopped task's best local estimate, without upgrading
    // pending or unscanned geometry to verified support demand/safety.
    const auto provisional=predict(rule,proof.at("weighted_demand_mm2"),row.footprint);
    positive=provisional!="no";
    source="partial_region_geometry";confidence="low";status="provisional_serial";
    reason=row.scan_complete
      ?"按已保留及60%待验证面积暂定开关，未完成检查，仅供参考"
      :"前置扫描未完成，按已有阶段面积暂定开关，不代表已确认安全或需要支撑";
  }
  if(!source.empty()){
    row.parameters["enable_support"]=positive;
    row.decisions["enable_support"]=note(source,reason,confidence,status,proof,source=="partial_region_geometry");
  }
  // Shape references may precede a resolved switch, but never establish ON.
  const auto shape=shape_proposal(row.regions,context,assets.at("recommendation"),row.complete);
  if(row.parameters.value("enable_support",context.value("enable_support",false)) && !shape.parameters.empty())for(auto i=shape.parameters.begin();i!=shape.parameters.end();++i){
    row.parameters[i.key()]=i.value();
    const bool enough=proof.at("checked_area_share").get<double>()>=.6 && proof.at("shape_area_share").get<double>()>=.6;
    auto d=note(row.complete?"algorithm":"stage_geometry",
      row.complete?"完整保留区域的平面占比、高度与竖直采样规则；路径和拆除未验证":"依据阶段形状证据，待串行区域按60%面积加权；路径和拆除未验证",
      row.complete || enough?"medium":"low",row.complete?"complete_shape_rule":"partial_shape_heuristic",proof,!row.complete);
    d["rule_id"]=shape.rule;d["evidence"]={{"computed_area_mm2",shape.area}};
    row.decisions[i.key()]=std::move(d);
  }
}

Json aggregate_objects(const Json& request,const Json& plan,const std::vector<ObjectEvidence>& rows,
                       const Json& aliases,const Json& assets)
{
  (void)plan;
  Json output={{"parameters",Json::object()},{"decisions",Json::object()},{"objects",Json::object()}};
  bool all_complete=!rows.empty(),all_off=!rows.empty(),positive=false;
  bool provisional_on=false;
  size_t completed=0,scanned=0,assessed=0,unique_complete=0;
  double candidate=0,checked=0;std::vector<Region> shape;std::set<std::string> representatives;
  Json supporting=Json::array();
  int positive_grade=0;
  for(const auto& row:rows){
    output["objects"][row.instance_id]=row.to_json();all_complete &= row.complete;completed+=row.complete;
    const bool valid=accepted_switch(row),has=row.parameters.contains("enable_support");
    const bool enabled=has && row.parameters["enable_support"].get<bool>();
    positive |= valid && enabled;all_off &= valid && !enabled;
    provisional_on |= enabled;
    if(valid && enabled){
      supporting.push_back(row.instance_id);
      const auto grade=row.decisions.at("enable_support").value("confidence",std::string("low"));
      positive_grade=std::max(positive_grade,grade=="high"?2:grade=="medium"?1:0);
    }
    if(!(valid && !enabled))shape.insert(shape.end(),row.regions.begin(),row.regions.end());
    if(!aliases.contains(row.instance_id)){
      representatives.insert(row.instance_id);scanned+=row.scan_complete;unique_complete+=row.complete;
      const auto proof=evidence_summary(row);const double raw=proof.at("raw_region_area_mm2"),unknown=proof.at("unprocessed_area_mm2");
      const double area=proof.at("candidate_area_mm2");candidate+=area;
      if(row.complete){checked+=area;++assessed;}
      else if(row.scan_complete && !row.regions.empty()){
        checked+=std::max(0.,raw-unknown);assessed+=unknown<=1e-9;
      }
    }
  }
  const Json coverage={{"unique_object_evidence_coverage",representatives.empty()?0.:double(assessed)/representatives.size()},
    {"full_geometry_object_share",representatives.empty()?0.:double(unique_complete)/representatives.size()},
    {"candidate_checked_area_share",candidate>0?std::clamp(checked/candidate,0.,1.):assessed==representatives.size()?1.:0.},
    {"all_unique_objects_scanned",scanned==representatives.size()},{"unique_objects",representatives.size()},
    {"definition","前置检查证据覆盖，不是完整精算覆盖或准确率；重复实例不稀释未知对象"}};
  if(identity(request).at("scope")=="single_object" && rows.size()==1){
    output["parameters"]=rows[0].parameters;output["decisions"]=rows[0].decisions;
  }else{
    if(positive){
      output["parameters"]["enable_support"]=true;
      output["decisions"]["enable_support"]=note("local_object_evidence","至少一个对象已完成的阶段证据触发开启，其他对象不稀释该需求",positive_grade==2?"high":positive_grade==1?"medium":"low","verified_object_switch",coverage);
      output["decisions"]["enable_support"]["object_ids"]=supporting;
    }else if(all_off){
      output["parameters"]["enable_support"]=false;
      output["decisions"]["enable_support"]=note("local_all_objects_off","所有授权对象均获得足够的本地关闭证据","high","all_objects_resolved_off",coverage);
    }else if(!rows.empty()){
      output["parameters"]["enable_support"]=provisional_on;
      output["decisions"]["enable_support"]=note("partial_region_geometry",
        "按目标对象阶段暂定开关汇总，仍有对象证据不足，仅供参考",
        "low","provisional_serial",coverage,true);
    }
    const bool enough=!representatives.empty() && coverage["all_unique_objects_scanned"]==true &&
      coverage["unique_object_evidence_coverage"].get<double>()>=.8 && coverage["candidate_checked_area_share"].get<double>()>=.8;
    if(positive && enough){
      auto shape_context=request["support_context"]["current_parameters"];
      // Python's plate shape summary intentionally uses no placement switch;
      // it is a shape hint, not a build-plate-only recommendation.
      shape_context.erase("support_on_build_plate_only");
      const auto value=shape_proposal(shape,shape_context,assets.at("recommendation"),false);
      for(auto i=value.parameters.begin();i!=value.parameters.end();++i){
        output["parameters"][i.key()]=i.value();
        auto d=note("local_completed_shape_heuristic","独立对象与候选面积证据均覆盖至少80%，采用阶段形状参考；路径与拆除未验证","low","plate_shape_coverage80",coverage,true);
        d["rule_id"]=value.rule;d["evidence"]={{"computed_area_mm2",value.area}};output["decisions"][i.key()]=std::move(d);
      }
    }
  }
  const auto feedback=request.value("feedback",Json::object());
  if(feedback.is_object())for(const auto& key:feedback.value("preserve_parameters",Json::array())){
    const auto k=key.get<std::string>();output["parameters"].erase(k);output["decisions"].erase(k);
    for(auto& obj:output["objects"]){obj["parameters"].erase(k);obj["decisions"].erase(k);obj["computation"]["evidence_available"]=!obj["parameters"].empty();}
  }
  if(identity(request).at("scope")=="plate" && output["parameters"].contains("support_type")){
    const auto global=request["support_context"]["current_parameters"]["support_type"].get<std::string>();bool mixed=false;
    for(const auto& id:request["support_context"]["target_instance_ids"])
      mixed |= (effective_parameters(request,id)["support_type"].get<std::string>().find("(manual)")!=std::string::npos)!=(global.find("(manual)")!=std::string::npos);
    if(mixed)for(const auto* key:{"support_type","support_style"}){output["parameters"].erase(key);output["decisions"].erase(key);}
  }
  output["computation"]={{"all_complete",all_complete},{"evidence_available",!output["parameters"].empty() ||
    std::any_of(rows.begin(),rows.end(),[](const auto& r){return !r.parameters.empty();})},
    {"instances",rows.size()},{"complete_instances",completed},{"unique_jobs",representatives.size()},
    {"aliases",aliases},{"stop_policy","external_stop"},{"coverage",coverage},
    {"evidence_policy","completed_stage_evidence_v1"}};
  output["computation"]["switch_evidence_sufficient"]=output["decisions"].contains("enable_support") &&
    output["decisions"]["enable_support"].value("action",std::string())=="recommend";
  return output;
}
}}
