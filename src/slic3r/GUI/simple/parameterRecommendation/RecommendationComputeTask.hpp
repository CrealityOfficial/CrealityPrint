#pragma once
#include "RecommendationMeshSnapshot.hpp"
#include <vector>

namespace Slic3r { namespace GUI {
class Plater;
namespace ParameterRecommendation {

// GUI-thread snapshot capture only. Request/config/target resolution stays in
// the existing bridge. Each call is bound to exactly one real build plate.
nlohmann::json capture_calculation_context(Plater& plater, const nlohmann::json& request,
    const std::vector<InstanceTarget>& targets, int plate_index,
    const boost::filesystem::path& snapshot_root);

// Caller updates this guard on model/config/pose change, before accepting a
// candidate; a changed identity or cancelled=true makes old evidence unusable.
void update_calculation_guard(const nlohmann::json& local_context,
    const nlohmann::json& current_identity, bool cancelled);

}}}
