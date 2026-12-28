#pragma once
#include <boost/filesystem/path.hpp>
#include <nlohmann/json.hpp>
#include <chrono>
#include <memory>

namespace Slic3r { namespace GUI { namespace ParameterRecommendation {

// One owned local worker. Blocking API: use a software background thread, never
// the GUI thread. This adapter does not communicate with AI or apply parameters.
class RecommendationComputeClient {
public:
    RecommendationComputeClient(const boost::filesystem::path& worker_executable,
        const boost::filesystem::path& state_directory,unsigned calculation_threads=2);
    ~RecommendationComputeClient();
    RecommendationComputeClient(const RecommendationComputeClient&) = delete;
    RecommendationComputeClient& operator=(const RecommendationComputeClient&) = delete;
    nlohmann::json start(const nlohmann::json& request, const nlohmann::json& compute_plan,
                         const nlohmann::json& local_context);
    nlohmann::json get_status(const std::string& task_id);
    nlohmann::json capabilities();
    nlohmann::json stop_and_recommend(const std::string& task_id, const std::string& stop_event_id,
                                      const std::string& reason = "ai_ready");
    nlohmann::json cancel(const std::string& task_id, const std::string& reason);
    void close();
private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
}}}
