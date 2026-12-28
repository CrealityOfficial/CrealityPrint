#pragma once
#include "Geometry.hpp"
#include <thread>
#include <unordered_map>

namespace Creality {
namespace ParameterRecommendation {
class Runtime
{
public:
  Runtime(fs::path state_directory, fs::path asset_directory,unsigned threads=2);
  ~Runtime();
  Json dispatch(const std::string& method, const Json& params);
  void close();

private:
  struct Task;
  fs::path m_root;
  std::shared_ptr<RegionExecutor> m_executor;
  Json m_assets;
  std::unordered_map<std::string, std::shared_ptr<Task>> m_tasks;
  Json start(const Json& params);
  Json status(const std::string& id);
  Json stop(const Json& params);
  Json cancel(const Json& params);
  std::shared_ptr<Task> task(const std::string& id);
};
int
serve(std::istream& input, std::ostream& output, Runtime& runtime);
}
}
