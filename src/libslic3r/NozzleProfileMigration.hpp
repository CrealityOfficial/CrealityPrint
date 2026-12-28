#pragma once

#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>

namespace Slic3r {

// Work on the parsed copy only. Package checksums and receipts cover the original bytes.
// Old projects can contain empty defaults for either spelling, even on ordinary printers.
inline void normalize_nozzle_type_keys(nlohmann::json &profile)
{
    if (!profile.is_object())
        return;
    for (const std::string prefix : {"printer", "print", "filament"}) {
        const std::string legacy = prefix + "_nozzle_type";
        const auto old = profile.find(legacy);
        if (old == profile.end())
            continue;
        const std::string key = legacy + "s";
        const auto empty_rows = [](const nlohmann::json &rows) {
            return rows.is_array() && (rows.empty() || (rows.size() == 1 && rows.front() == ""));
        };
        if (!empty_rows(*old) && *old != "") {
            if (!old->is_array())
                throw std::runtime_error("Invalid nozzle parameter schema: expected an array for " + legacy);
            if (const auto current = profile.find(key); current != profile.end() &&
                !empty_rows(*current) && *current != *old)
                throw std::runtime_error("Invalid nozzle parameter schema: conflicting " + legacy + " and " + key);
            profile[key] = *old;
            // Older project exports also wrote the default positional selectors.
            // Only the named rows identify parameters in these tables.
            if (profile.value("name", "") == "project_settings" || profile.contains("inherits_group")) {
                profile.erase(prefix + "_extruder_variant");
                profile.erase(prefix + "_nozzle_variant");
                if (prefix != "filament")
                    profile.erase(prefix + "_extruder_id");
            }
        }
        profile.erase(legacy);
    }
}

} // namespace Slic3r
