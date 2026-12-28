#pragma once

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

namespace Slic3r::GUI::ProfilePackageIO {

inline std::set<std::string> multi_config_required_models(const std::filesystem::path& directory)
{
    std::set<std::string> models;
    for (const auto& file : std::filesystem::directory_iterator(directory)) {
        if (!file.is_regular_file() || file.path().extension() != ".json") continue;
        std::ifstream input(file.path(), std::ios::binary);
        if (nlohmann::json::parse(input).at("requireMultiConfigInOne").get<bool>())
            models.insert(file.path().stem().u8string());
    }
    return models;
}

inline std::set<std::string> type_nozzle_models(const std::filesystem::path& profiles_root)
{
    std::ifstream input(profiles_root / "Creality.json", std::ios::binary);
    if (!input) return {};
    const auto vendor = nlohmann::json::parse(input);
    std::map<std::string, nlohmann::json> profiles;
    for (const auto& entry : vendor.at("machine_list")) {
        std::ifstream file(profiles_root / "Creality" /
                           std::filesystem::u8path(entry.at("sub_path").get<std::string>()), std::ios::binary);
        if (file) profiles.emplace(entry.at("name").get<std::string>(), nlohmann::json::parse(file));
    }
    std::set<std::string> result;
    for (const auto& entry : profiles) {
        auto current = profiles.find(entry.first);
        std::set<std::string> visited;
        std::string model;
        bool type_schema = false;
        while (current != profiles.end() && visited.insert(current->first).second) {
            const auto& profile = current->second;
            if (model.empty()) model = profile.value("printer_model", std::string());
            const auto types = profile.find("printer_nozzle_types");
            type_schema |= types != profile.end() && types->is_array() && !types->empty();
            current = profiles.find(profile.value("inherits", std::string()));
        }
        if (type_schema && !model.empty()) result.insert(model);
    }
    return result;
}


inline bool matches(const std::filesystem::path& path, const nlohmann::json& content)
{
    std::ifstream input(path, std::ios::binary);
    return input && nlohmann::json::parse(input, nullptr, false) == content;
}

// Legacy packages store the model's default in the nozzle-specific machine.
inline void apply_package_bed_type(nlohmann::json& model, nlohmann::json& machine,
                                   const std::vector<std::string>& supported)
{
    const auto bed = machine.find("curr_bed_type");
    if (bed == machine.end())
        return;
    if (bed->is_string()) {
        const auto& value = bed->get_ref<const std::string&>();
        if (std::find(supported.begin(), supported.end(), value) != supported.end())
            model["default_bed_type"] = value;
    }
    machine.erase(bed);
}

inline bool migrate_machine_model(const std::filesystem::path& legacy,
                                  const std::filesystem::path& target)
{
    if (std::filesystem::exists(target) || !std::filesystem::exists(legacy))
        return false;

    nlohmann::json model;
    {
        std::ifstream input(legacy, std::ios::binary);
        model = nlohmann::json::parse(input);
    } // Windows requires the read handle to be closed before rename.
    if (model.value("type", std::string()) != "machine_model")
        return false;
    std::filesystem::rename(legacy, target);
    return true;
}

inline bool validate_manifest(const std::filesystem::path& vendor_root,
                              const nlohmann::json& manifest,
                              std::string* reason = nullptr)
{
    const std::map<std::string, std::string> lists {
        {"machine_model_list", "machine_model"},
        {"machine_list", "machine"},
        {"filament_list", "filament"},
        {"process_list", "process"}
    };
    auto fail = [reason](const std::string& message) {
        if (reason != nullptr)
            *reason = message;
        return false;
    };
    if (!manifest.is_object())
        return fail("profile manifest is not an object");

    for (const auto& [list_name, expected_type] : lists) {
        const auto list = manifest.find(list_name);
        if (list == manifest.end())
            continue;
        if (!list->is_array())
            return fail(list_name + " is not an array");
        for (const auto& entry : *list) {
            if (!entry.is_object() || !entry.contains("sub_path") || !entry["sub_path"].is_string())
                return fail(list_name + " contains an entry without sub_path");
            const std::string sub_path = entry["sub_path"].get<std::string>();
            const auto file = vendor_root / std::filesystem::u8path(sub_path);
            std::ifstream input(file, std::ios::binary);
            if (!input)
                return fail("missing profile file: " + sub_path);
            const auto profile = nlohmann::json::parse(input, nullptr, false);
            if (profile.is_discarded() || !profile.is_object())
                return fail("invalid profile JSON: " + sub_path);
            if (profile.value("type", std::string()) != expected_type)
                return fail("unexpected profile type in " + sub_path + ": expected " + expected_type);
        }
    }
    return true;
}
} // namespace Slic3r::GUI::ProfilePackageIO
