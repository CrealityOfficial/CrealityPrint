#include "BaseColorSpectraCache.hpp"

#include "libslic3r/ColorDecomposeKM.hpp"
#include "libslic3r/Utils.hpp"
#include "cr_km_recipe.h"

#include <boost/algorithm/string.hpp>
#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>
#include <boost/uuid/detail/sha1.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace Slic3r { namespace GUI { namespace BaseColorSpectraCache {
namespace {

using Json = nlohmann::json;

constexpr const char* kComment =
    "Base color reflectance spectra for K-M mixing. Generated from the "
    "official/materialList Hyper PLA mixData; bundled data is used until a "
    "complete validated network response is available. HEX is computed from "
    "each entry's spectrum using D65/2-degree sRGB.";
constexpr const char* kGrid =
    "360,370,380,390,400,410,420,430,440,450,460,470,480,490,500,510,520,"
    "530,540,550,560,570,580,590,600,610,620,630,640,650,660,670,680,690,"
    "700,710,720,730,740,750,760,770,780";

const std::array<std::pair<const char*, const char*>, 8> kRecipeColors{{
    {"CMYW", "Cyan"}, {"CMYW", "Magenta"}, {"CMYW", "Yellow"}, {"CMYW", "White"},
    {"RYBW", "Red"}, {"RYBW", "Yellow"}, {"RYBW", "Blue"}, {"RYBW", "White"}
}};

const std::map<std::string, std::string> kSourceColors{
    {"Cyan", "Blue"}, {"Magenta", "Viva Magenta"}, {"Yellow", "Yellow"},
    {"White", "White"}, {"Red", "Red"}, {"Blue", "Blue"}
};

std::mutex& cache_mutex()
{
    static std::mutex mutex;
    return mutex;
}

boost::filesystem::path cache_root()
{
    return boost::filesystem::path(data_dir()) / "filament_mixing";
}

boost::filesystem::path cache_path()
{
    return cache_root() / "base_color_spectra.json";
}

boost::filesystem::path bundled_path()
{
    return boost::filesystem::path(resources_dir()) / "filament_mixing" / "base_color_spectra.json";
}

std::string text(const Json& item, const char* key)
{
    return item.contains(key) && item[key].is_string() ? item[key].get<std::string>() : std::string();
}

ReflectanceSpectrum read_spectrum(const Json& entry)
{
    if (!entry.contains("spectrum") || !entry["spectrum"].is_array() ||
        entry["spectrum"].size() != KM_SPECTRUM_POINTS)
        throw std::runtime_error("Base spectrum must contain 43 points");
    ReflectanceSpectrum spectrum{};
    for (size_t i = 0; i < spectrum.size(); ++i) {
        const Json& value = entry["spectrum"][i];
        if (!value.is_number()) throw std::runtime_error("Non-numeric base spectrum value");
        const double number = value.get<double>();
        if (!std::isfinite(number) || number < 0.0 || number > 100.0)
            throw std::runtime_error("Base spectrum value out of range");
        spectrum[i] = number;
    }
    return spectrum;
}

std::string spectrum_hex(const ReflectanceSpectrum& spectrum)
{
    return rgb_to_hex(lab_to_srgb(xyz_to_lab(reflectance_to_xyz(spectrum))));
}

bool normalize_hex_fields(Json& root)
{
    if (!root.is_object() || !root.contains("entries") || !root["entries"].is_array())
        throw std::runtime_error("Invalid base spectrum entries");
    bool changed = false;
    for (const char* collection : {"entries", "additional_materials"}) {
        if (!root.contains(collection)) continue;
        if (!root[collection].is_array()) throw std::runtime_error("Invalid material collection");
        for (Json& entry : root[collection]) {
            if (!entry.is_object()) throw std::runtime_error("Invalid base spectrum entry");
            const std::string hex = spectrum_hex(read_spectrum(entry));
            if (text(entry, "HEX") != hex) {
                entry["HEX"] = hex;
                changed = true;
            }
            // Persist only the canonical color derived from the measured spectrum.
            if (entry.erase("official_hex") != 0)
                changed = true;
        }
    }
    if (changed)
        root["_comment"] = kComment;
    return changed;
}

void validate(const Json& root)
{
    if (!root.is_object() || !root.contains("entries") || !root["entries"].is_array() ||
        (root["entries"].size() != kRecipeColors.size() && root["entries"].size() != kRecipeColors.size() + 4))
        throw std::runtime_error("Base spectrum cache must contain eight standard entries and optionally four translucent entries");

    std::set<std::tuple<std::string, std::string, std::string>> found;
    for (const Json& entry : root["entries"]) {
        const std::string material = text(entry, "material");
        const bool translucent = material == "Hyper PLA Translucent";
        if (!entry.is_object() || (material != "Hyper PLA" && !translucent))
            throw std::runtime_error("Invalid base spectrum material");
        const std::string mode = text(entry, "mode");
        const std::string base_color = text(entry, "base_color");
        if (translucent) {
            // Accept legacy TD values so bundled synchronization can upgrade
            // them without discarding independently refreshed standard spectra.
            const bool has_td = entry.contains("td") && entry["td"].is_number();
            const double td = has_td ? entry["td"].get<double>() : 0.0;
            const bool valid_td = td == 9.0 ||
                ((base_color == "Cyan" || base_color == "Magenta") && td == 6.0) ||
                (base_color == "White" && td == 14.0);
            if (!has_td || !valid_td)
                throw std::runtime_error("Invalid translucent base spectrum TD (C/M: 6 or legacy 9; Y: 9; W: 14 or legacy 9)");
        }
        if (!found.emplace(material, mode, base_color).second)
            throw std::runtime_error("Duplicate base spectrum entry");
        const ReflectanceSpectrum spectrum = read_spectrum(entry);
        const std::string hex = text(entry, "HEX");
        if (entry.contains("official_hex") || hex != spectrum_hex(spectrum))
            throw std::runtime_error("Base spectrum HEX does not match its spectrum");
    }
    for (const auto& required : kRecipeColors) {
        if (!found.count({"Hyper PLA", required.first, required.second}))
            throw std::runtime_error("Missing base spectrum entry");
    }
    if (root["entries"].size() > kRecipeColors.size()) {
        for (const char* base_color : {"Cyan", "Magenta", "Yellow", "White"})
            if (!found.count({"Hyper PLA Translucent", "CMYW", base_color}))
                throw std::runtime_error("Missing translucent base spectrum entry");
    }
}

Json read_document(const boost::filesystem::path& path)
{
    boost::nowide::ifstream stream(path.string());
    if (!stream) throw std::runtime_error("Cannot open " + path.string());
    Json root;
    stream >> root;
    return root;
}

Json read_validated(const boost::filesystem::path& path)
{
    Json root = read_document(path);
    normalize_hex_fields(root);
    validate(root);
    return root;
}

using MaterialKey = std::pair<std::string, std::string>;
using RoleKey = std::tuple<std::string, std::string, std::string, std::string>;

std::string material_library(const Json& entry)
{
    if (entry.contains("library_id")) {
        const std::string library = text(entry, "library_id");
        if (library.empty()) throw std::runtime_error("Invalid material library");
        return library;
    }
    if (text(entry, "material") == "Hyper PLA") return "hyper_pla";
    if (text(entry, "material") == "Hyper PLA Translucent") return "hyper_pla_translucent";
    // Old additional references can identify their library before IDs are removed.
    for (const char* key : {"id", "legacy_reference_id"}) {
        const std::string reference = text(entry, key);
        if (reference.rfind("reference:hyper_pla:", 0) == 0) return "hyper_pla";
        if (reference.rfind("reference:polymaker:", 0) == 0) return "polymaker";
    }
    throw std::runtime_error("Material library is missing");
}

RoleKey material_role(const Json& entry, const char* collection)
{
    return {material_library(entry), text(entry, "material"), text(entry, "base_color"),
            std::string(collection) == "entries" ? text(entry, "mode") : std::string()};
}

// Roles are used only to migrate missing SKUs. Canonical identity is library/SKU.
void normalize_materials(Json& target, const Json& reference)
{
    if (!target.is_object()) throw std::runtime_error("Invalid material cache");
    std::map<RoleKey, std::set<std::string>> reference_skus;
    for (const char* collection : {"entries", "additional_materials"}) {
        if (!reference.contains(collection) || !reference[collection].is_array()) continue;
        for (const Json& entry : reference[collection]) {
            if (entry.is_object() && !text(entry, "sku").empty())
                reference_skus[material_role(entry, collection)].insert(text(entry, "sku"));
        }
    }
    for (const char* collection : {"entries", "additional_materials"}) {
        if (!target.contains(collection)) continue;
        if (!target[collection].is_array()) throw std::runtime_error("Invalid material collection");
        for (Json& entry : target[collection]) {
            if (!entry.is_object() || text(entry, "material").empty() || text(entry, "base_color").empty())
                throw std::runtime_error("Material role is missing");
            const RoleKey role = material_role(entry, collection);
            if (!entry.contains("sku")) {
                const auto found = reference_skus.find(role);
                if (found != reference_skus.end() && found->second.size() == 1) {
                    entry["sku"] = *found->second.begin();
                } else if (found == reference_skus.end() && !text(entry, "filament_id").empty()) {
                    // Keep the legacy identity until authoritative metadata is available.
                    // Otherwise a provisional SKU would be mistaken for a user override later.
                    continue;
                } else {
                    throw std::runtime_error("Cannot uniquely determine material SKU");
                }
            }
            if (text(entry, "sku").empty()) throw std::runtime_error("Invalid material SKU");
            if (!entry.contains("library_id")) entry["library_id"] = std::get<0>(role);
            entry.erase("id");
            entry.erase("filament_id");
            entry.erase("legacy_reference_id");
        }
    }
}

// Preserve explicit user SKUs and extensions while replacing official spectra.
Json merge_official_cache(const Json& previous, const Json& official)
{
    Json merged = previous.is_object() ? previous : Json::object();
    for (auto it = official.begin(); it != official.end(); ++it) {
        const std::string& key = it.key();
        if (key == "entries" || key == "additional_materials") continue;
        if (!merged.contains(key) || key == "_comment" || key == "_units" || key == "_grid" || key == "source")
            merged[key] = it.value();
    }
    Json entries = Json::array();
    for (const Json& fresh : official["entries"]) {
        Json entry = fresh;
        if (previous.is_object() && previous.contains("entries") && previous["entries"].is_array()) {
            for (const Json& old : previous["entries"]) {
                if (old.is_object() && text(old, "mode") == text(fresh, "mode") &&
                    text(old, "material") == text(fresh, "material") &&
                    text(old, "base_color") == text(fresh, "base_color")) {
                    if (material_library(old) != material_library(fresh))
                        throw std::runtime_error("Base material library mismatch");
                    entry.update(old);
                    break;
                }
            }
        }
        for (const char* key : {"mode", "material", "base_color", "HEX", "spectrum"})
            entry[key] = fresh[key];
        entries.push_back(std::move(entry));
    }
    merged["entries"] = std::move(entries);
    return merged;
}

void merge_missing_additional_materials(Json& target, const Json& bundled)
{
    if (!bundled.contains("additional_materials")) return;
    if (!target.contains("additional_materials")) target["additional_materials"] = Json::array();
    Json& existing = target["additional_materials"];
    std::set<MaterialKey> materials;
    std::map<RoleKey, std::set<std::string>> existing_roles, bundled_roles;
    for (const char* collection : {"entries", "additional_materials"}) {
        if (!target.contains(collection)) continue;
        for (const Json& entry : target[collection])
            materials.emplace(text(entry, "library_id"), text(entry, "sku"));
    }
    for (const Json& entry : existing) {
        existing_roles[material_role(entry, "additional_materials")].insert(text(entry, "sku"));
    }
    for (const Json& entry : bundled["additional_materials"])
        bundled_roles[material_role(entry, "additional_materials")].insert(text(entry, "sku"));
    for (const Json& entry : bundled["additional_materials"]) {
        const MaterialKey key{text(entry, "library_id"), text(entry, "sku")};
        if (materials.count(key)) continue;
        const RoleKey role = material_role(entry, "additional_materials");
        const auto found = existing_roles.find(role);
        if (found != existing_roles.end()) {
            // A unique existing role may carry a user-customized SKU. Keep it.
            if (found->second.size() != 1 || bundled_roles.at(role).size() != 1)
                throw std::runtime_error("Ambiguous additional material role");
            continue;
        }
        existing.push_back(entry);
        materials.insert(key);
        existing_roles[role].insert(key.second);
    }
}

void fill_missing_standard_modes(Json& target, const Json& bundled)
{
    std::map<MaterialKey, Json> bundled_modes;
    for (const char* collection : {"entries", "additional_materials"}) {
        if (!bundled.contains(collection)) continue;
        for (const Json& entry : bundled[collection]) {
            if (!entry.contains("standard_modes") || !entry["standard_modes"].is_array()) continue;
            bool valid = true;
            for (const Json& mode : entry["standard_modes"]) valid = valid && mode.is_string();
            if (!valid) continue;
            const MaterialKey key{text(entry, "library_id"), text(entry, "sku")};
            Json& combined = bundled_modes.emplace(key, Json::array()).first->second;
            for (const Json& mode : entry["standard_modes"]) {
                bool present = false;
                for (const Json& old : combined) present = present || old == mode;
                if (!present) combined.push_back(mode);
            }
        }
    }
    for (const char* collection : {"entries", "additional_materials"}) {
        if (!target.contains(collection)) continue;
        for (Json& entry : target[collection]) {
            if (entry.contains("standard_modes")) continue;
            const auto found = bundled_modes.find({text(entry, "library_id"), text(entry, "sku")});
            if (found != bundled_modes.end()) entry["standard_modes"] = found->second;
        }
    }
}

// Fingerprints live with the canonical spectra in the bundled JSON.
// sha1-f64be-v1 hashes 43 IEEE-754 doubles in big-endian order, with -0 as +0.
// Integer/float JSON spelling is immaterial; spectral values are never rounded.
std::string spectrum_fingerprint(const Json& spectrum)
{
    static_assert(sizeof(double) == sizeof(std::uint64_t) && std::numeric_limits<double>::is_iec559,
                  "Spectrum fingerprints require IEEE-754 binary64");
    if (!spectrum.is_array() || spectrum.size() != KM_SPECTRUM_POINTS) return {};
    boost::uuids::detail::sha1 hash;
    for (const Json& value : spectrum) {
        if (!value.is_number()) return {};
        const double number = value.get<double>();
        if (!std::isfinite(number) || number < 0.0 || number > 100.0) return {};
        const double canonical = number == 0.0 ? 0.0 : number;
        std::uint64_t bits;
        std::memcpy(&bits, &canonical, sizeof(bits));
        for (int shift = 56; shift >= 0; shift -= 8)
            hash.process_byte(static_cast<unsigned char>((bits >> shift) & 0xff));
    }
    boost::uuids::detail::sha1::digest_type digest;
    hash.get_digest(digest);
    constexpr char hex[] = "0123456789abcdef";
    std::string result = "sha1-f64be-v1:";
    for (const auto word : digest)
        for (int shift = 28; shift >= 0; shift -= 4)
            result += hex[(word >> shift) & 0xf];
    return result;
}

bool is_legacy_spectrum(const Json& definition, const Json& spectrum)
{
    const auto fingerprints = definition.find("legacy_spectrum_fingerprints");
    if (fingerprints == definition.end() || !fingerprints->is_array()) return false;
    const std::string fingerprint = spectrum_fingerprint(spectrum);
    if (fingerprint.empty()) return false;
    for (const Json& known : *fingerprints)
        if (known.is_string() && known.get<std::string>() == fingerprint) return true;
    return false;
}

void repair_legacy_hyper_spectra(Json& target, const Json& bundled)
{
    if (!target.contains("entries") || !target["entries"].is_array() ||
        !bundled.contains("entries") || !bundled["entries"].is_array()) return;
    for (Json& entry : target["entries"]) {
        if (!entry.is_object() || text(entry, "library_id") != "hyper_pla" ||
            text(entry, "material") != "Hyper PLA" ||
            text(entry, "sku").empty() || !entry.contains("spectrum")) continue;
        const std::string base = text(entry, "base_color");
        const Json* replacement = nullptr;
        for (const Json& candidate : bundled["entries"]) {
            if (!candidate.is_object() || material_role(candidate, "entries") != material_role(entry, "entries") ||
                text(candidate, "sku") != text(entry, "sku")) continue;
            if (replacement) { replacement = nullptr; break; }
            replacement = &candidate;
        }
        if (!replacement || !replacement->contains("spectrum") ||
            !is_legacy_spectrum(*replacement, entry["spectrum"])) continue;
        const Json& spectrum = (*replacement)["spectrum"];
        const std::string hex = text(*replacement, "HEX");
        if (!spectrum.is_array() || spectrum.size() != KM_SPECTRUM_POINTS ||
            hex.size() != 7 || hex.front() != '#' ||
            hex.find_first_not_of("0123456789ABCDEFabcdef", 1) != std::string::npos ||
            is_legacy_spectrum(*replacement, spectrum)) continue;
        bool valid = true;
        for (const Json& value : spectrum) {
            if (!value.is_number()) { valid = false; break; }
            const double number = value.get<double>();
            if (!std::isfinite(number) || number < 0.0 || number > 100.0) { valid = false; break; }
        }
        if (!valid) continue;
        entry["spectrum"] = spectrum;
        entry["HEX"] = hex;
        entry.erase("official_hex");
        BOOST_LOG_TRIVIAL(info) << "Repaired historical Hyper PLA spectrum: " << text(entry, "mode") << " " << base;
    }
}

Json load_bundled_materials()
{
    try {
        Json bundled = read_validated(bundled_path());
        normalize_materials(bundled, Json::object());
        return bundled;
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(warning) << "Cannot load bundled material metadata: " << e.what();
        return Json::object();
    }
}

bool sync_bundled_translucent_entries(Json& cached, const Json& bundled);

void seed_bundled_additional_materials(Json& target, const Json& bundled)
{
    normalize_materials(target, bundled);
    repair_legacy_hyper_spectra(target, bundled);
    merge_missing_additional_materials(target, bundled);
    fill_missing_standard_modes(target, bundled);
    if (bundled.contains("entries"))
        sync_bundled_translucent_entries(target, bundled);
    normalize_hex_fields(target);
}

void write_atomic(const Json& root, const boost::filesystem::path& target)
{
    validate(root);
    boost::filesystem::create_directories(target.parent_path());
    const std::string temporary = target.string() + ".tmp";
    try {
        boost::nowide::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
        if (!stream) throw std::runtime_error("Cannot create base spectrum cache temporary file");
        stream << root.dump(2) << '\n';
        stream.flush();
        if (!stream) throw std::runtime_error("Cannot write base spectrum cache");
        stream.close();
        if (!stream) throw std::runtime_error("Cannot close base spectrum cache");
        const auto error = Slic3r::rename_file(temporary, target.string());
        if (error) throw std::runtime_error(error.message());
    } catch (...) {
        boost::system::error_code error;
        boost::filesystem::remove(temporary, error);
        throw;
    }
}

// Preserve independently refreshed standard spectra and their computed HEX.
// Only the translucent measurements and metadata are owned by the bundle.
bool sync_bundled_translucent_entries(Json& cached, const Json& bundled)
{
    bool changed = false;
    // The translucent measurements are bundled-only. Merge them into older
    // eight-entry caches and retain them when the network refreshes Hyper PLA.
    for (const Json& base : bundled["entries"]) {
        if (text(base, "material") != "Hyper PLA Translucent")
            continue;
        auto& entries = cached["entries"];
        auto existing = std::find_if(entries.begin(), entries.end(), [&](const Json& entry) {
            return text(entry, "material") == text(base, "material") &&
                   text(entry, "mode") == text(base, "mode") &&
                   text(entry, "base_color") == text(base, "base_color");
        });
        if (existing == entries.end()) {
            entries.push_back(base);
            changed = true;
        } else if (*existing != base) {
            *existing = base;
            changed = true;
        }
    }
    return changed;
}

ReflectanceSpectrum parse_mix_data(const Json& color, const std::string& expected_source)
{
    std::vector<std::string> fields;
    boost::split(fields, text(color, "mixData"), boost::is_any_of(","));
    if (fields.size() != 6 + KM_SPECTRUM_POINTS)
        throw std::runtime_error("Invalid mixData field count for " + expected_source);
    for (std::string& field : fields) boost::trim(field);
    if (fields[1] != expected_source)
        throw std::runtime_error("mixData color mismatch for " + expected_source);
    const std::string material_id = text(color, "id");
    if (material_id.empty() || fields[0] != material_id)
        throw std::runtime_error("mixData material ID mismatch for " + expected_source);

    const auto parse_number = [&](size_t index) {
        size_t consumed = 0;
        const double value = std::stod(fields[index], &consumed);
        if (consumed != fields[index].size() || !std::isfinite(value))
            throw std::runtime_error("Invalid mixData number for " + expected_source);
        return value;
    };
    if (std::abs(parse_number(2) - 1.0) > 1e-9)
        throw std::runtime_error("Unsupported mixData scale for " + expected_source);
    for (size_t i = 3; i < 6; ++i) parse_number(i); // Validate Lab metadata.

    ReflectanceSpectrum spectrum{};
    for (size_t i = 0; i < spectrum.size(); ++i) {
        spectrum[i] = parse_number(6 + i);
        if (spectrum[i] < 0.0 || spectrum[i] > 100.0)
            throw std::runtime_error("mixData spectrum value out of range for " + expected_source);
    }
    return spectrum;
}

Json convert(const Json& material_cache)
{
    if (!material_cache.is_object() || !material_cache.contains("data") ||
        !material_cache["data"].is_array())
        throw std::runtime_error("Invalid official material color cache");

    std::map<std::string, ReflectanceSpectrum> spectra;
    for (const Json& color : material_cache["data"]) {
        if (!color.is_object() || text(color, "name") != "Hyper PLA") continue;
        const std::string color_name = text(color, "colorEn");
        bool required = false;
        for (const auto& mapping : kSourceColors) required = required || mapping.second == color_name;
        if (!required || text(color, "mixData").empty()) continue;
        if (spectra.count(color_name))
            throw std::runtime_error("Duplicate Hyper PLA mixData for " + color_name);
        spectra.emplace(color_name, parse_mix_data(color, color_name));
    }

    Json entries = Json::array();
    for (const auto& recipe_color : kRecipeColors) {
        const std::string mode = recipe_color.first;
        const std::string base_color = recipe_color.second;
        const std::string source_color = kSourceColors.at(base_color);
        const auto spectrum_it = spectra.find(source_color);
        if (spectrum_it == spectra.end())
            throw std::runtime_error("Missing Hyper PLA mixData for " + source_color);
        const ReflectanceSpectrum& spectrum = spectrum_it->second;
        entries.push_back({
            {"mode", mode}, {"material", "Hyper PLA"}, {"base_color", base_color},
            {"library_id", "hyper_pla"},
            {"HEX", spectrum_hex(spectrum)},
            {"spectrum", std::vector<double>(spectrum.begin(), spectrum.end())}
        });
    }
    Json converted = {{"_comment", kComment}, {"_units", "percent (0-100)"},
                      {"_grid", kGrid}, {"source", "official/materialList"},
                      {"entries", std::move(entries)}};
    // A network refresh must not replace a complete cache with only the
    // legacy eight entries when the bundled translucent data is unavailable.
    // Propagate failures so update_from_material_cache keeps the previous file.
    sync_bundled_translucent_entries(converted, read_validated(bundled_path()));
    if (converted["entries"].size() != kRecipeColors.size() + 4)
        throw std::runtime_error("Bundled translucent spectra are unavailable");
    return converted;
}

void activate_cache_root()
{
    // Keep measured recipes and display colors in the bundled resource root;
    // the color engine receives the writable spectrum cache separately.
    BaseColorSpectra::invalidate();
}


// The legacy official palette has a material-series ID, not a per-color SKU.
// Keep this bridge scoped to the two Hyper PLA series; identical names/HEX elsewhere
// do not identify the same measured filament.
MaterialKey official_material_key(const Json& color)
{
    if (color.contains("brand") && text(color, "brand") != "Creality") return {};
    const std::string name = text(color, "name");
    const std::string library = name == "Hyper PLA" ? "hyper_pla" :
        (name == "Hyper PLA Translucent" || name == "Hyper PLA-Translucent")
            ? "hyper_pla_translucent" : "";
    if (library.empty()) return {};
    if (color.contains("sku") || color.contains("library_id")) {
        if (text(color, "library_id") != library || text(color, "sku").empty()) return {};
        return {library, text(color, "sku")};
    }
    if (library == "hyper_pla_translucent") {
        if (text(color, "id") != "01007") return {};
        static const std::map<std::string, std::string> skus{
            {"Cyan", "3301011399"}, {"Magenta", "3301011400"},
            {"Yellow", "3301011398"}, {"White", "3301011397"}
        };
        const auto found = skus.find(text(color, "colorEn"));
        return found == skus.end() ? MaterialKey{} : MaterialKey{library, found->second};
    }
    if (text(color, "id") != "01001") return {};
    static const std::map<std::string, std::string> skus{
        {"White", "3301010405"}, {"Yellow", "3301010469"},
        {"Viva Magenta", "3301010461"}, {"Blue", "3301010404"},
        {"Red", "3301010402"}, {"Black", "3301010406"},
        {"Green", "3301010468"}, {"Very Peri", "3301010463"},
        {"Orange", "3301010467"},
        // The original measured catalog named Peach Fuzz "Peach Pink".
        {"Peach Fuzz", "3301010462"}
    };
    const auto found = skus.find(text(color, "colorEn"));
    return found == skus.end() ? MaterialKey{} : MaterialKey{library, found->second};
}

bool is_supported_palette_color(const Json& color, const MaterialKey& key)
{
    const std::string finish = text(color, "mixSpecialAttr");
    // These measured CMYW filaments are labeled semi-transparent by the server,
    // but their swatches are opaque RGB. Other finishes and alpha stay untouched.
    const bool measured_translucent = key.first == "hyper_pla_translucent" && finish == "Semi-transparent";
    if (!finish.empty() && finish != "None" && !measured_translucent) return false;
    const auto colors = color.find("colors");
    if (colors == color.end()) return false;
    const Json* value = &*colors;
    if (value->is_array()) {
        if (value->size() != 1) return false;
        value = &value->front();
    }
    if (!value->is_string()) return false;
    const std::string hex = value->get<std::string>();
    if ((hex.size() != 7 && hex.size() != 9) || hex.front() != '#' ||
        hex.find_first_not_of("0123456789abcdefABCDEF", 1) != std::string::npos)
        return false;
    return hex.size() == 7 || boost::iequals(hex.substr(7), "FF");
}

} // namespace

