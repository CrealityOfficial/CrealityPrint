#pragma once

#include <nlohmann/json.hpp>
#include <algorithm>
#include <stdexcept>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Bridge { namespace Applicability {

// The production caller supplies strict native option parsing and the existing
// ConfigManipulation rules. Tests exercise this same copy/merge/probe contract
// without constructing GUI windows or writing live configuration.
template<class Configuration, class ApplyValue, class Probe, class Label>
nlohmann::json Evaluate(const Configuration& baseline, const nlohmann::json& patch,
                       bool allow_legacy_support_linkage, ApplyValue apply_value,
                       Probe probe, Label label)
{
    using json = nlohmann::json;
    json result = {{"success", true}, {"valid_keys", json::array()},
                   {"blocked_keys", json::array()}, {"invalid_keys", json::array()}};
    if (!patch.is_object())
        return {{"success", false}, {"error_code", "INVALID_PROPOSED_PATCH"},
                {"message", "proposed_patch must be an object of parameter values."}};
    Configuration candidate = baseline;
    std::vector<std::string> parsed_keys;
    for (const auto& [key, value] : patch.items()) {
        try {
            const std::string reason = apply_value(candidate, key, value);
            if (reason.empty()) {
                parsed_keys.push_back(key);
            } else {
                result["invalid_keys"].push_back({{"key", key}, {"label", label(key)}, {"reason", reason}});
            }
        } catch (const std::exception& e) {
            result["invalid_keys"].push_back({{"key", key}, {"label", label(key)},
                                               {"reason", std::string("Invalid parameter value: ") + e.what()}});
        } catch (...) {
            return {{"success", false}, {"error_code", "CONFIG_APPLICABILITY_FAILED"},
                    {"message", "Unable to parse the proposed configuration."}};
        }
    }
    try {
        // Compatibility for real apply only. A recommendation must explicitly
        // include its prerequisite; preflight never silently enables support.
        if (allow_legacy_support_linkage && patch.contains("support_type") && !patch.contains("enable_support")) {
            const auto found = std::find(parsed_keys.begin(), parsed_keys.end(), "support_type");
            if (found != parsed_keys.end()) {
                const auto reason = apply_value(candidate, "enable_support", json(true));
                if (!reason.empty()) throw std::runtime_error(reason);
            }
        }
        const auto disabled = probe(candidate);
        for (const auto& key : parsed_keys) {
            if (disabled.count(key))
                result["blocked_keys"].push_back({{"key", key}, {"label", label(key)},
                    {"reason", "This parameter is disabled by the current effective settings and proposed prerequisite values."}});
            else
                result["valid_keys"].push_back(key);
        }
    } catch (const std::exception& e) {
        return {{"success", false}, {"error_code", "CONFIG_APPLICABILITY_FAILED"},
                {"message", std::string("Unable to evaluate parameter dependencies: ") + e.what()}};
    } catch (...) {
        return {{"success", false}, {"error_code", "CONFIG_APPLICABILITY_FAILED"},
                {"message", "Unable to evaluate parameter dependencies."}};
    }
    return result;
}

}}}} // namespace Slic3r::GUI::Bridge::Applicability
