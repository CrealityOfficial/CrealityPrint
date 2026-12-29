#pragma once
#include <boost/filesystem/path.hpp>
#include <nlohmann/json.hpp>
#include "libslic3r/Point.hpp"
#include <string>

namespace Slic3r {
class Model;
namespace GUI { namespace ParameterRecommendation {

// Bound by the existing bridge, never inferred again from mutable UI selection.
struct InstanceTarget {
    std::string instance_id;  // Exact objects/support_context key in this request.
    std::string object_uid;
    std::string instance_uid;
};

// Volume and instance transforms are applied once; plate_origin is subtracted.
// Call on the model-owning thread. metadata.json is published last.
nlohmann::json export_mesh_snapshot(const Model& model, const InstanceTarget& target,
    const Vec3d& plate_origin, const boost::filesystem::path& directory);

}}} // namespace Slic3r::GUI::ParameterRecommendation
