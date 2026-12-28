#include "RecommendationComputeClient.hpp"
#include <fstream>
#include <iostream>
int
main(int argc, char** argv)
{
  using namespace Slic3r::GUI::ParameterRecommendation;
  try {
    if (argc != 4)
      throw std::invalid_argument(
        "ClientProbe <worker.exe> <state> <messages.json>");
    std::ifstream file(argv[3]);
    nlohmann::json messages;
    file >> messages;
    RecommendationComputeClient client(argv[1], argv[2]);
    for (const auto& message : messages) {
      const auto method = message.at("method").get<std::string>();
      const auto p = message.value("params", nlohmann::json::object());
      nlohmann::json result;
      if (method == "capabilities")
        result = client.capabilities();
      else if (method == "start")
        result = client.start(
          p.at("request"), p.at("compute_plan"), p.at("local_context"));
      else if (method == "get_status")
        result = client.get_status(p.at("local_task_id"));
      else if (method == "stop_and_recommend")
        result = client.stop_and_recommend(p.at("local_task_id"),
                                           p.at("stop_event_id"));
      else if (method == "cancel")
        result = client.cancel(p.at("local_task_id"), "client_probe");
      else if (method == "close") {
        client.close();
        result = { { "closed", true } };
      } else
        throw std::invalid_argument("Unknown test method");
      std::cout << nlohmann::json{
        { "method", method }, { "result", result }
      }.dump() << '\n';
    }
    return 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
