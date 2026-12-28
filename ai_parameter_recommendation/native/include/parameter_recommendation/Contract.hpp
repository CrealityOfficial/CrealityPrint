#pragma once
#include <filesystem>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace Creality {
namespace ParameterRecommendation {
using Json = nlohmann::json;
namespace fs = std::filesystem;
inline constexpr const char* Protocol = "local-compute.v3";
inline constexpr const char* AlgorithmVersion = "geometry-cpp-20261128-provisional-r15-ledger";
inline constexpr const char* ResultSchema = "local_recommendation.v1";
const std::vector<std::string>&
support_keys();
const std::vector<std::string>&
local_keys();
std::string
canonical_json(const Json& value);
std::string
sha256(const std::string& bytes);
std::string
sha256_file(const fs::path& path);
std::string
digest(const Json& value);
Json
read_json(const fs::path& path);
void
atomic_json(const fs::path& path, const Json& value);
Json
identity(const Json& request);
Json
normalize_request(Json request);
Json
effective_parameters(const Json& request, const std::string& object_id);
Json
compute_plan(const Json& request);
std::string
stop_id(const Json& request);
Json
unavailable(const Json& request,
            const std::string& state,
            const std::string& reason);
void
validate_local(const Json& result, const Json& request);
void
require_keys(const Json& value,
             const std::vector<std::string>& allowed,
             const std::vector<std::string>& required = {});
bool
within(const fs::path& path, const fs::path& root);
bool
valid_style(const std::string& type, const std::string& style);
}
}
