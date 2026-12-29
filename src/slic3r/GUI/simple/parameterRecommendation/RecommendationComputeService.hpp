#pragma once
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>

namespace Slic3r { namespace GUI { namespace ParameterRecommendation {
// GUI-owned lifecycle coordinator. Geometry stays local; worker calls are serialized off the GUI thread.
class RecommendationComputeService {
public:
    using Reply = std::function<void(nlohmann::json)>;
    RecommendationComputeService();
    ~RecommendationComputeService();
    void Handle(const nlohmann::json& arguments, Reply reply);
private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
}}}
