#include "parameter_recommendation/Runtime.hpp"
#include <iostream>
#include <tbb/global_control.h>
#ifdef _WIN32
#include <windows.h>
#endif
int
run_worker(const std::vector<std::filesystem::path>& args)
{
  using namespace Creality::ParameterRecommendation;
  try {
    fs::path state, assets = fs::absolute(args[0]).parent_path() / "assets";
    unsigned threads=2;
    for (size_t i = 1; i < args.size(); ++i) {
      const std::string arg = args[i].u8string();
      if (arg == "--state-dir" && i + 1 < args.size())
        state = args[++i];
      else if (arg == "--assets" && i + 1 < args.size())
        assets = args[++i];
      else if (arg == "--threads" && i + 1 < args.size()) {
        threads=unsigned(std::stoul(args[++i].u8string()));if(threads<1 || threads>16)throw std::invalid_argument("--threads must be 1 to 16");
      }
      else if (arg == "--help") {
        std::cout << "ai_parameter_calculation_worker --state-dir <directory> "
                     "[--assets <directory>] [--threads 1..16]\n";
        return 0;
      } else
        throw std::invalid_argument("Unknown/missing worker option");
    }
    if (state.empty())
      throw std::invalid_argument("--state-dir is required");
    tbb::global_control parallelism(
      tbb::global_control::max_allowed_parallelism, threads);
    Runtime runtime(state, assets,threads);
    return serve(std::cin, std::cout, runtime);
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
#ifdef _WIN32
int
wmain(int argc, wchar_t** argv)
{
  std::vector<std::filesystem::path> args;
  for (int i = 0; i < argc; ++i)
    args.emplace_back(argv[i]);
  return run_worker(args);
}
#else
int
main(int argc, char** argv)
{
  std::vector<std::filesystem::path> args;
  for (int i = 0; i < argc; ++i)
    args.push_back(std::filesystem::u8path(argv[i]));
  return run_worker(args);
}
#endif