nlohmann::json resolve_official_colors(const nlohmann::json& material_cache)
{
    if (!material_cache.is_object() || !material_cache.contains("data") || !material_cache["data"].is_array())
        return material_cache;
    try {
        // Display swatches are the product colors, independent of the measured
        // spectra used by recipe search. Apply the bundled revision to older
        // online caches too, without changing their measurement or finish data.
        const Json bundled = read_document(boost::filesystem::path(resources_dir()) /
            "profiles" / "Creality" / "filament" / "filaments_color.json");
        if (!bundled.contains("data") || !bundled["data"].is_array()) return material_cache;
        using PaletteKey = std::tuple<std::string, std::string, std::string>;
        const auto key = [](const Json& row) {
            return PaletteKey{text(row, "id"), text(row, "colorEn"), text(row, "mixSpecialAttr")};
        };
        std::map<PaletteKey, const Json*> by_name;
        std::set<PaletteKey> ambiguous;
        for (const auto& row : bundled["data"]) {
            if (!row.is_object() || !row.contains("colors")) continue;
            const auto inserted = by_name.emplace(key(row), &row);
            if (!inserted.second && inserted.first->second->at("colors") != row["colors"])
                ambiguous.insert(key(row));
        }
        Json resolved = material_cache;
        for (auto& row : resolved["data"]) {
            if (!row.is_object() || (row.contains("brand") && text(row, "brand") != "Creality")) continue;
            const auto found = by_name.find(key(row));
            if (found == by_name.end() || ambiguous.count(key(row))) continue;
            const auto& source = *found->second;
            if (row.contains("sku") && (!row["sku"].is_string() || text(row, "sku").empty())) continue;
            if (row.contains("library_id") &&
                (!row["library_id"].is_string() || text(row, "library_id") != text(source, "library_id"))) continue;
            const auto normalized_name = [](const std::string& name) {
                std::string result;
                for (unsigned char c : name)
                    if (std::isalnum(c)) result.push_back(static_cast<char>(std::tolower(c)));
                return result;
            };
            if (normalized_name(text(row, "name")) != normalized_name(text(source, "name"))) continue;
            if (row.contains("colors")) {
                // Correct stale product swatches, including their color count,
                // but preserve a user's different transparency setting.
                const auto alpha_values = [](const Json& values, std::vector<std::string>& alphas) {
                    const auto append = [&](const Json& color) {
                        if (!color.is_string()) return false;
                        const std::string hex = color.get<std::string>();
                        if ((hex.size() != 7 && hex.size() != 9) || hex.front() != '#' ||
                            hex.find_first_not_of("0123456789abcdefABCDEF", 1) != std::string::npos)
                            return false;
                        std::string alpha = hex.size() == 9 ? hex.substr(7) : "FF";
                        boost::to_upper(alpha);
                        alphas.push_back(std::move(alpha));
                        return true;
                    };
                    if (!values.is_array()) return append(values);
                    if (values.empty()) return false;
                    return std::all_of(values.begin(), values.end(), append);
                };
                std::vector<std::string> old_alpha, source_alpha;
                if (!alpha_values(row["colors"], old_alpha) || !alpha_values(source["colors"], source_alpha)) continue;
                const auto all_opaque = [](const std::vector<std::string>& alphas) {
                    return std::all_of(alphas.begin(), alphas.end(), [](const std::string& alpha) { return alpha == "FF"; });
                };
                if (old_alpha != source_alpha && !(all_opaque(old_alpha) && all_opaque(source_alpha))) continue;
            }
            // Never retag an explicit foreign SKU just because its color name matches.
            if (!text(row, "sku").empty() && text(row, "sku") != text(source, "sku")) continue;
            if (row.contains("colors") && row["colors"].is_string() &&
                source["colors"].is_array() && source["colors"].size() == 1)
                row["colors"] = source["colors"][0];
            else row["colors"] = source["colors"];
            if (!text(source, "sku").empty()) row["sku"] = source["sku"];
        }
        return resolved;
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(warning) << "Keeping official palette colors: " << e.what();
        return material_cache;
    }
}

