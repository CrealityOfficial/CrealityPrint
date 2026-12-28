#include "parameter_recommendation/Runtime.hpp"
#include <iostream>
#include <stdexcept>
#include "FixtureMesh.hpp"
#include <sstream>
#include <limits>

using namespace Creality::ParameterRecommendation;
void run_section_regressions(const fs::path& assets);
void run_edge_index_regressions();
void run_evidence_ledger_regressions(const fs::path& assets);
void run_retention_regressions(const fs::path& assets);
void run_provisional_regressions(const fs::path& assets);
void
require(bool value, const char* text)
{
  if (!value)
    throw std::runtime_error(text);
}

void
run_current_parameter_bounds_regressions()
{
  const std::vector<std::pair<std::string, Json>> legal{
    {"support_threshold_angle", 1}, {"support_threshold_angle", 90},
    {"support_top_z_distance", 0.0}, {"support_top_z_distance", .05},
    {"support_top_z_distance", .08}, {"support_top_z_distance", .5},
    {"support_top_z_distance", 1.0}, {"support_object_xy_distance", 0.0},
    {"support_object_xy_distance", .1}, {"support_object_xy_distance", 2.0},
    {"support_object_xy_distance", 10.0}, {"support_speed", 1.0},
    {"support_speed", 10.0}, {"support_speed", 350.0}, {"support_speed", 600.0}};
  for (const auto& task : {"single_initial", "global_initial", "single_feedback",
                            "global_feedback", "global_support"}) {
    for (const auto& setting : legal) {
      auto request = NativeFixture::request("legal-current-bounds", 12);
      request["task"] = task;
      auto& sc = request["support_context"];
      sc["current_parameters"][setting.first] = setting.second;
      sc["object_parameter_overrides"]["object-1"][setting.first] = setting.second;
      require(normalize_request(request) == request,
              "Legal software current values must retain their exact values");
    }
  }
  const std::vector<std::pair<std::string, Json>> invalid{
    {"support_threshold_angle", 0}, {"support_threshold_angle", 91},
    {"support_threshold_angle", 30.5}, {"support_top_z_distance", -.01},
    {"support_object_xy_distance", -.01}, {"support_object_xy_distance", 10.01},
    {"support_speed", 0}, {"support_speed", true},
    {"support_top_z_distance", std::numeric_limits<double>::infinity()},
    {"support_speed", std::numeric_limits<double>::quiet_NaN()}};
  for (const auto& setting : invalid) {
    auto request = NativeFixture::request("invalid-current-bounds", 12);
    request["support_context"]["current_parameters"][setting.first] = setting.second;
    bool rejected = false;
    try { normalize_request(request); }
    catch (const std::invalid_argument&) { rejected = true; }
    require(rejected, "Malformed or out-of-software-range current value accepted");
  }
}

