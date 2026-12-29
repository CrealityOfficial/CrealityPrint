#ifndef slic3r_ProfileUpdatePolicy_hpp_
#define slic3r_ProfileUpdatePolicy_hpp_

#include <map>
#include <optional>
#include <algorithm>
#include <cstdint>
#include <set>
#include <string>
#include <nlohmann/json.hpp>
#include "libslic3r/Semver.hpp"

namespace Slic3r::GUI::ProfileUpdatePolicy {

using Versions = std::map<std::string, std::string>;
using Packages = std::map<std::string, nlohmann::json>;

// Old clients persist the model default as a selection too. A differing
// saved choice or an active project's own bed takes precedence.
inline bool should_follow_bed_default(int previous, int next, const std::string& saved,
                                      std::optional<int> project_bed)
{
    return previous != next && (saved.empty() || saved == std::to_string(previous)) &&
           (!project_bed || *project_bed == previous);
}

inline void filter_preset_packages(nlohmann::json& printers, const std::set<std::string>& require_multi)
{
    if (!printers.is_array()) return;
    printers.erase(std::remove_if(printers.begin(), printers.end(), [&](const nlohmann::json& printer) {
        const auto id = printer.find("printerIntName");
        if (id == printer.end() || !id->is_string() || !require_multi.count(id->get<std::string>()))
            return false;
        const auto flag = printer.find("isMultiConfigInOne");
        const auto url = printer.find("zipUrl");
        return flag == printer.end() || !flag->is_boolean() || !flag->get<bool>() ||
               url == printer.end() || !url->is_string() || url->get_ref<const std::string&>().empty();
    }), printers.end());
}

// The machine picker also needs bundled models with no compatible cloud package.
// Never turn a bundled catalog entry into an offer to download its old ZIP.
inline void restore_bundled_printers(nlohmann::json& catalog, const nlohmann::json& bundled,
                                     const std::set<std::string>& require_multi)
{
    auto& printers = catalog.at("printerList");
    auto missing = require_multi;
    for (const auto& printer : printers)
        missing.erase(printer.value("printerIntName", std::string()));
    if (missing.empty()) return;

    std::set<int> needed_series;
    for (const auto& printer : bundled.at("printerList")) {
        if (!missing.count(printer.value("printerIntName", std::string()))) continue;
        auto local = printer;
        local["zipUrl"] = "";
        local.erase("isMultiConfigInOne");
        needed_series.insert(local.at("seriesId").get<int>());
        printers.push_back(std::move(local));
    }
    if (needed_series.empty()) return;
    auto& series = catalog["series"];
    for (const auto& entry : series)
        needed_series.erase(entry.at("id").get<int>());
    for (const auto& entry : bundled.at("series"))
        if (needed_series.erase(entry.at("id").get<int>())) series.push_back(entry);
}

inline std::string printer_model(const nlohmann::json& printer)
{
    std::string model = printer.value("name", std::string());
    if (!model.empty() && model.find("Creality") == std::string::npos && model.find("SPARKX") == std::string::npos)
        model = "Creality " + model;
    return model;
}

inline bool belongs_to_model(const std::string& profile, const std::string& model)
{
    if (profile == model) return true;
    if (profile.find(model + " ") != 0 || profile.size() <= model.size() + 8 ||
        profile.substr(profile.size() - 7) != " nozzle") return false;
    const auto diameter = profile.substr(model.size() + 1, profile.size() - model.size() - 8);
    return std::all_of(diameter.begin(), diameter.end(), [](char c) { return (c >= '0' && c <= '9') || c == '.'; }) &&
           std::count(diameter.begin(), diameter.end(), '.') <= 1 && diameter != ".";
}

// Native display versions may reset during migration; compare installed package identity.
inline bool needs_native_update(bool file_exists, const std::string& installed_url,
                                const std::string& available_url)
{
    return !available_url.empty() && (!file_exists || installed_url != available_url);
}

// Use the same installed filename for catalog entries and version records.
// Multiple extruders share one profile, except for the legacy D3 Pro format.
inline std::string profile_name(const nlohmann::json& printer)
{
    if (!printer.is_object() || !printer.contains("name") || !printer["name"].is_string() ||
        printer["name"].get<std::string>().empty() || !printer.contains("nozzleDiameter") ||
        !printer["nozzleDiameter"].is_array() || printer["nozzleDiameter"].empty())
        return {};
    for (const auto& nozzle : printer["nozzleDiameter"])
        if (!nozzle.is_string() || nozzle.get<std::string>().empty())
            return {};

    std::string model = printer["name"].get<std::string>();
    if (model.find("Creality") == std::string::npos && model.find("SPARKX") == std::string::npos)
        model = "Creality " + model;
    if (printer["nozzleDiameter"].size() > 1 && model != "Creality Sermoon D3 Pro" &&
        printer.value("printerIntName", std::string()) != "Sermoon D3 Pro")
        return model;
    return model + " " + printer["nozzleDiameter"][0].get<std::string>() + " nozzle";
}

// A shared multi-extruder package may install individually selectable nozzle
// presets named after the model and variant. All of them use the model receipt.
inline std::string local_profile_name(const std::string& name, const std::string& model,
                                      const std::string& variant, size_t nozzle_count)
{
    if (nozzle_count > 1 && model != "Creality Sermoon D3 Pro" && !model.empty() && !variant.empty() &&
        name == model + " " + variant + " nozzle")
        return model;
    return name;
}

// Select before comparing versions: an alias for a shared multi-extruder
// profile must not override the standard (0.4 mm) package's installed version.
inline Packages select_packages(const nlohmann::json& printers)
{
    Packages selected;
    if (!printers.is_array())
        return selected;
    for (const auto& printer : printers) {
        const std::string name = profile_name(printer);
        if (name.empty())
            continue;
        auto current = selected.find(name);
        if (current == selected.end() ||
            (current->second["nozzleDiameter"][0] != "0.4" && printer["nozzleDiameter"][0] == "0.4"))
            selected[name] = printer;
    }
    return selected;
}

// Added printers require confirmation even if their files or receipts are missing.
// Filtering by profile name also protects all aliases of shared nozzle profiles.
inline Packages select_automatic_packages(const nlohmann::json& printers,
                                         const std::set<std::string>& added_printers,
                                         const std::set<std::string>& whole_model_packages = {})
{
    auto selected = select_packages(printers);
    for (const auto& name : added_printers)
        selected.erase(name);
    for (auto it = selected.begin(); it != selected.end();) {
        const auto model = printer_model(it->second);
        bool added = false;
        if (whole_model_packages.count(model))
            for (const auto& name : added_printers) added |= belongs_to_model(name, model);
        if (added) it = selected.erase(it);
        else ++it;
    }
    return selected;
}

inline Versions installed_versions(const nlohmann::json& records)
{
    Versions versions;
    for (const auto& entry : select_packages(records))
        if (entry.second.contains("showVersion") && entry.second["showVersion"].is_string())
            versions[entry.first] = entry.second["showVersion"].get<std::string>();
    return versions;
}

inline boost::optional<Semver> parse_version(std::string version)
{
    if (!version.empty() && (version.front() == 'V' || version.front() == 'v'))
        version.erase(0, 1);
    if (version.empty() || version.front() < '0' || version.front() > '9')
        return boost::none;
    return Semver::parse(version);
}

// Automatic installation fills missing files only, regardless of the local version.
inline bool needs_install(bool file_exists, const std::string& available)
{
    return !file_exists && bool(parse_version(available));
}

inline bool needs_update(bool file_exists, const std::string& installed, const std::string& available)
{
    const auto remote = parse_version(available);
    if (!remote)
        return false; // A malformed server version cannot establish an update.
    if (!file_exists)
        return true;
    const auto local = parse_version(installed);
    // A beta profile without an installed package version needs reconciliation.
    return !local || *remote > *local;
}

// The online page lists local additions even when the current cloud catalog
// omits their packages. Only a matched package can offer an update.
inline nlohmann::json added_preset_rows(const nlohmann::json& catalog, const std::set<std::string>& added,
                                        const Versions& installed, const std::set<std::string>& files)
{
    const auto packages = select_packages(catalog);
    nlohmann::json rows = nlohmann::json::array();
    for (const auto& name : added) {
        const auto receipt = installed.find(name);
        const std::string current = receipt == installed.end() ? "" : receipt->second;
        nlohmann::json row = {{"profileName", name}, {"currentVersion", current}, {"hasUpdate", false}};
        const auto package = packages.find(name);
        if (package != packages.end()) {
            row["index"] = package->second.at("index");
            row["hasUpdate"] = needs_update(files.count(name) != 0, current, package->second.value("showVersion", std::string()));
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

// Clicking the update tip authorizes only the printers already added by the
// user. Always select from a fresh catalog, never from cached notification data.
inline Packages select_added_updates(const nlohmann::json& printers,
                                     const std::set<std::string>& added,
                                     const Versions& installed,
                                     const std::set<std::string>& existing_files)
{
    auto packages = select_packages(printers);
    for (auto it = packages.begin(); it != packages.end();) {
        const auto local = installed.find(it->first);
        if (added.count(it->first) == 0 ||
            !needs_update(existing_files.count(it->first) != 0,
                          local == installed.end() ? "" : local->second,
                          it->second.value("showVersion", std::string())))
            it = packages.erase(it);
        else
            ++it;
    }
    return packages;
}

// Repeated nozzleDiameter values describe toolheads, not the supported sizes.
inline std::string package_nozzle_sizes(const nlohmann::json& package)
{
    auto sizes = package.find("includedNozzleDiameters");
    if (sizes == package.end() || !sizes->is_array() || sizes->empty()) {
        if (!package.value("isMultiConfigInOne", false)) return {};
        sizes = package.find("nozzleDiameter");
    }
    if (sizes == package.end() || !sizes->is_array()) return {};
    std::set<std::string> unique;
    for (const auto& size : *sizes) {
        if (size.is_string() && !size.get_ref<const std::string&>().empty())
            unique.insert(size.get<std::string>());
        else if (size.is_number())
            unique.insert(size.dump());
    }
    if (unique.size() < 2) return {};
    std::string result;
    for (const auto& size : unique) {
        if (!result.empty()) result += " / ";
        result += size;
    }
    return result;
}

// descriptionI18n is localized by the catalog API using __CXY_OS_LANG_. Keep
// the text as plain text; missing notes must not become invented release notes.
inline std::string release_notes(const nlohmann::json& package)
{
    const auto notes = package.find("descriptionI18n");
    return notes != package.end() && notes->is_string() ? notes->get<std::string>() : std::string();
}

// Snooze is scoped to the cloud/account, installed profile identity and target
// version. Reject malformed/implausible timestamps instead of hiding updates forever.
inline bool is_snoozed(const nlohmann::json &records, const std::string &scope,
                       const std::string &name, const std::string &version, int64_t now)
{
    try {
        const auto &record = records.at(scope).at(name);
        // Older builds also wrote snoozes for X/Escape. Those records cannot
        // prove an explicit reminder choice and must not suppress future starts.
        if (!record.value("explicit", false)) return false;
        const auto saved_version = parse_version(record.at("version").get<std::string>());
        const auto target_version = parse_version(version);
        const int64_t until = record.at("until").get<int64_t>();
        return saved_version && target_version && *saved_version == *target_version &&
               until > now && until - now <= 24 * 60 * 60;
    } catch (...) { return false; }
}

inline void snooze(nlohmann::json &records, const std::string &scope,
                   const nlohmann::json &packages, int64_t now)
{
    if (!records.is_object()) records = nlohmann::json::object();
    if (!records[scope].is_object()) records[scope] = nlohmann::json::object();
    for (const auto &entry : select_packages(packages))
        records[scope][entry.first] = {{"version", entry.second.value("showVersion", std::string())},
                                      {"until", now + 24 * 60 * 60}, {"explicit", true}};
}

} // namespace Slic3r::GUI::ProfileUpdatePolicy

#endif