bool initialize()
{
    std::lock_guard<std::mutex> lock(cache_mutex());
    try {
        Json previous;
        try {
            previous = read_document(cache_path());
        } catch (const std::exception&) {
            // Missing or unreadable cache is seeded from the bundled resource.
        }
        const Json bundled = load_bundled_materials();
        Json updated = previous.is_null() ? bundled : previous;
        try {
            normalize_hex_fields(updated);
            validate(updated);
        } catch (const std::exception&) {
            if (!updated.is_object() || !bundled.contains("entries")) throw;
            updated = merge_official_cache(updated, bundled);
        }
        if (text(updated, "source").empty() && bundled.contains("entries"))
            updated = merge_official_cache(updated, bundled);
        seed_bundled_additional_materials(updated, bundled);
        if (updated != previous) {
            write_atomic(updated, cache_path());
            BOOST_LOG_TRIVIAL(info) << "Base color spectrum cache initialized or extended from resources";
        }
        activate_cache_root();
        BaseColorSpectra::invalidate();
        return true;
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(warning) << "Base color spectrum cache initialization failed: " << e.what();
        return false;
    }
}

bool update_from_material_cache(const nlohmann::json& material_cache)
{
    try {
        Json official = convert(material_cache);
        std::lock_guard<std::mutex> lock(cache_mutex());
        Json previous;
        try {
            previous = read_document(cache_path());
        } catch (const std::exception&) {
            // This entry point also works before initialize() has run.
        }
        const Json bundled = load_bundled_materials();
        Json canonical_previous = previous;
        if (!previous.is_null()) {
            normalize_hex_fields(canonical_previous);
            normalize_materials(canonical_previous, bundled);
        }
        // Existing valid SKUs take priority; the bundle supplies missing base roles.
        const Json sku_reference = bundled.contains("entries")
            ? merge_official_cache(canonical_previous, bundled) : canonical_previous;
        normalize_materials(official, sku_reference);
        Json updated = merge_official_cache(canonical_previous, official);
        seed_bundled_additional_materials(updated, bundled);
        if (updated == previous) {
            BOOST_LOG_TRIVIAL(info) << "Base color spectrum cache unchanged; skipping cache write";
        } else {
            write_atomic(updated, cache_path());
            BOOST_LOG_TRIVIAL(info) << "Base color spectrum cache updated from official material list";
        }
        activate_cache_root();
        BaseColorSpectra::invalidate();
        return true;
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(warning) << "Keeping previous base color spectrum cache: " << e.what();
        return false;
    }
}

}}} // namespace Slic3r::GUI::BaseColorSpectraCache
