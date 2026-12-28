#pragma once

#include <algorithm>
#include <cctype>
#include <cmath>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>
#include <openssl/sha.h>

namespace Slic3r::GUI::NativeProfileBundle {
using Json = nlohmann::json;
using Reader = std::function<std::string(const std::string&)>;
using Validator = std::function<void(const Json&)>;
inline const std::map<std::string, std::string> groups {
    {"machine_model_list", "machine_model"}, {"machine_list", "machine"},
    {"process_list", "process"}, {"filament_list", "filament"}
};

inline void require(bool condition, const std::string& message)
{
    if (!condition)
        throw std::runtime_error(message);
}

inline std::string sha256(const std::string& bytes)
{
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size(), digest);
    const char* hex = "0123456789abcdef";
    std::string result;
    for (unsigned char value : digest) {
        result += hex[value >> 4];
        result += hex[value & 15];
    }
    return result;
}

// Use the same restrictions on every platform, including Windows ADS, aliases,
// reserved devices and case-insensitive paths. No archive path is extracted directly.
inline bool safe_path(const std::string& path)
{
    if (path.empty() || path.front() == '/' || path.back() == '/')
        return false;
    size_t start = 0;
    while (start < path.size()) {
        const auto end = path.find('/', start);
        const std::string part = path.substr(start, end == std::string::npos ? end : end - start);
        if (part.empty() || part == "." || part == ".." || part.back() == '.' || part.back() == ' ')
            return false;
        std::string base = part.substr(0, part.find('.'));
        for (char& c : base) c = char(std::toupper(static_cast<unsigned char>(c)));
        if (base == "CON" || base == "PRN" || base == "AUX" || base == "NUL" ||
            (base.size() == 4 && (base.substr(0, 3) == "COM" || base.substr(0, 3) == "LPT") &&
             base[3] >= '1' && base[3] <= '9'))
            return false;
        for (unsigned char c : part)
            if (c < 32 || std::string("\\:<>\"|?*").find(char(c)) != std::string::npos)
                return false;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return true;
}

inline std::string folded(std::string value)
{
    for (char& c : value) c = char(std::tolower(static_cast<unsigned char>(c)));
    return value;
}

inline void check_profile_path(const std::string& path, const std::string& type)
{
    const std::string directory = type == "machine_model" ? "machine" : type;
    require(safe_path(path) && path.find(directory + "/") == 0 &&
            path.find('/', directory.size() + 1) == std::string::npos &&
            path.size() > 5 && path.substr(path.size() - 5) == ".json", "Invalid profile path: " + path);
}

struct Entry {
    std::string group, path, name, role, bytes;
    Json profile;
};
struct Bundle {
    Json manifest;
    std::vector<Entry> entries;
};
using Identity = std::pair<std::string, std::string>;

inline Bundle read(const Json& manifest, const Reader& read_file, const Validator& validate,
                   const std::string& printer_id, const std::string& model)
{
    require(manifest.at("format") == "creality-native-preset-bundle" &&
            manifest.at("format_version") == 2, "Unsupported native package format; update the client");
    require(manifest.at("vendor") == "Creality" && manifest.at("printer_int_name") == printer_id &&
            manifest.at("printer_model") == model && manifest.at("package_id") == "Creality/" + printer_id,
            "Package identity does not match the requested printer");
    require(!printer_id.empty() && safe_path(printer_id) && printer_id.find('/') == std::string::npos,
            "Invalid package identity");
    const auto version = manifest.at("package_version").get<std::string>();
    require(!version.empty() && std::all_of(version.begin(), version.end(), [](unsigned char c) { return std::isdigit(c); }),
            "Invalid package version");
    const std::set<std::string> capabilities {"native-preset-bundle-v2", "transactional-model-profile-install"};
    for (const char* section : {"client_requirements", "compatibility"}) {
        require(manifest.at(section).at("required_capabilities").is_array(), "Invalid required capabilities");
        for (const auto& capability : manifest.at(section).at("required_capabilities"))
            require(capability.is_string() && capabilities.count(capability.get<std::string>()),
                    "Package requires an unsupported client capability; update the client");
    }
    // v2 currently accepts self-contained packages only. Never silently substitute
    // a different bundled template or graphical dependency.
    for (const char* key : {"external_preset_templates", "client_graphical_assets"})
        require(manifest.at("dependencies").at(key).is_array() && manifest.at("dependencies").at(key).empty(),
                "External package dependencies are not supported; update the client");
    require(manifest.at("client_requirements").at("builtin_resources").is_array() &&
            manifest.at("client_requirements").at("builtin_resources").empty(),
            "Pinned builtin resources are not supported; update the client");
    require(manifest.at("installation").at("ownership_scope") == manifest.at("package_id") &&
            manifest.at("installation").at("target_vendor_directory") == "system/Creality" &&
            manifest.at("installation").at("mode") == "atomic-model-package-update",
            "Unsupported package installation policy");

    Bundle bundle {manifest, {}};
    std::set<std::string> paths, archive_paths;
    std::map<Identity, size_t> entry_indices;
    for (const auto& [group, type] : groups) {
        require(manifest.at(group).is_array(), "Invalid profile list: " + group);
        for (const auto& item : manifest.at(group)) {
            Entry entry {group, item.at("sub_path"), item.at("name"), item.at("role"), {}, {}};
            check_profile_path(entry.path, type);
            const auto archive_path = item.at("archive_path").get<std::string>();
            require(safe_path(archive_path), "Unsafe archive path: " + archive_path);
            require(paths.insert(folded(entry.path)).second && archive_paths.insert(folded(archive_path)).second,
                    "Duplicate package path: " + entry.path);
            require(entry.role == (type == "machine_model" ? "machine_model" : "preset") ||
                    (type != "machine_model" && entry.role == "template"), "Invalid profile role");
            entry.bytes = read_file(archive_path);
            require(sha256(entry.bytes) == item.at("sha256"), "Checksum mismatch: " + archive_path);
            entry.profile = Json::parse(entry.bytes);
            require(entry.profile.at("name") == entry.name && entry.profile.at("type") == type,
                    "Profile identity mismatch: " + entry.path);
            if (type != "machine_model") {
                require(entry.profile.at("from") == "system" &&
                        entry.profile.at("instantiation") == (entry.role == "template" ? "false" : "true"),
                        "Invalid preset metadata: " + entry.path);
                validate(entry.profile);
            } else {
                require(entry.name == model, "Unexpected machine model");
                for (const auto& value : entry.profile)
                    require(value.is_string(), "Machine model metadata must be strings");
            }
            require(entry_indices.emplace(Identity {type, entry.name}, bundle.entries.size()).second,
                    "Duplicate profile identity: " + entry.name);
            bundle.entries.push_back(std::move(entry));
        }
    }
    require(manifest.at("machine_model_list").size() == 1, "Expected one machine model");
    std::map<Identity, Json> resolved;
    std::set<Identity> visiting;
    std::vector<size_t> load_order;
    std::function<Json(const Identity&)> resolve = [&](const Identity& id) -> Json {
        const auto cached = resolved.find(id);
        if (cached != resolved.end()) return cached->second;
        const auto entry = entry_indices.find(id);
        require(entry != entry_indices.end(), "Missing inherited/default profile: " + id.second);
        require(visiting.insert(id).second, "Inheritance cycle: " + id.second);
        const Json& profile = bundle.entries[entry->second].profile;
        Json value = Json::object();
        const auto parent = profile.value("inherits", std::string());
        if (!parent.empty()) value = resolve({id.first, parent});
        value.update(profile);
        visiting.erase(id);
        resolved[id] = value;
        load_order.push_back(entry->second);
        return value;
    };
    for (const auto& entry : bundle.entries) resolve({groups.at(entry.group), entry.name});
    const auto supported = manifest.at("supported_nozzle_diameters").get<std::vector<std::string>>();
    require(!supported.empty() && std::set<std::string>(supported.begin(), supported.end()).size() == supported.size(),
            "Invalid supported nozzle diameters");
    std::set<std::string> found_diameters;
    std::set<std::string> setting_ids;
    for (const auto& entry : bundle.entries) {
        if (entry.role != "preset") continue;
        const auto type = groups.at(entry.group);
        const auto& profile = resolved.at({type, entry.name});
        require(setting_ids.insert(profile.at("setting_id").get<std::string>()).second,
                "Duplicate preset setting_id");
        if (type == "machine") {
            require(profile.at("printer_model") == model, "Preset belongs to another model");
            const auto diameter = profile.at("printer_variant").get<std::string>();
            require(std::find(supported.begin(), supported.end(), diameter) != supported.end() &&
                    found_diameters.insert(diameter).second, "Unexpected or duplicate nozzle preset");
            const auto& nozzles = profile.at("nozzle_diameter");
            require(nozzles.is_array() && !nozzles.empty(), "Missing physical nozzles");
            for (const auto& nozzle : nozzles) require(nozzle == diameter, "Inconsistent physical nozzle diameters");
            auto check_default = [&](const std::string& kind, const std::string& name) {
                const Json target = resolve({kind, name});
                require(target.at("instantiation") == "true", "Default points to a template");
                const auto compatible = target.at("compatible_printers").get<std::vector<std::string>>();
                require(std::find(compatible.begin(), compatible.end(), entry.name) != compatible.end(),
                        "Default preset is incompatible with the printer");
            };
            check_default("process", profile.at("default_print_profile"));
            require(!profile.at("default_filament_profile").empty(), "Missing default filament");
            for (const auto& name : profile.at("default_filament_profile")) check_default("filament", name);
        } else {
            require(!profile.at("compatible_printers").empty(), "Missing compatible printers");
            for (const auto& name : profile.at("compatible_printers")) {
                const Json machine = resolve({"machine", name.get<std::string>()});
                require(machine.at("printer_model") == model && machine.at("instantiation") == "true",
                        "Preset is compatible with a foreign printer or template");
            }
            if (type == "process") {
                const auto height = profile.at("layer_height").get<std::string>();
                const double value = std::stod(height);
                require(std::isfinite(value) && value > 0, "Invalid process layer height");
            }
        }
    }
    require(found_diameters == std::set<std::string>(supported.begin(), supported.end()), "Incomplete nozzle preset set");
    const auto base = manifest.at("multi_diameter_base_printer").get<std::string>();
    require(resolve({"machine", base}).at("instantiation") == "true", "Missing multi-diameter base printer");
    // Older clients load the vendor index sequentially. Archives may put descendants first.
    std::vector<Entry> ordered;
    ordered.reserve(load_order.size());
    for (size_t index : load_order)
        ordered.push_back(std::move(bundle.entries[index]));
    bundle.entries = std::move(ordered);
    return bundle;
}

// Bootstrap ownership for profiles shipped with the application. Ancestors are
// owned only when no other indexed preset depends on them (including transitively).
inline std::set<std::string> model_owned_paths(const Json& index, const Reader& read_file, const std::string& model)
{
    std::map<Identity, Json> profiles;
    std::map<Identity, std::string> paths;
    for (const auto& [group, type] : groups)
        for (const auto& item : index.at(group)) {
            const std::string path = item.at("sub_path");
            check_profile_path(path, type);
            const Identity id {type, item.at("name")};
            profiles[id] = Json::parse(read_file(path));
            paths[id] = path;
        }
    auto ancestors = [&](Identity id) {
        std::vector<Identity> chain;
        std::set<Identity> seen;
        while (profiles.count(id)) {
            require(seen.insert(id).second, "Installed profile inheritance cycle");
            chain.push_back(id);
            const auto parent = profiles.at(id).value("inherits", std::string());
            if (parent.empty()) break;
            id.second = parent;
        }
        return chain;
    };
    std::set<Identity> owned;
    std::set<std::string> machines;
    for (const auto& [id, profile] : profiles) {
        if (id.first != "machine") continue;
        for (const auto& parent : ancestors(id)) {
            const auto& p = profiles.at(parent);
            if (!p.contains("printer_model")) continue;
            if (p.at("printer_model") == model) {
                machines.insert(id.second);
                owned.insert(id);
            }
            break;
        }
    }
    for (const auto& [id, profile] : profiles) {
        if (id.first == "machine_model" && id.second == model) owned.insert(id);
        if (id.first != "process" && id.first != "filament") continue;
        for (const auto& parent : ancestors(id)) {
            const auto& p = profiles.at(parent);
            if (!p.contains("compatible_printers")) continue;
            const auto compatible = p.at("compatible_printers").get<std::vector<std::string>>();
            if (!compatible.empty() && std::all_of(compatible.begin(), compatible.end(),
                [&](const std::string& name) { return machines.count(name); })) owned.insert(id);
            break;
        }
    }
    auto candidates = owned;
    for (const auto& id : owned)
        for (const auto& parent : ancestors(id)) candidates.insert(parent);
    // Even a shared template which happens to carry printer_model must survive.
    for (const auto& [id, profile] : profiles)
        if (!candidates.count(id))
            for (const auto& parent : ancestors(id)) candidates.erase(parent);
    std::set<std::string> result;
    for (const auto& id : candidates) result.insert(paths.at(id));
    return result;
}

struct Plan {
    Json index;
    std::vector<std::string> remove;
};

// Windows resolves case variants to the same system profile destination.
inline std::string system_path_key(const std::string& path)
{
#ifdef _WIN32
    return folded(path);
#else
    return path;
#endif
}

inline Plan plan(const Bundle& bundle, const Json& index, const std::set<std::string>& owned,
                 const Reader& read_file)
{
    Plan result {index, {}};
    std::set<std::string> incoming, folded_paths;
    std::set<Identity> incoming_ids, removed_ids;
    for (const auto& entry : bundle.entries) {
        incoming.insert(system_path_key(entry.path));
        folded_paths.insert(folded(entry.path));
        incoming_ids.emplace(groups.at(entry.group), entry.name);
    }
    for (const auto& [group, type] : groups)
        for (const auto& item : index.at(group)) {
            const std::string path = item.at("sub_path");
            const Identity id {type, item.at("name")};
            if ((owned.count(path) || incoming.count(system_path_key(path))) && !incoming_ids.count(id))
                removed_ids.insert(id);
        }
    for (const auto& [group, type] : groups) {
        Json merged = Json::array();
        size_t first_dependent = index.at(group).size();
        for (const auto& item : index.at(group)) {
            const std::string path = item.at("sub_path"), name = item.at("name");
            // The package supplies the index record for each file it writes.
            if (incoming.count(system_path_key(path))) continue;
            require(!folded_paths.count(folded(path)), "Profile path differs only by case: " + path);
            if (owned.count(path)) continue;
            require(!incoming_ids.count({type, name}), "Profile index collision: " + path);
            const Json profile = Json::parse(read_file(path));
            const Identity parent {type, profile.value("inherits", std::string())};
            require(!removed_ids.count(parent), "Another model depends on a removed template: " + name);
            if (incoming_ids.count(parent))
                first_dependent = std::min(first_dependent, merged.size());
            merged.push_back(item);
        }
        // Sequential loaders need the new templates before retained dependents.
        Json entries = Json::array();
        for (const auto& entry : bundle.entries)
            if (entry.group == group) entries.push_back({{"name", entry.name}, {"sub_path", entry.path}});
        merged.insert(merged.begin() + std::min(first_dependent, merged.size()), entries.begin(), entries.end());
        result.index[group] = std::move(merged);
    }
    for (const auto& path : owned)
        if (!incoming.count(system_path_key(path))) result.remove.push_back(path);
    return result;
}

inline void update_versions(Json& cache, const Bundle& bundle, const std::string& show_version)
{
    if (!cache.contains("Creality")) cache["Creality"] = Json::array();
    require(cache["Creality"].is_array(), "Invalid installed version records");
    const std::string model = bundle.manifest.at("printer_model");
    // Receipt is per model; legacy display records remain per nozzle for the UI.
    for (const auto& diameter : bundle.manifest.at("supported_nozzle_diameters")) {
        bool found = false;
        for (auto& record : cache["Creality"]) {
            if (record.value("name", std::string()) != model || !record.contains("nozzleDiameter") ||
                !record["nozzleDiameter"].is_array() || record["nozzleDiameter"].empty() ||
                record["nozzleDiameter"][0] != diameter) continue;
            record["showVersion"] = show_version;
            record["nozzleDiameter"] = Json::array({diameter});
            record["package_version"] = bundle.manifest.at("package_version");
            record["updating"] = false;
            found = true;
        }
        if (!found) cache["Creality"].push_back({{"name", model}, {"nozzleDiameter", Json::array({diameter})},
            {"showVersion", show_version}, {"package_version", bundle.manifest.at("package_version")}, {"updating", false}});
    }
}
} // namespace Slic3r::GUI::NativeProfileBundle