void
run_local_cleanup_regressions(Runtime& runtime, const fs::path& root)
{
  const auto mesh = NativeFixture::bridge(45, true);
  const auto snapshot = root / "cleanup-snapshot";
  NativeFixture::write_snapshot(snapshot, mesh, "object-1");
  const auto request = NativeFixture::request("local-cleanup-only", mesh.faces.size());
  auto context = NativeFixture::context(root, snapshot, request);
  context["frozen_snapshot"] = false;
  context["current_guard_file"] = (root / "missing-scene-guard.json").u8string();
  runtime.dispatch("start", {{"request", request}, {"compute_plan", compute_plan(request)},
                             {"local_context", context}});
  const auto cleanup = runtime.dispatch("cancel", {{"local_task_id", "local-cleanup-only"},
                                                   {"reason", "local_cleanup_requested"}});
  require(cleanup.at("state") == "completed", "Cleanup must seal a local result");
  const auto result = cleanup.at("local_result");
  validate_local(result, request);
  require(result.at("status") != "canceled" && result.at("status") != "stale",
          "Local cleanup must not cancel the recommendation or reject a scene");
  require(result.at("objects").contains("object-1"),
          "Early cleanup must retain the bound object's provisional suggestion");
  require(runtime.dispatch("stop_and_recommend", {{"local_task_id", "local-cleanup-only"},
            {"stop_event_id", stop_id(request)}}) == result,
          "Normal stop after cleanup must return the identical sealed result");
  require(runtime.dispatch("cancel", {{"local_task_id", "local-cleanup-only"},
            {"reason", "duplicate_cleanup"}}).at("local_result") == result,
          "Repeated cleanup must preserve evidence and result");
  bool rejected = false;
  try { runtime.dispatch("cancel", {{"local_task_id", "unknown-cleanup-task"}}); }
  catch (const std::invalid_argument&) { rejected = true; }
  require(rejected, "Cleanup must retain task identity validation");
}
int
main(int argc, char** argv)
{
  try {
    std::cerr << "native-tests: start\n" << std::flush;
    require(argc == 2, "Expected asset directory");
    run_current_parameter_bounds_regressions();
    std::cerr << "native-tests: software current parameter bounds\n" << std::flush;
    run_edge_index_regressions();
    run_evidence_ledger_regressions(fs::u8path(argv[1]));
    std::cerr << "native-tests: live ledger cutoff and blocked publication\n" << std::flush;
    std::cerr << "native-tests: edge index/full-scan equivalence\n" << std::flush;
    run_section_regressions(fs::u8path(argv[1]));
    run_retention_regressions(fs::u8path(argv[1]));
    run_provisional_regressions(fs::u8path(argv[1]));
    std::cerr << "native-tests: provisional switch and evidence authority\n" << std::flush;
    std::cerr << "native-tests: morphology retention, surviving candidates and stop ledger\n" << std::flush;
    std::cerr << "native-tests: section continuation and bridge rounding\n" << std::flush;
    require(
      sha256("abc") ==
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
      "SHA256 reference");
    std::cerr << "native-tests: sha256\n" << std::flush;
    require(canonical_json(Json{
              { "b", 2 }, { "a", Json::array({ true, 1.0, "中文" }) } }) ==
              "{\"a\": [true, 1.0, \"中文\"], \"b\": 2}",
            "Python-compatible canonical JSON");
    for (const auto& number : std::vector<std::pair<double, std::string>>{
           {17.29999924, "17.29999924"},
           {-0.0, "-0.0"}, {1e-4, "0.0001"}, {1e-5, "1e-05"},
           {1e15, "1000000000000000.0"}, {1e16, "1e+16"},
           {0.30000000000000004, "0.30000000000000004"},
           {std::numeric_limits<double>::max(), "1.7976931348623157e+308"},
           {std::numeric_limits<double>::denorm_min(), "5e-324"}})
      require(canonical_json(Json(number.first)) == number.second,
              "Python float spelling preserves cross-language request identity");
    require(valid_style("normal(manual)", "grid") &&
              valid_style("tree(manual)", "tree_organic") &&
              !valid_style("normal(auto)", "tree_hybrid"),
            "Type/style compatibility");
    require(weighted_percentile({ { 1, 1 }, { 10, 9 } }, .9) == 10,
            "Weighted percentile");
    require(scheduling_precedes(false,0,2,0,1000000,true,2,0,100,12),
            "Every initial scan precedes detailed geometry");
    require(scheduling_precedes(true,2,30,1,1000000,true,4,0,100,12),
            "Common evidence precedes specialised expensive work");
    require(scheduling_precedes(false,0,0,0,1000000,false,0,1,0,12),
            "Chunk rotation precedes repeated dispatch of a small object");
    require(scheduling_priority("core_evidence") < scheduling_priority("local_slope"),
            "Core evidence is available before supplemental surface proofs");
    Interrupt stop;
    stop.stop = true;
    bool rejected = false;
    try {
      stop.check();
    } catch (const Interrupted&) {
      rejected = true;
    }
    require(rejected, "Stop checkpoint");
    const auto root =
      fs::temp_directory_path() /
      ("ai-native-tests-" +
       sha256(std::to_string(Clock::now().time_since_epoch().count()))
         .substr(0, 12));
    Runtime runtime(root, fs::u8path(argv[1]));
    auto caps = runtime.dispatch("capabilities", Json::object());
    std::cerr << "native-tests: capabilities\n" << std::flush;
    require(caps["protocol"] == "local-compute.v3" &&
              caps["cloud_AI"] == false && caps["local_fusion"] == false,
            "Calculation-only capabilities");
    rejected = false;
    try {
      runtime.dispatch("recommend", { { "AI_candidate", true } });
    } catch (const std::invalid_argument&) {
      rejected = true;
    }
    require(rejected, "AI candidates rejected locally");
    run_local_cleanup_regressions(runtime, root);
    std::cerr << "native-tests: local cleanup and scene guard isolation\n" << std::flush;
    {
      auto request = NativeFixture::request("full-workflow-envelope", 12);
      auto& current = request["support_context"]["current_parameters"];
      current["wall_loops"] = 4;
      current["wall_generator"] = "classic";
      current["detect_thin_wall"] = false;
      current["outer_wall_speed"] = 43.0;
      request["support_context"]["object_parameter_overrides"]["object-1"] =
        {{"brim_width", 5}, {"outer_wall_speed", 40.0}};
      require(normalize_request(request) == request,
              "Shared workflow values retained without changing request hash");
      request["support_context"]["current_parameters"]["unknown_setting"] = 1;
      bool unknown_rejected = false;
      try { normalize_request(request); }
      catch (const std::invalid_argument&) { unknown_rejected = true; }
      require(unknown_rejected, "Unknown workflow parameter rejected");
    }
    for(const auto& scenario:std::vector<std::tuple<std::string,double,bool,bool>>{{"short-bridge",8,false,false},{"boundary-bridge",20,false,false},{"long-bridge",40,false,true},{"narrow-cantilever",.5,true,false},{"wide-cantilever",8,true,true}}) {
        const auto id=std::get<0>(scenario);const auto mesh=NativeFixture::bridge(std::get<1>(scenario),std::get<2>(scenario));const auto snapshot=root/"snapshots"/id;NativeFixture::write_snapshot(snapshot,mesh,"object-1");auto req=NativeFixture::request(id,mesh.faces.size());auto ctx=NativeFixture::context(root,snapshot,req);const auto plan=compute_plan(req);
        const auto started=Clock::now();runtime.dispatch("start",{{"request",req},{"compute_plan",plan},{"local_context",ctx}});require(std::chrono::duration<double>(Clock::now()-started).count()<1,"Nonblocking start");
        const auto deadline=Clock::now()+std::chrono::seconds(12);bool finished=false;
        while(Clock::now()<deadline){const auto status=runtime.dispatch("get_status",{{"local_task_id",id}});if(status["progress"]["geometry_finished"]==true){finished=true;break;}std::this_thread::sleep_for(std::chrono::milliseconds(10));}require(finished,"Constructed geometry completes within deadline");
        const auto stop_begin=Clock::now();const auto result=runtime.dispatch("stop_and_recommend",{{"local_task_id",id},{"stop_event_id",stop_id(req)}});require(std::chrono::duration<double>(Clock::now()-stop_begin).count()<1,"Fast independent cutoff");require(result["status"]=="complete" && result["parameters"]["enable_support"]==std::get<3>(scenario),"Bridge/cantilever classification");
        if(std::get<3>(scenario))require(result["parameters"]["support_type"]=="normal(manual)","Manual mode preserved in family recommendation");validate_local(result,req);
        require(result==runtime.dispatch("stop_and_recommend",{{"local_task_id",id},{"stop_event_id",stop_id(req)}}),"Idempotent result after stop");
        require(result==runtime.dispatch("cancel",{{"local_task_id",id},{"reason","after_completed"}}).at("local_result"),"Cleanup preserves an already completed result");
        auto diagnostic = result;
        diagnostic["algorithm_version"] = "future-implementation";
        validate_local(diagnostic, req);
        diagnostic.erase("algorithm_version");
        validate_local(diagnostic, req);
    }
    {
      const auto mesh = NativeFixture::bridge(40);
      auto request = NativeFixture::request("three-object-scheduling", mesh.faces.size());
      request["task"] = "global_initial";
      const auto object = request["objects"]["object-1"];
      request["objects"] = Json::object();
      request["support_context"]["target_instance_ids"] = Json::array();
      Json snapshots = Json::array();
      for (int i = 0; i < 3; ++i) {
        const auto id = "parallel-object-" + std::to_string(i);
        const auto path = root / "three-object-snapshots" / id;
        NativeFixture::write_snapshot(path, mesh, id);
        request["objects"][id] = object;
        request["support_context"]["target_instance_ids"].push_back(id);
        snapshots.push_back({{"instance_id", id}, {"snapshot", path.u8string()}});
      }
      auto context = NativeFixture::context(root, root, request);
      context["objects"] = snapshots;
      runtime.dispatch("start", {{"request", request},
        {"compute_plan", compute_plan(request)}, {"local_context", context}});
      const auto deadline = Clock::now() + std::chrono::seconds(12);
      bool finished = false;
      while (Clock::now() < deadline) {
        auto status = runtime.dispatch("get_status", {{"local_task_id", "three-object-scheduling"}});
        if (status["progress"]["geometry_finished"] == true) { finished = true; break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
      require(finished, "Three-object admission must not starve shared region workers");
      const auto result = runtime.dispatch("stop_and_recommend", {
        {"local_task_id", "three-object-scheduling"}, {"stop_event_id", stop_id(request)}});
      require(result["computation"]["all_complete"] == true &&
              result["computation"]["unique_jobs"] == 3,
              "All three independent geometry jobs finish without fuzzy reuse");
    }
    std::istringstream invalid("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":7}\n{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"capabilities\"}\n");std::ostringstream output;serve(invalid,output,runtime);require(output.str().find("cpp17")!=std::string::npos,"Malformed method does not kill RPC service");
    runtime.close();
    std::cout << "PASS: native hashing, JSON, compatibility, interruption and "
                 "calculation-only protocol\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
