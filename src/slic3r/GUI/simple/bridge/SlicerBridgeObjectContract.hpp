#pragma once
#include <nlohmann/json.hpp>
#include <string>

namespace Slic3r { namespace GUI { namespace Bridge { namespace ObjectTarget {

// An explicit identity must never fall back to a mutable index or UI selection.
template<class ModelType>
inline bool ResolveUID(const ModelType& model, const nlohmann::json& params, int& index, nlohmann::json& error)
{
    index = -1;
    if (!params.contains("object_uid") || !params["object_uid"].is_string() ||
        params["object_uid"].get<std::string>().empty()) {
        error = {{"success", false}, {"error_code", "OBJECT_UID_REQUIRED"},
                 {"message", "A stable object_uid is required for this object operation."}};
        return false;
    }
    const auto uid = params["object_uid"].get<std::string>();
    for (size_t i = 0; i < model.objects.size(); ++i) {
        if (model.objects[i] && std::to_string(model.objects[i]->id().id) == uid) {
            index = static_cast<int>(i);
            return true;
        }
    }
    error = {{"success", false}, {"error_code", "RECOMMENDATION_OBJECT_NOT_FOUND"},
             {"object_uid", uid}, {"message", "The target object no longer exists. Please analyze again."}};
    return false;
}

// Shared by the native action and dependency-free contract tests. Both readers
// are evaluated at execution time on the UI thread, before taking a snapshot.
template<class ReadValue, class ReadOverride>
inline bool ValidateProof(const nlohmann::json& params, ReadValue read_value,
                          ReadOverride read_override, nlohmann::json& error)
{
    using json = nlohmann::json;
    json conflicts = json::array();
    const auto invalid = [&error](const char* message) {
        error = {{"success", false}, {"error_code", "INVALID_OBJECT_PROOF"}, {"message", message}};
        return false;
    };
    if (params.contains("expected_values")) {
        const auto& expected = params["expected_values"];
        if (!expected.is_object()) return invalid("expected_values must be an object.");
        for (const auto& [key, value] : expected.items()) {
            if (!value.is_string()) return invalid("Expected parameter values must be serialized strings.");
            if (read_value(key) != value.template get<std::string>()) conflicts.push_back(key);
        }
    }
    if (params.contains("expected_overrides")) {
        const auto& expected = params["expected_overrides"];
        if (!expected.is_object()) return invalid("expected_overrides must be an object.");
        for (const auto& [key, proof] : expected.items()) {
            if (!proof.is_object() || !proof.contains("exists") || !proof["exists"].is_boolean() ||
                (proof["exists"].template get<bool>() && (!proof.contains("value") || !proof["value"].is_string())))
                return invalid("Each expected override needs exists and, when present, its serialized value.");
            const json actual = read_override(key);
            if (actual.value("exists", false) != proof["exists"].template get<bool>() ||
                (actual.value("exists", false) && actual.value("value", std::string()) != proof.value("value", std::string())))
                conflicts.push_back(key);
        }
    }
    if (!conflicts.empty()) {
        error = {{"success", false}, {"error_code", "OBJECT_CONFIG_CONFLICT"},
                 {"object_uid", params.value("object_uid", std::string())}, {"conflict_keys", conflicts},
                 {"message", "The target object's parameters changed. Refresh the analysis before applying or undoing."}};
        return false;
    }
    return true;
}

inline nlohmann::json NormalizeParameterPatch(const nlohmann::json& args)
{
    using json = nlohmann::json;
    if (!args.is_object()) return json::object();
    if (!args.contains("patch") || !args["patch"].is_array()) return args;
    json normalized = json::object();
    for (const auto& item : args["patch"]) {
        if (!item.is_object()) continue;
        const std::string key = item.value("key", "");
        if (!key.empty() && item.contains("to")) normalized[key] = item["to"];
    }
    if (args.contains("reset_keys")) normalized["reset_keys"] = args["reset_keys"];
    if (!normalized.empty()) {
        // Preserve malformed metadata too: strict validation must fail closed,
        // never discard an identity and accidentally use the current selection.
        for (const auto* key : {"recommend_id", "scope", "object_name", "object_uid", "instance_index", "expected_values", "expected_overrides"})
            if (args.contains(key)) normalized[key] = args[key];
    }
    return normalized;
}

}}}} // namespace Slic3r::GUI::Bridge::ObjectTarget
