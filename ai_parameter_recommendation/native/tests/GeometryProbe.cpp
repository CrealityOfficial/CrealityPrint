#include "parameter_recommendation/Geometry.hpp"
#include <iostream>
int
main(int argc, char** argv)
{
  using namespace Creality::ParameterRecommendation;
  try {
    if (argc != 4 && argc !=5)
      throw std::invalid_argument(
        "GeometryProbe <case.json> <assets> <output.json> [threads]");
    const auto input = read_json(fs::u8path(argv[1]));
    const auto assets = fs::u8path(argv[2]);
    Json rules = { { "mesh", read_json(assets / "mesh_analysis.v1.json") },
                   { "recommendation",
                     read_json(assets /
                               "support_rule_recommendation.v1.json") },
                   { "node_rules", read_json(assets / "node_rules.v2.json") } };
    Interrupt stop;
    stop.executor=std::make_shared<RegionExecutor>(argc==5?unsigned(std::stoul(argv[4])):1);
    stop.deadline = Clock::now() + std::chrono::seconds(45);
    Json timings = Json::object(), stages = Json::array();
    auto last = Clock::now();
    const auto row = analyze_object(
      fs::u8path(input.at("snapshot").get<std::string>()),
      input.at("instance_id"),
      input.at("triangle_count"),
      input.at("context"),
      rules,
      stop,
      [&](const auto& value) {
        auto now = Clock::now();
        const double seconds =
          std::chrono::duration<double>(now - last).count();
        last = now;
        timings[value.stage] = timings.value(value.stage, 0.) + seconds;
        if (seconds > .05)
          stages.push_back(
            { { "stage", value.stage }, { "seconds", seconds } });
      });
    Json output = row.to_json(), regions = Json::array();
    for (const auto& r : row.regions)
      regions.push_back({ { "area", r.area },
                          { "retained", r.retained },
                          { "pending", r.pending },
                          { "kind", r.kind },
                          { "faces", r.faces },
                          { "stage", r.stage },
                          { "checks", r.checks } });
    output["regions"] = regions;
    output["execution"]=stop.executor->statistics();
    output["timing_scope"]="wall gaps between serialized publications; parallel stage values are not per-thread CPU times";
    output["error"] = row.error;
    output["timings"] = timings;
    output["slow_stages"] = stages;
    atomic_json(fs::u8path(argv[3]), output);
    return row.error.empty() ? 0 : 2;
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
