#include "parameter_recommendation/Geometry.hpp"
#include <iostream>
using namespace Creality::ParameterRecommendation;

int main(int argc,char** argv)
{
  try {
    if(argc!=4)throw std::invalid_argument("EvidenceProbe <cases.json> <assets> <output.json>");
    const auto input=read_json(fs::u8path(argv[1]));const auto path=fs::u8path(argv[2]);
    Json assets={{"mesh",read_json(path/"mesh_analysis.v1.json")},
      {"recommendation",read_json(path/"support_rule_recommendation.v1.json")},
      {"node_rules",read_json(path/"node_rules.v2.json")}};
    Json output=Json::array();
    for(const auto& test:input){
      std::vector<ObjectEvidence> rows;
      for(const auto& value:test.at("rows")){
        ObjectEvidence row;row.instance_id=value.at("id");row.scan_complete=value.value("scan_complete",true);
        row.tip_scan_complete=value.value("tip_scan_complete",true);row.complete=value.value("complete",false);
        row.supplemental_complete=row.complete;row.gravity_triggered=value.value("gravity",false);
        row.footprint=value.value("footprint",100.);row.candidate_area=value.value("candidate_area",0.);
        for(const auto& item:value.at("regions")){
          Region r;r.kind=item.value("kind",std::string("near_horizontal"));r.area=item.at("area");r.raw_area=item.value("raw_area",r.area);
          r.pending=item.value("pending",0.);r.retained=item.value("retained",0.);r.evidence_stage=item.value("evidence_stage",0u);
          r.height_p90=item.value("height",5.);r.resultant=item.value("resultant",1.);r.spread=item.value("spread",0.);
          r.reachable=item.value("reachable",1.);r.suspended_start=item.value("suspended_start",false);row.regions.push_back(r);
        }
        recommend_object(row,test.at("context"),assets);rows.push_back(std::move(row));
      }
      Json result;
      if(test.contains("request"))result=aggregate_objects(test.at("request"),Json::object(),rows,test.value("aliases",Json::object()),assets);
      else result=rows.at(0).to_json();
      result["test_id"]=test.at("id");output.push_back(std::move(result));
    }
    atomic_json(fs::u8path(argv[3]),output);return 0;
  }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}
