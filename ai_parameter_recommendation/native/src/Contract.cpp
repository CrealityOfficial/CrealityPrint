#include "parameter_recommendation/Contract.hpp"
#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <memory>
#include <locale>
#include <openssl/evp.h>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace Creality {
namespace ParameterRecommendation {
namespace {
const std::set<std::string> SupportIssues = { "excess_support",
                                              "missing_support",
                                              "support_parameters",
                                              "removal_difficulty",
                                              "support_instability",
                                              "moving_clearance",
                                              "support_contact_failure",
                                              "support_surface_damage",
                                              "support_collision",
                                              "support_accessibility",
                                              "support_generation_failure",
                                              "support_resource_cost",
                                              "support_base_detachment",
                                              "other_support" };
const std::set<std::string> OtherIssues = { "adhesion", "thin_wall", "surface",
                                            "strength", "fit",       "other" };
// These current-value fields belong to the shared recommendation envelope.
// Keep them unchanged for request identity even though geometry does not
// recommend them. This matches the cloud contract's WORKFLOW_KEYS boundary.
const std::set<std::string> OtherWorkflowKeys = {
  "wall_loops", "wall_sequence", "wall_generator", "sparse_infill_density",
  "sparse_infill_pattern", "seam_position", "brim_type", "brim_width",
  "brim_object_gap", "raft_layers", "prime_tower_enhance_type",
  "detect_thin_wall", "top_shell_layers", "bottom_shell_layers",
  "outer_wall_speed", "inner_wall_speed", "top_surface_speed",
  "sparse_infill_speed"
};
// Request identity follows Python json.dumps, not a numeric-value conversion.
// nlohmann's default formatter can use a different round-tripping spelling.
std::string
python_float(double value)
{
  if (!std::isfinite(value))
    throw std::invalid_argument("Nonfinite JSON number");
  std::string scientific;
#if defined(_MSC_VER) || (defined(__GNUC__) && !defined(__clang__) && __GNUC__ >= 11)
  char buffer[128];
  const auto converted = std::to_chars(
    buffer, buffer + sizeof(buffer), value, std::chars_format::scientific);
  if (converted.ec != std::errc{})
    throw std::invalid_argument("Cannot serialize JSON number");
  scientific.assign(buffer, converted.ptr);
#else
  // Older GCC/libc++ do not implement floating-point to_chars. Keep the
  // fallback locale-independent and select the first round-tripping precision.
  for (int precision = 1; precision <= 17; ++precision) {
    std::ostringstream text;
    text.imbue(std::locale::classic());
    text << std::scientific << std::setprecision(precision - 1) << value;
    scientific = text.str();
    std::istringstream input(scientific);
    input.imbue(std::locale::classic());
    double parsed = 0;
    input >> parsed;
    if (input && parsed == value && std::signbit(parsed) == std::signbit(value))
      break;
  }
#endif
  const auto e = scientific.find_first_of("eE");
  if (e == std::string::npos)
    throw std::invalid_argument("Invalid scientific JSON number");
  const int exponent = std::stoi(scientific.substr(e + 1));
  const bool negative = scientific.front() == '-';
  auto digits = scientific.substr(negative ? 1 : 0, e - (negative ? 1 : 0));
  digits.erase(std::remove(digits.begin(), digits.end(), '.'), digits.end());
  const std::string sign = negative ? "-" : "";
  if (exponent >= -4 && exponent < 16) {
    const int point = exponent + 1;
    if (point <= 0)
      return sign + "0." + std::string(-point, '0') + digits;
    if (static_cast<size_t>(point) >= digits.size())
      return sign + digits + std::string(point - digits.size(), '0') + ".0";
    return sign + digits.substr(0, point) + "." + digits.substr(point);
  }
  const auto power = std::to_string(std::abs(exponent));
  return sign + digits.substr(0, 1) +
         (digits.size() > 1 ? "." + digits.substr(1) : "") + "e" +
         (exponent < 0 ? "-" : "+") + (power.size() < 2 ? "0" : "") + power;
}
void
expect(bool condition, const std::string& text)
{
  if (!condition)
    throw std::invalid_argument(text);
}
void
finite(const Json& value, size_t depth = 0)
{
  expect(depth <= 18, "Input nesting exceeds limit");
  if (value.is_number_float())
    expect(std::isfinite(value.get<double>()), "Nonfinite JSON number");
  if (value.is_structured())
    for (const auto& x : value)
      finite(x, depth + 1);
}
void
nonempty(const Json& value, const std::string& field, size_t maximum = 4000)
{
  expect(value.is_string(), field + " must be a string");
  const auto s = value.get<std::string>();
  expect(!s.empty() && s.size() <= maximum &&
           s.find_first_not_of(" \r\n\t") != std::string::npos,
         "Invalid " + field);
}
void
parameter(const std::string& key, const Json& value)
{
  if (key == "enable_support")
    expect(value.is_boolean(), "Support switch must be Boolean");
  else if (key == "support_type")
    expect(value.is_string() &&
             (value == "normal(auto)" || value == "normal(manual)" ||
              value == "tree(auto)" || value == "tree(manual)"),
           "Invalid support type");
  else if (key == "support_style")
    expect(value.is_string() &&
             (value == "default" || value == "grid" || value == "snug" ||
              value == "tree_slim" || value == "tree_strong" ||
              value == "tree_organic" || value == "tree_hybrid"),
           "Invalid style");
  else {
    expect(value.is_number(), "Expected numeric " + key);
    const double n = value.get<double>();
    expect(std::isfinite(n), "Expected finite numeric " + key);
    if (key == "support_threshold_angle")
      expect(n >= 1 && n <= 90 && n == std::floor(n),
             "Angle requires a whole number from 1 to 90");
    else if (key == "support_top_z_distance")
      expect(n >= 0, "Z distance out of software range");
    else if (key == "support_object_xy_distance")
      expect(n >= 0 && n <= 10., "XY distance out of software range");
    else if (key == "support_speed")
      expect(n >= 1, "Speed out of software range");
    else
      expect(key == "outer_wall_speed" && n > 0, "Unknown parameter");
  }
}
std::set<std::string>
issue_types(const Json& list)
{
  expect(list.is_array(), "issue_types must be an array");
  std::set<std::string> result;
  for (const auto& v : list) {
    expect(v.is_string(), "Invalid issue type");
    const auto s = v.get<std::string>();
    expect(SupportIssues.count(s) || OtherIssues.count(s),
           "Unknown normalized issue type");
    expect(result.insert(s).second, "Duplicate issue type");
  }
  return result;
}
}
const std::vector<std::string>&
support_keys()
{
  static const std::vector<std::string> value = {
    "enable_support",         "support_type",
    "support_style",          "support_threshold_angle",
    "support_top_z_distance", "support_object_xy_distance",
    "support_speed"
  };
  return value;
}
const std::vector<std::string>&
local_keys()
{
  static const std::vector<std::string> value = { "enable_support",
                                                  "support_type",
                                                  "support_style" };
  return value;
}
void
require_keys(const Json& value,
             const std::vector<std::string>& allowed,
             const std::vector<std::string>& required)
{
  expect(value.is_object(), "Expected an object");
  for (auto it = value.begin(); it != value.end(); ++it)
    expect(std::find(allowed.begin(), allowed.end(), it.key()) != allowed.end(),
           "Unknown field: " + it.key());
  for (const auto& key : required)
    expect(value.contains(key), "Missing field: " + key);
}
std::string
canonical_json(const Json& value)
{
  if (value.is_number_float())
    return python_float(value.get<double>());
  if (value.is_object()) {
    std::string out = "{";
    bool first = true;
    for (auto i = value.begin(); i != value.end(); ++i) {
      if (!first)
        out += ", ";
      first = false;
      out += Json(i.key()).dump() + ": " + canonical_json(i.value());
    }
    return out + "}";
  }
  if (value.is_array()) {
    std::string out = "[";
    bool first = true;
    for (const auto& v : value) {
      if (!first)
        out += ", ";
      first = false;
      out += canonical_json(v);
    }
    return out + "]";
  }
  return value.dump();
}
std::string
sha256(const std::string& bytes)
{
  unsigned char output[EVP_MAX_MD_SIZE];
  unsigned length = 0;
  if (EVP_Digest(
        bytes.data(), bytes.size(), output, &length, EVP_sha256(), nullptr) !=
      1)
    throw std::runtime_error("SHA256 failure");
  std::ostringstream s;
  for (unsigned i = 0; i < length; ++i)
    s << std::hex << std::setw(2) << std::setfill('0') << unsigned(output[i]);
  return s.str();
}
std::string
sha256_file(const fs::path& path)
{
  std::ifstream input(path, std::ios::binary);
  if (!input)
    throw std::runtime_error("Cannot read " + path.u8string());
  auto context = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>(
    EVP_MD_CTX_new(), EVP_MD_CTX_free);
  if (!context || EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) != 1)
    throw std::runtime_error("SHA256 initialization failure");
  char block[65536];
  while (input) {
    input.read(block, sizeof(block));
    if (EVP_DigestUpdate(context.get(), block, size_t(input.gcount())) != 1)
      throw std::runtime_error("SHA256 update failure");
  }
  if (!input.eof())
    throw std::runtime_error("Snapshot read interrupted");
  unsigned char output[EVP_MAX_MD_SIZE];
  unsigned length = 0;
  if (EVP_DigestFinal_ex(context.get(), output, &length) != 1)
    throw std::runtime_error("SHA256 finalization failure");
  std::ostringstream s;
  for (unsigned i = 0; i < length; ++i)
    s << std::hex << std::setw(2) << std::setfill('0') << unsigned(output[i]);
  return s.str();
}
std::string
digest(const Json& value)
{
  finite(value);
  return sha256(canonical_json(value));
}
Json
read_json(const fs::path& path)
{
  std::ifstream in(path, std::ios::binary);
  if (!in)
    throw std::runtime_error("Cannot open " + path.u8string());
  Json value;
  in >> value;
  return value;
}
void
atomic_json(const fs::path& path, const Json& value)
{
  static std::atomic<uint64_t> sequence{ 0 };
  fs::create_directories(path.parent_path());
  auto temporary = path;
  temporary += L"." + std::to_wstring(++sequence) + L".pending";
  {
    std::ofstream out(temporary, std::ios::binary);
    out << value.dump(2) << '\n';
    out.flush();
    if (!out)
      throw std::runtime_error("Cannot write result");
  }
  for (int i = 0; i < 12; ++i) {
    std::error_code error;
#ifdef _WIN32
    // Windows filesystem::rename cannot replace an existing destination.
    // ReplaceFile/MoveFileEx is implemented below through the system call.
    extern bool replace_file_native(const fs::path&, const fs::path&);
    if (replace_file_native(temporary, path))
      return;
#else
    fs::rename(temporary, path, error);
    if (!error)
      return;
#endif
    std::this_thread::sleep_for(std::chrono::milliseconds(10 * (i + 1)));
  }
  fs::remove(temporary);
  throw std::runtime_error("Atomic result replacement failed");
}
bool
within(const fs::path& path, const fs::path& root)
{
  auto p = fs::weakly_canonical(path), r = fs::weakly_canonical(root);
  auto i = p.begin(), j = r.begin();
  for (; j != r.end(); ++i, ++j)
    if (i == p.end() || *i != *j)
      return false;
  return i != p.end();
}
bool
valid_style(const std::string& type, const std::string& style)
{
  if (style == "default")
    return type.rfind("normal(", 0) == 0 || type.rfind("tree(", 0) == 0;
  if (type.rfind("normal(", 0) == 0)
    return style == "grid" || style == "snug";
  if (type.rfind("tree(", 0) == 0)
    return style == "tree_slim" || style == "tree_strong" ||
           style == "tree_organic" || style == "tree_hybrid";
  return false;
}
Json
identity(const Json& request)
{
  const auto& sc = request.at("support_context");
  const auto task = request.at("task").get<std::string>();
  Json result = { { "request_id", sc.at("request_id") },
                  { "scope",
                    task.rfind("single_", 0) == 0 ? "single_object" : "plate" },
                  { "plate_id", request.at("plate_id") } };
  for (const auto* k :
       { "project_revision", "config_revision", "pose_revision" })
    result[k] = sc.at(k);
  return result;
}
Json
effective_parameters(const Json& request, const std::string& id)
{
  auto result = request.at("support_context").at("current_parameters");
  const auto overrides = request.at("support_context")
                           .value("object_parameter_overrides", Json::object());
  if (overrides.contains(id))
    result.update(overrides[id]);
  return result;
}
Json
normalize_request(Json req)
{
  finite(req);
  require_keys(req,
               { "schema_version",
                 "task",
                 "plate_id",
                 "context",
                 "global_images",
                 "objects",
                 "support_context",
                 "feedback",
                 "risks",
                 "conversation_history", "user_id", "language_code" },
               { "task", "plate_id", "context", "objects", "support_context" });
  const auto task = req.at("task").get<std::string>();
  expect(task == "single_initial" || task == "global_initial" ||
           task == "global_support" || task == "single_support" ||
           task == "single_feedback" ||
           task == "global_feedback",
         "Unsupported task");
  expect(
    req.value("schema_version", std::string("support_c_cloud_request.v2")) ==
      "support_c_cloud_request.v2",
    "Unsupported request schema");
  auto& sc = req.at("support_context");
  auto& objects = req.at("objects");
  const auto& context = req.at("context");
  expect(sc.is_object() &&
           sc.value("schema_version", std::string()) == "support_context.v1",
         "Missing support context");
  nonempty(req.at("plate_id"), "plate_id", 200);
  for (const auto* key :
       { "project_revision", "config_revision", "pose_revision" })
    nonempty(sc.at(key), key, 200);
  nonempty(sc.at("request_id"), "request_id", 90);
  expect(std::regex_match(sc.at("request_id").get<std::string>(),
                          std::regex("[A-Za-z0-9_-]{1,90}")),
         "Invalid request ID");
  for (const auto* key : { "printer", "material" })
    nonempty(context.at(key), key, 200);
  const auto nozzle = context.at("nozzle_mm"),
             height = context.at("layer_height_mm");
  expect(nozzle.is_number() && height.is_number() && height.get<double>() > 0 &&
           nozzle.get<double>() >= height.get<double>(),
         "Invalid nozzle/layer height");
  const auto frame = sc.at("print_frame");
  expect(frame.at("units") == "mm" && frame.at("build_plane") == "XY" &&
           frame.at("print_direction") == "+Z",
         "Unsupported print frame");
  expect(objects.is_object() && !objects.empty() && objects.size() <= 32,
         "Expected 1 to 32 objects");
  const auto ids = sc.at("target_instance_ids");
  expect(ids.is_array() && ids.size() == objects.size(), "Wrong target IDs");
  std::set<std::string> seen;
  for (const auto& oid : ids) {
    nonempty(oid, "object ID", 200);
    auto id = oid.get<std::string>();
    expect(seen.insert(id).second && objects.contains(id),
           "Object/target mismatch");
  }
  if (task.rfind("single_", 0) == 0)
    expect(ids.size() == 1 &&
             req.value("global_images", Json::object()).empty(),
           "Single task needs exactly one object");
  auto check_values = [&](Json& values, bool required) {
    expect(values.is_object(), "Expected support parameters");
    if (values.value("support_style", Json()) == "organic")
      values["support_style"] = "tree_organic";
    if (required)
      for (const auto& key : support_keys())
        if ((task != "global_support" && task != "single_support") ||
            key == "enable_support" || key == "support_type")
          expect(values.contains(key) && !values[key].is_null(),
                 "Missing actual parameter: " + key);
    for (auto i = values.begin(); i != values.end(); ++i) {
      if (std::find(support_keys().begin(), support_keys().end(), i.key()) !=
            support_keys().end() || i.key() == "outer_wall_speed")
        parameter(i.key(), i.value());
      else
        expect(OtherWorkflowKeys.count(i.key()) != 0,
               "Unknown/excluded current parameter: " + i.key());
    }
  };
  check_values(sc.at("current_parameters"), true);
  if (sc.contains("object_parameter_overrides"))
    for (auto i = sc["object_parameter_overrides"].begin();
         i != sc["object_parameter_overrides"].end();
         ++i) {
      expect(seen.count(i.key()), "Foreign override");
      check_values(i.value(), false);
    }
  for (const auto& id : seen) {
    const auto p = effective_parameters(req, id);
    if (p.contains("support_style"))
      expect(valid_style(p.at("support_type"), p.at("support_style")),
             "Incompatible current type/style");
    const auto& o = objects.at(id);
    expect(o.is_object(), "Invalid object");
    if (o.contains("triangle_count"))
      expect(o["triangle_count"].is_number_integer() &&
               o["triangle_count"].get<int64_t>() > 0,
             "Invalid triangle count");
    if (o.contains("dimensions_mm")) {
      expect(o["dimensions_mm"].is_array() && o["dimensions_mm"].size() == 3,
             "Invalid dimensions");
      for (const auto& v : o["dimensions_mm"])
        expect(v.is_number() && v.get<double>() >= 0, "Invalid dimensions");
    }
  }
  if (req.contains("user_id") && !req["user_id"].is_null())
    expect(req["user_id"].is_string() && req["user_id"].get<std::string>().size() <= 320,
           "Invalid user_id");
  if (req.contains("conversation_history") && !req["conversation_history"].is_null()) {
    const auto& h = req["conversation_history"];
    expect(h.is_array() && h.size() <= 10, "Too much history");
    for (const auto& m : h) {
      require_keys(m, { "role", "content" }, { "role", "content" });
      expect(m["role"] == "user" || m["role"] == "assistant",
             "Invalid history role");
      nonempty(m["content"], "history content", 64000);
    }
  }
  if (req.contains("feedback") && !req["feedback"].is_null()) {
    const auto& fb = req.at("feedback");
    require_keys(fb,
                 { "text",
                   "issue_types",
                   "object_ids",
                   "objects",
                   "preserve_parameters" });
    if (fb.contains("text") && !fb["text"].is_null())
      expect(fb["text"].is_string(), "Invalid feedback text");
    if (fb.contains("issue_types"))
      issue_types(fb["issue_types"]);
    for (const auto& id : fb.value("object_ids", Json::array()))
      expect(id.is_string() && seen.count(id.get<std::string>()),
             "Foreign feedback object");
    const auto per = fb.value("objects", Json::object());
    expect(per.is_object(), "Invalid object feedback");
    for (auto i = per.begin(); i != per.end(); ++i) {
      expect(seen.count(i.key()), "Foreign feedback object");
      require_keys(i.value(), { "text", "issue_types" }, { "text" });
      nonempty(i.value()["text"], "object feedback");
      if (i.value().contains("issue_types"))
        issue_types(i.value()["issue_types"]);
    }
    for (const auto& k : fb.value("preserve_parameters", Json::array()))
      expect(k.is_string() &&
               std::find(support_keys().begin(),
                         support_keys().end(),
                         k.get<std::string>()) != support_keys().end(),
             "Unknown preserved parameter");
  }
  return req;
}
Json
compute_plan(const Json& request)
{
  const auto req = normalize_request(request);
  const auto task = req.at("task").get<std::string>();
  const bool feedback = task == "global_feedback" || task == "single_feedback";
  if (!feedback)
    return { { "mode", "run" },
             { "target_instance_ids",
               req.at("support_context").at("target_instance_ids") },
             { "reason", "initial_recommendation_unchanged" } };
  const auto fb = req.contains("feedback") && req["feedback"].is_object()
                    ? req["feedback"] : Json::object();
  const auto global = issue_types(fb.value("issue_types", Json::array()));
  const auto per = fb.value("objects", Json::object());
  bool pending = global.empty() && (fb.contains("text") || per.empty());
  if (global.empty())
    for (const auto& item : per)
      if (item.value("issue_types", Json::array()).empty())
        pending = true;
  Json selected = Json::array();
  std::set<std::string> explicit_ids;
  for (const auto& id : fb.value(
         "object_ids", req.at("support_context").at("target_instance_ids")))
    explicit_ids.insert(id.get<std::string>());
  if (!fb.contains("object_ids") && !fb.contains("text") && !per.empty()) {
    explicit_ids.clear();
    for (auto i = per.begin(); i != per.end(); ++i)
      explicit_ids.insert(i.key());
  }
  const auto preserved = fb.value("preserve_parameters", Json::array());
  size_t allowed = 0;
  for (const auto& k : local_keys())
    if (std::find(preserved.begin(), preserved.end(), Json(k)) ==
        preserved.end())
      ++allowed;
  std::set<std::string> all = global;
  for (const auto& item : per)
    for (const auto& k : issue_types(item.value("issue_types", Json::array())))
      all.insert(k);
  size_t support_count = 0;
  for (const auto& k : all)
    if (SupportIssues.count(k))
      ++support_count;
  if (!pending && allowed)
    for (const auto& oid :
         req.at("support_context").at("target_instance_ids")) {
      const auto id = oid.get<std::string>();
      auto kinds = global;
      if (per.contains(id)) {
        kinds = issue_types(per[id].value("issue_types", Json::array()));
        if (kinds.empty())
          continue;
      }
      if (!kinds.count("missing_support") && !kinds.count("excess_support"))
        continue;
      if (task == "global_feedback" && support_count == 1) {
        if (!explicit_ids.count(id))
          continue;
        const auto enabled =
          effective_parameters(req, id).at("enable_support").get<bool>();
        if (!kinds.count("other_support") &&
            !kinds.count("support_generation_failure") &&
            enabled == bool(kinds.count("missing_support")))
          continue;
      }
      selected.push_back(id);
    }
  return { { "mode", selected.empty() ? "skip" : "run" },
           { "target_instance_ids", selected },
           { "reason",
             selected.empty()
               ? "no_useful_authorized_geometry_for_this_feedback"
               : "compute_only_feedback_relevant_objects" } };
}
std::string
stop_id(const Json& request)
{
  return request.at("support_context").at("request_id").get<std::string>() +
         "-stop-" + digest(request).substr(0, 12);
}
Json
unavailable(const Json& req,
            const std::string& state,
            const std::string& reason)
{
  auto out = identity(req);
  out.update({ { "schema_version", ResultSchema },
               { "local_task_id", out["request_id"] },
               { "stop_event_id", stop_id(req) },
               { "request_sha256", digest(req) },
               { "status", state },
               { "target_instance_ids",
                 req.at("support_context").at("target_instance_ids") },
               { "computed_instance_ids", Json::array() },
               { "algorithm_version", "not_started" },
               { "parameters", Json::object() },
               { "decisions", Json::object() },
               { "objects", Json::object() },
               { "computation",
                 { { "all_complete", false },
                   { "evidence_available", false },
                   { "reason", reason } } },
               { "AI_calls", 0 } });
  return out;
}
void
validate_local(const Json& value, const Json& request)
{
  const std::vector<std::string> fields = { "schema_version",
                                            "request_id",
                                            "scope",
                                            "plate_id",
                                            "project_revision",
                                            "config_revision",
                                            "pose_revision",
                                            "local_task_id",
                                            "stop_event_id",
                                            "request_sha256",
                                            "status",
                                            "target_instance_ids",
                                            "computed_instance_ids",
                                            "algorithm_version",
                                            "parameters",
                                            "decisions",
                                            "objects",
                                            "computation",
                                            "AI_calls" };
  auto required = fields;
  required.erase(std::remove(required.begin(), required.end(), "algorithm_version"), required.end());
  require_keys(value, fields, required);
  finite(value);
  expect(value.at("schema_version") == ResultSchema &&
           value.at("request_sha256") == digest(request),
         "Invalid local result binding");
  const auto bound = identity(request);
  for (auto i = bound.begin(); i != bound.end(); ++i)
    expect(value.at(i.key()) == i.value(), "Stale local identity");
  expect(value.at("AI_calls") == 0 &&
           value.at("stop_event_id") == stop_id(request),
         "Invalid local result control binding");
  expect(value["target_instance_ids"] ==
             request["support_context"]["target_instance_ids"] &&
           value["local_task_id"] == bound["request_id"],
         "Wrong local task/target binding");
  const auto status = value.at("status").get<std::string>();
  expect(
    std::set<std::string>{
      "complete", "partial", "skipped", "unavailable", "stale", "canceled" }
      .count(status),
    "Invalid local status");
  // Implementation version is opaque diagnostic metadata, not an admission
  // rule. Bindings, object scope, provenance and proposal validity stay strict.
  const auto allowed = compute_plan(request)
                         .at("target_instance_ids")
                         .get<std::vector<std::string>>();
  expect(value["computed_instance_ids"].is_array() &&
           value["objects"].is_object(),
         "Malformed computed scope");
  std::set<std::string> computed;
  for (const auto& id : value["computed_instance_ids"])
    expect(id.is_string() && computed.insert(id.get<std::string>()).second &&
             std::find(allowed.begin(), allowed.end(), id.get<std::string>()) !=
               allowed.end(),
           "Unauthorized or duplicate computed object");
  auto check = [](const Json& row) {
    const auto& p = row.at("parameters");
    const auto& d = row.at("decisions");
    expect(p.is_object() && d.is_object() && p.size() == d.size(),
           "Malformed proposals");
    static const std::set<std::string> sources = {
      "algorithm",
      "algorithm_gravity",
      "stage_geometry",
      "region_geometry_with_severity",
      "partial_region_geometry",
      "local_object_evidence",
      "local_all_objects_off",
      "local_completed_shape_heuristic"
    };
    for (auto i = p.begin(); i != p.end(); ++i) {
      expect(std::find(local_keys().begin(), local_keys().end(), i.key()) !=
               local_keys().end(),
             "Forbidden local parameter");
      parameter(i.key(), i.value());
      expect(d.contains(i.key()) && d[i.key()].is_object() &&
               d[i.key()].contains("source") &&
               d[i.key()]["source"].is_string() &&
               sources.count(d[i.key()]["source"].get<std::string>()),
             "Missing geometric provenance");
      nonempty(d[i.key()].at("reason"), "geometric reason");
    }
    const auto& c = row.at("computation");
    expect(c.is_object() && c.at("all_complete").is_boolean() &&
             c.at("evidence_available").is_boolean(),
           "Missing completion/evidence flags");
    expect(c["evidence_available"].get<bool>() || p.empty(),
           "Evidence-free result carries proposals");
  };
  check(value);
  for (auto i = value["objects"].begin(); i != value["objects"].end(); ++i) {
    expect(computed.count(i.key()), "Evidence exceeds computed scope");
    require_keys(i.value(),
                 { "parameters",
                   "decisions",
                   "computation",
                   "area_summary",
                   "stage",
                   "coverage" });
    check(i.value());
  }
  if (status == "complete")
    expect(value["computation"]["all_complete"] == true &&
             computed ==
               std::set<std::string>(allowed.begin(), allowed.end()) &&
             !allowed.empty(),
           "Incomplete scope marked complete");
  if (status != "complete" && status != "partial")
    expect(computed.empty() && value["objects"].empty() &&
             value["parameters"].empty(),
           "Unavailable result masquerades as geometry");
}
}
}
#ifdef _WIN32
#include <windows.h>
namespace Creality {
namespace ParameterRecommendation {
bool
replace_file_native(const fs::path& from, const fs::path& to)
{
  return MoveFileExW(from.c_str(),
                     to.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) !=
         FALSE;
}
}
}
#endif
